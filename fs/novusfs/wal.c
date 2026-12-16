/**
 * Novus OS - NovusFS write-ahead log, README 4.2.1 (M2).
 *
 * The WAL is a fixed-size circular buffer living in its own reserved
 * region of the partition. Every mutation of the data area is recorded
 * as a redo record BEFORE the block is touched; a transaction is closed
 * by a commit marker, and only then are its records applied (redone) to
 * the real data blocks.
 *
 * Ring conventions (documented deviation, same guarantees):
 * - The ring always keeps at least one free byte, so
 *   `wal_write_ptr == wal_tail_ptr` unambiguously means EMPTY. Without
 *   the gap that state would be indistinguishable from FULL (README
 *   4.2.1 writes "write_ptr == tail_ptr means full"; we encode full as
 *   "no room for the next whole entry" instead, which is the same
 *   condition the upper layers act on).
 * - Freeing space never truncates an entry: when the ring cannot hold
 *   the next complete record, wal_tail_ptr is pushed forward to the
 *   next *whole* transaction boundary, exactly as README 4.2.1 requires.
 *
 * Every record carries a CRC-32 over its 28 header bytes plus payload,
 * computed by novus_rs_crc32 (lib/novuslib-rs). A record whose magic or
 * checksum fails ends the scan and only raises a warning - it never
 * panics the kernel (README 3.4 / 17).
 */

#include "novusfs.h"

/* Hard bound on the tail-advance loop: one iteration per 8-byte grain. */
#define WAL_MAX_ITERS (NOVUSFS_WAL_BLOCKS * NOVUSFS_BLOCK_SIZE / 8u)

/* How many times a commit tries to get its redo onto the home blocks before
 * it leaves the group in the ring for the next mount. A single failed write
 * that answers on the retry is the ordinary transient case; a device that
 * keeps refusing is what the retained group is for. */
#define WAL_REDO_ATTEMPTS 3u

/* ------------------------------------------------------------------ */
/* Ring geometry                                                       */
/* ------------------------------------------------------------------ */

UINT64 novusfs_wal_entry_size(UINT32 data_len) {
  UINT64 raw = (UINT64)WAL_HDR_SIZE + (UINT64)data_len;
  /* Keep every entry 8-byte aligned so the next header is naturally
   * aligned inside the ring. */
  return (raw + 7u) & ~(UINT64)7u;
}

UINT64 novusfs_wal_used_bytes(novusfs_fs_t *fs) {
  UINT64 write, tail;
  if (fs == NULL || fs->wal_bytes == 0) {
    return 0;
  }
  write = fs->sb.wal_write_ptr % fs->wal_bytes;
  tail = fs->sb.wal_tail_ptr % fs->wal_bytes;
  if (write >= tail) {
    return write - tail;
  }
  return fs->wal_bytes - (tail - write);
}

static UINT64 wal_free_bytes(novusfs_fs_t *fs) {
  return fs->wal_bytes - novusfs_wal_used_bytes(fs);
}

/* ------------------------------------------------------------------ */
/* Byte-level ring access (handles the wrap internally for reads)      */
/* ------------------------------------------------------------------ */

/* Read `len` bytes at ring offset `off`. Wraps across the end of the
 * region; `off + len` may exceed wal_bytes. */
static int wal_ring_read(novusfs_fs_t *fs, UINT64 off, UINT8 *dst,
                         UINT64 len) {
  off %= fs->wal_bytes;
  while (len > 0) {
    UINT64 blk = fs->sb.wal_start + off / NOVUSFS_BLOCK_SIZE;
    UINT64 boff = off % NOVUSFS_BLOCK_SIZE;
    UINT64 chunk = NOVUSFS_BLOCK_SIZE - boff;

    if (chunk > len) {
      chunk = len;
    }
    if (boff == 0 && chunk == NOVUSFS_BLOCK_SIZE) {
      if (novusfs_read_block(fs, blk, dst) != 0) {
        return -1;
      }
    } else {
      if (novusfs_read_block(fs, blk, fs->scratch) != 0) {
        return -1;
      }
      memcpy(dst, fs->scratch + boff, chunk);
    }
    dst += chunk;
    off += chunk;
    len -= chunk;
    if (off == fs->wal_bytes) {
      off = 0;
    }
  }
  return 0;
}

/* Write `len` bytes at ring offset `off`; caller guarantees
 * `off + len <= wal_bytes` (no implicit wrap). */
static int wal_ring_write(novusfs_fs_t *fs, UINT64 off, const UINT8 *src,
                          UINT64 len) {
  off %= fs->wal_bytes;
  while (len > 0) {
    UINT64 blk = fs->sb.wal_start + off / NOVUSFS_BLOCK_SIZE;
    UINT64 boff = off % NOVUSFS_BLOCK_SIZE;
    UINT64 chunk = NOVUSFS_BLOCK_SIZE - boff;

    if (chunk > len) {
      chunk = len;
    }
    if (boff == 0 && chunk == NOVUSFS_BLOCK_SIZE) {
      if (novusfs_write_block(fs, blk, src) != 0) {
        return -1;
      }
    } else {
      /* Partial block: read-modify-write, the block device has no
       * byte-granular interface. */
      if (novusfs_read_block(fs, blk, fs->scratch) != 0) {
        return -1;
      }
      memcpy(fs->scratch + boff, src, chunk);
      if (novusfs_write_block(fs, blk, fs->scratch) != 0) {
        return -1;
      }
    }
    src += chunk;
    off += chunk;
    len -= chunk;
  }
  return 0;
}

/* Append `size` bytes at the write pointer, splitting across the ring
 * wrap, then advance the write pointer. */
static int wal_ring_append(novusfs_fs_t *fs, const UINT8 *buf, UINT64 size) {
  UINT64 write = fs->sb.wal_write_ptr % fs->wal_bytes;
  UINT64 first = fs->wal_bytes - write;

  if (first > size) {
    first = size;
  }
  if (wal_ring_write(fs, write, buf, first) != 0) {
    return -1;
  }
  if (size > first) {
    if (wal_ring_write(fs, 0, buf + first, size - first) != 0) {
      return -1;
    }
  }
  fs->sb.wal_write_ptr = (write + size) % fs->wal_bytes;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Make room: advance tail_ptr to whole transaction boundaries         */
/* ------------------------------------------------------------------ */

/* Push the tail forward until at least `size` bytes are free. The tail
 * only ever stops at entry boundaries, so a transaction is never split
 * (README 4.2.1). Returns 0 once there is room, -1 when the log cannot
 * satisfy the request (single transaction larger than the whole ring). */
static int wal_make_room(novusfs_fs_t *fs, UINT64 size) {
  UINT64 iters = 0;

  if (size > fs->wal_bytes) {
    return -1;
  }
  /* Strictly greater: the one-byte gap keeps full distinguishable from
   * empty (see the file header). */
  while (wal_free_bytes(fs) <= size) {
    UINT8 hdr[WAL_CRC_PREFIX];
    wal_entry_t e;
    UINT64 tail;
    UINT64 esz;

    if (iters++ >= WAL_MAX_ITERS) {
      return -1;
    }
    tail = fs->sb.wal_tail_ptr % fs->wal_bytes;
    if (wal_ring_read(fs, tail, hdr, WAL_CRC_PREFIX) != 0) {
      return -1;
    }
    memcpy(&e, hdr, WAL_CRC_PREFIX);
    if (e.magic != WAL_ENTRY_MAGIC || e.data_len > WAL_MAX_PAYLOAD) {
      /* Unparseable tail: the ring cannot be reclaimed safely. */
      fs->wal_corrupt = 1;
      return -1;
    }
    if (fs->wal_active_txid != 0 && e.txid == fs->wal_active_txid) {
      /* These bytes belong to the transaction that is still being
       * written. Its redo has not run yet, so reclaiming them would drop
       * the blocks it carried - the caller has to fail instead. */
      return -1;
    }
    esz = novusfs_wal_entry_size(e.data_len);
    fs->sb.wal_tail_ptr = (tail + esz) % fs->wal_bytes;

    /* If the tail caught up with the write pointer the ring is now
     * empty and the whole region is free; the loop condition then
     * terminates on its own. */
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Entry assembly and append                                           */
/* ------------------------------------------------------------------ */

/* Build a complete entry in fs->walbuf and append it to the ring. */
static int wal_append_entry(novusfs_fs_t *fs, UINT64 txid, UINT32 type,
                            UINT64 blk, const void *data, UINT32 len) {
  wal_entry_t e;
  UINT64 size;
  UINT32 crc;

  if (fs == NULL || !fs->mounted) {
    return -1;
  }
  if (len > WAL_MAX_PAYLOAD) {
    return -1;
  }
  size = novusfs_wal_entry_size(len);

  memset(&e, 0, sizeof(e));
  e.magic = WAL_ENTRY_MAGIC;
  e.txid = txid;
  e.type = type;
  e.block_no = blk;
  e.data_len = len;

  /* The entry is assembled BEFORE room is made for it. `data` is frequently
   * fs->scratch - every inode-table and directory record passes it - and
   * wal_make_room() reads and rewrites parts of the ring through that same
   * buffer. Copying afterwards logged whatever the reclaimer had left in
   * scratch instead of the block, so the first transaction after the ring
   * filled up replayed zeros onto the inode table: a boot that staged
   * enough apps to wrap the ring then found its own directories gone and
   * could not create /ProgramData/Security. */
  memcpy(fs->walbuf, &e, WAL_HDR_SIZE);
  if (len > 0 && data != NULL) {
    memcpy(fs->walbuf + WAL_HDR_SIZE, data, len);
  }

  /* Checksum covers the 28 header bytes before the checksum field plus
   * the payload, so both must be contiguous: stage them in crcbuf. */
  memcpy(fs->crcbuf, fs->walbuf, WAL_CRC_PREFIX);
  if (len > 0 && data != NULL) {
    memcpy(fs->crcbuf + WAL_CRC_PREFIX, data, len);
  }
  crc = novus_rs_crc32(0, fs->crcbuf, (UINT64)WAL_CRC_PREFIX + len);
  memcpy(fs->walbuf + WAL_CRC_PREFIX, &crc, sizeof(crc));

  if (wal_make_room(fs, size) != 0) {
    return -1;
  }

  /* Alignment bytes are included in the ring entry size, but not in the
   * CRC input; the scanner advances over them without interpreting them.
   * Ring offsets still use the padded size to find the next entry header. */
  return wal_ring_append(fs, fs->walbuf, size);
}

/* ------------------------------------------------------------------ */
/* Entry scanning                                                      */
/* ------------------------------------------------------------------ */

/* Redo may touch only the protected home region, never the superblock,
 * WAL itself or the Merkle nodes. */
static int wal_home_block(novusfs_fs_t *fs, UINT64 blk) {
  return blk >= fs->sb.free_bmap_start && blk < fs->sb.total_blocks;
}

/* Read and validate the header of the entry starting at ring offset
 * `off`. Returns the entry size in bytes, or 0 when the header is
 * invalid (stored magic/CRC mismatch). */
static UINT64 wal_entry_at(novusfs_fs_t *fs, UINT64 off, wal_entry_t *out,
                           int verify_crc) {
  UINT8 hdr[WAL_HDR_SIZE];
  wal_entry_t e;
  UINT32 crc;
  UINT32 stored;

  if (wal_ring_read(fs, off, hdr, WAL_HDR_SIZE) != 0) {
    return 0;
  }
  memcpy(&e, hdr, WAL_HDR_SIZE);
  if (e.magic != WAL_ENTRY_MAGIC || e.txid == 0 ||
      e.data_len > WAL_MAX_PAYLOAD) {
    return 0;
  }
  if (e.type == NOVUSFS_TX_DATA) {
    if (!wal_home_block(fs, e.block_no)) {
      return 0;
    }
  } else if (e.type != NOVUSFS_TX_COMMIT || e.data_len != 0 || e.block_no != 0) {
    return 0;
  }
  if (verify_crc) {
    UINT64 pay_off = (off + WAL_HDR_SIZE) % fs->wal_bytes;
    memcpy(fs->crcbuf, hdr, WAL_CRC_PREFIX);
    if (e.data_len > 0) {
      if (wal_ring_read(fs, pay_off, fs->crcbuf + WAL_CRC_PREFIX,
                        e.data_len) != 0) {
        return 0;
      }
    }
    crc = novus_rs_crc32(0, fs->crcbuf, (UINT64)WAL_CRC_PREFIX + e.data_len);
    memcpy(&stored, hdr + WAL_CRC_PREFIX, sizeof(stored));
    if (crc != stored) {
      return 0;
    }
  }
  if (out != NULL) {
    memcpy(out, &e, sizeof(e));
  }
  return novusfs_wal_entry_size(e.data_len);
}

/* Apply one DATA record: write its payload onto its target block.
 * Short payloads are merged into the existing block contents. */
static int wal_apply_record(novusfs_fs_t *fs, const wal_entry_t *e,
                            UINT64 payload_off) {
  UINT8 *pay = fs->walbuf + WAL_HDR_SIZE;

  if (e->data_len == 0) {
    return 0;
  }
  if (wal_ring_read(fs, payload_off, pay, e->data_len) != 0) {
    return -1;
  }
  if (e->data_len == NOVUSFS_BLOCK_SIZE) {
    return novusfs_write_block(fs, e->block_no, pay);
  }
  /* Partial payload: read-modify-write. */
  if (novusfs_read_block(fs, e->block_no, fs->scratch) != 0) {
    return -1;
  }
  memcpy(fs->scratch, pay, e->data_len);
  return novusfs_write_block(fs, e->block_no, fs->scratch);
}

/* ------------------------------------------------------------------ */
/* Public transaction API                                              */
/* ------------------------------------------------------------------ */

static UINT32 wal_refusals;

UINT64 novusfs_wal_begin(novusfs_fs_t *fs) {
  UINT64 txid;
  if (fs == NULL || !fs->mounted || fs->wal_corrupt || fs->wal_bytes == 0 ||
      fs->wal_active_txid != 0 || fs->next_txid == ~0ull) {
    if (wal_refusals < 4u) {
      wal_refusals++;
      kputs("[WAL ] begin refused corrupt=");
      kputs_hex(fs ? (UINT64)fs->wal_corrupt : 0xFFu);
      kputs(" bytes=");
      kputs_hex(fs ? fs->wal_bytes : 0u);
      kputs(" active=");
      kputs_hex(fs ? fs->wal_active_txid : 0u);
      kputs(" next=");
      kputs_hex(fs ? fs->next_txid : 0u);
      kputs("\n");
    }
    return 0;
  }
  if (fs->next_txid == 0) {
    fs->next_txid = 1;
  }
  txid = fs->next_txid++;
  fs->wal_active_txid = txid;
  fs->wal_tx_start = fs->sb.wal_write_ptr % fs->wal_bytes;
  return txid;
}

int novusfs_wal_log_block(novusfs_fs_t *fs, UINT64 txid, UINT64 blk,
                  const void *data, UINT32 len) {
  if (fs == NULL || !fs->mounted || fs->wal_corrupt || txid == 0 ||
      fs->wal_active_txid != txid || !wal_home_block(fs, blk) ||
      (len != 0 && data == NULL)) {
    return -1;
  }
  return wal_append_entry(fs, txid, NOVUSFS_TX_DATA, blk, data, len);
}

/* Apply one committed group's DATA records (defined below, next to recovery:
 * the same walk answers "did the whole group reach its home blocks"). */
static int wal_replay_group(novusfs_fs_t *fs, UINT64 off, UINT64 remaining,
                            UINT64 txid, UINT64 *applied);

/* Apply every committed group still in the ring, oldest first.
 *
 * The commit path used to redo only its own group and then retire the tail
 * unconditionally. A record whose write failed was skipped (the walk broke
 * out) and the group it belonged to was checkpointed away in the same call:
 * the only copy of those bytes was gone, the caller had already been told the
 * transaction succeeded, and no later mount had anything left to replay - the
 * home block simply kept its old contents. Retiring is only legal once every
 * record has landed, so the walk reports that instead of deciding it.
 *
 * A group without a marker is skipped: it belongs to a transaction that was
 * abandoned, and applying it would publish bytes nobody committed. Replaying
 * a group twice is harmless - each record carries the whole final image.
 * Returns 0 when the ring is drained, -1 when a record could not be written. */
static int wal_redo_pending(novusfs_fs_t *fs, UINT64 *applied) {
  UINT64 off = fs->sb.wal_tail_ptr % fs->wal_bytes;
  UINT64 remaining = novusfs_wal_used_bytes(fs);
  UINT64 group_off = 0, group_bytes = 0, group_txid = 0;

  while (remaining > 0) {
    wal_entry_t e;
    UINT64 esz = wal_entry_at(fs, off, &e, 1);

    if (esz == 0 || esz > remaining) {
      kputs("[WAL ] WARN redo: unreadable record in the ring\n");
      return -1;
    }
    if (e.type == NOVUSFS_TX_DATA) {
      if (group_txid != e.txid) {
        group_txid = e.txid;
        group_off = off;
        group_bytes = 0;
      }
      group_bytes += esz;
    } else {
      if (group_txid == e.txid && group_bytes != 0 &&
          wal_replay_group(fs, group_off, group_bytes, group_txid, applied) != 0) {
        kputs("[WAL ] WARN redo failed\n");
        return -1;
      }
      group_txid = 0;
      group_bytes = 0;
    }
    off = (off + esz) % fs->wal_bytes;
    remaining -= esz;
  }
  return 0;
}

/* Drop a transaction whose commit point was never published. The staged
 * bitmap has to go, the active txid has to clear, and the ring write pointer
 * must rewind to the group's first byte. Leaving it over the appended entries
 * lets the NEXT successful commit publish a superblock that includes this
 * failed group in its live range; recovery would then find its marker and
 * replay a transaction the caller was told had failed. Rewinding makes the
 * next group overwrite the abandoned bytes from the start. */
static void wal_drop_unpublished(novusfs_fs_t *fs) {
  novusfs_bmap_invalidate(fs);
  fs->wal_active_txid = 0;
  if (fs->wal_bytes != 0u) {
    fs->sb.wal_write_ptr = fs->wal_tx_start % fs->wal_bytes;
  }
}

int novusfs_wal_commit(novusfs_fs_t *fs, UINT64 txid) {
  UINT64 applied = 0;
  UINT32 attempt;

  if (fs == NULL || !fs->mounted || fs->wal_corrupt || txid == 0 ||
      fs->wal_active_txid != txid) {
    return -1;
  }
  /* Commit marker: payload-less record carrying the transaction id. */
  /* A bitmap block the transaction dirtied has to land in the same commit
   * as the inode that names the block it allocated, otherwise a power cut
   * between the two leaves the block marked used with nothing pointing at
   * it.  Staging it here makes it one more redo record of this tx. */
  if (novusfs_bmap_commit(fs, txid) != 0) {
    /* The bitmap never entered the ring, so the commit cannot describe the
     * change the caller staged. Flushing the image through here used to make
     * a *freed* block durable while the inode that names it stayed on the
     * medium untouched - the next allocation would hand that block out. Drop
     * the cache instead and let the medium answer again. */
    wal_drop_unpublished(fs);
    return -1;
  }
  if (wal_append_entry(fs, txid, NOVUSFS_TX_COMMIT, 0, NULL, 0) != 0) {
    /* The group never got its marker, so nothing in it will ever be replayed.
     * The staged bitmap image, however, was already logged and marked clean:
     * left in the cache, the frees (or allocations) this transaction made
     * would ride the next direct bitmap write and reach the medium although
     * the inode that explains them never did. Dropping the cache makes the
     * medium's copy authoritative again - the same state the caller is told
     * about when it sees the failure. */
    wal_drop_unpublished(fs);
    return -1;
  }
  /* The records and the marker are still only in the device's write cache.
   * A write-back cache may send dirty lines to the medium in any order, so
   * the superblock below must not be written (let alone flushed) until the
   * ring this superblock points at is durable itself.  Otherwise a power cut
   * could keep the advanced superblock and lose the ring blocks that explain
   * it; mount would trust the newer pointer and find garbage or a partial
   * group where the committed transaction should be. */
  if (fs->dev != NULL && blkdev_flush(fs->dev) != 0) {
    wal_drop_unpublished(fs);
    return -1;
  }
  /* Publish the ring and its advanced write pointer in one flush, with the
   * tail still on the group's first record.
   *
   * The marker is what makes the transaction durable at recovery, but a
   * mount can only replay what the superblock tells it to look at.  The
   * flush above has already made the records and marker durable, so writing
   * the new write pointer here - before the redo - means a crash anywhere
   * from now on leaves a volume that knows about this transaction and will
   * finish it from the ring.  A marker that reached the medium while the old
   * superblock still said "ring empty" would be invisible: recovery would
   * see nothing to replay and accept a half-redone home image. */
  if (novusfs_super_flush(fs) != 0) {
    /* No superblock pair was published, so the group is still outside the
     * live range as far as recovery is concerned. Rewind so the next
     * successful commit overwrites this group instead of advancing past its
     * durable marker and making it visible retroactively. */
    wal_drop_unpublished(fs);
    return -1;
  }
  /* Ordering is marker (now durable), block redo, then the superblock
   * pointer write. The marker is on the medium, so from here on the group is
   * committed and recovery will finish it.
   *
   * The redo is retried a bounded number of times: a media write that fails
   * once and answers on the retry is the ordinary transient case, and healing
   * it here keeps the session's view of the file identical to the medium's.
   * Only when every attempt fails does the group stay in the ring, and then
   * the tail is NOT retired - retiring was the bug. The walk used to break on
   * the first failed record and the commit then checkpointed the whole group
   * away in the same call, so the one copy of the bytes that did not make it
   * was dropped and no later mount could replay them. The caller had already
   * been told "committed". */
  for (attempt = 0; attempt < WAL_REDO_ATTEMPTS; attempt++) {
    if (wal_redo_pending(fs, &applied) == 0) {
      break;
    }
  }
  /* The transaction has changed protected blocks, so the stored Merkle
   * root no longer describes the image. Clearing the flag is what stops a
   * later mount from accepting a stale root as valid; it is persisted by the
   * flush below, not by a second flush of its own. */
  novusfs_merkle_invalidate(fs);
  fs->wal_active_txid = 0;
  if (attempt >= WAL_REDO_ATTEMPTS) {
    /* The marker is durable, so the transaction is committed and the ring now
     * holds the only copy of the records that did not reach their home blocks.
     * Keep the group (the tail stays on its first record) so the next mount -
     * or the next commit, which drains the ring the same way - finishes it.
     *
     * The staged bitmap image goes with it: it describes a state that only the
     * replay can bring about. Handing an allocation the bits it freed would
     * hand out a block a home inode still names. Dropping the cache leaves the
     * medium's image in charge, which is the state the -1 below reports. */
    novusfs_bmap_invalidate(fs);
    fs->wal_redo_pending = 1;
    kputs("[WAL ] WARN commit: redo incomplete, group kept for replay\n");
    (VOID)novusfs_super_flush(fs);
    return -1;
  }
  /* The redo is only in the device's write cache so far.  Before the
   * checkpoint superblock below may advance tail_ptr over the group, the
   * device must have flushed every home-block write to the medium.  A
   * write-back cache may persist dirty lines in any order, so without this
   * barrier a power cut during the checkpoint could leave the new
   * superblock (tail == write, ring empty) durable together with only a
   * subset of the redo writes - mount then sees nothing to replay and the
   * surviving inode/bitmap/data lines disagree with each other.  The
   * completed flush makes the group either fully recoverable from the ring
   * (cut before it) or fully on its home blocks (cut after it). */
  if (fs->dev != NULL && blkdev_flush(fs->dev) != 0) {
    novusfs_bmap_invalidate(fs);
    fs->wal_redo_pending = 1;
    kputs("[WAL ] WARN commit: redo flush failed, group kept for replay\n");
    return -1;
  }
  /* Checkpoint.  Everything this transaction carried is now in the home
   * blocks, so nothing in the ring needs replaying.  Retiring it here (the
   * tail moves to the write pointer in the very superblock flush below)
   * keeps the ring empty between commits, and that is what makes the
   * writes that bypass the log safe: the allocation bitmap is folded into
   * this transaction, but inode updates, direct writes and the frees done
   * after a commit still go straight to their blocks.  Left in the ring, an
   * older record for one of those blocks would be replayed over a newer
   * direct write on the next mount and silently revert it - a freed block
   * coming back allocated, a directory entry reappearing. */
  fs->sb.wal_tail_ptr = fs->sb.wal_write_ptr % fs->wal_bytes;
  /* Every group the ring held is on its home blocks again, so a later
   * straight-through write may retire the ring. */
  fs->wal_redo_pending = 0;
  /* Persist the ring pointers together with the rest of the superblock. */
  return novusfs_super_flush(fs);
}

void novusfs_wal_abort(novusfs_fs_t *fs, UINT64 txid) {
  /* Records are only applied at commit time, so an abort never has to undo
   * anything on the home blocks. It does rewind the write pointer: the group
   * is dropped, and leaving its bytes between tail and write would make the
   * ring look occupied by a group that no marker ever closes - it would
   * reprocess the same dead entries on the next mount and, in a tight ring,
   * push live records out of the window. */
  if (fs != NULL && fs->wal_active_txid == txid) {
    fs->wal_active_txid = 0;
    if (fs->wal_bytes != 0) {
      fs->sb.wal_write_ptr = fs->wal_tx_start % fs->wal_bytes;
    }
    /* The transaction is being dropped, so none of its bitmap edits may
     * survive: the whole point of staging the image is that it becomes
     * durable together with the inode that explains it.  Writing it through
     * here used to keep an allocated block reserved (a leak), but it also
     * made a *freed* block durable while the inode that names it stayed on
     * the medium untouched - and that block would then be handed out again.
     * Dropping the cache instead leaves the medium's image in charge, which
     * is exactly the state that matches the untouched inode. */
    novusfs_bmap_invalidate(fs);
  }
  (VOID)txid;
}

/* Retire the whole ring without replaying it. The home blocks are the
 * authoritative image: novusfs_wal_commit() applies every committed record to them
 * at commit time, and novusfs_write_direct() writes them again later without
 * a log entry. Because the redo records in the ring can therefore be STALE
 * with respect to the home blocks, replaying them on a later mount would
 * revert those direct writes and change protected bytes behind the tree's
 * back.
 *
 * A Merkle build is the checkpoint that declares the current home blocks
 * the new known-good image. At that point every committed transaction has
 * already been applied and there is nothing left to recover, so the ring is
 * discarded in the same superblock flush that persists the new root. Callers
 * must invoke this only at a quiescent point (formatter, installer, update
 * applier, selftest) - never with a transaction still open. */
void novusfs_wal_discard(novusfs_fs_t *fs) {
  UINT64 b;

  if (fs == NULL || !fs->mounted || fs->dev == NULL ||
      fs->blkbuf == NULL || fs->sb.wal_blocks == 0) {
    return;
  }
  memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);
  for (b = 0; b < fs->sb.wal_blocks; b++) {
    if (novusfs_write_block(fs, fs->sb.wal_start + b, fs->blkbuf) != 0) {
      return; /* leave the pointers alone if the region could not be cleared */
    }
  }
  fs->sb.wal_write_ptr = 0;
  fs->sb.wal_tail_ptr = 0;
}

/* Retire the live ring without replaying it (see novusfs.h). Used by the
 * straight-through writer, whose blocks bypass the log entirely. */
int novusfs_wal_retire(novusfs_fs_t *fs) {
  if (fs == NULL || !fs->mounted || fs->dev == NULL || fs->wal_bytes == 0) {
    return -1;
  }
  if (fs->wal_active_txid != 0) {
    /* Retiring would drop redo records of a transaction that has not been
     * applied yet. */
    return -1;
  }
  if (fs->wal_redo_pending != 0u) {
    /* A committed group never made it onto its home blocks. The ring still
     * holds the only copy of those bytes, so it cannot be handed to a writer
     * that is about to change the same blocks without a record: the caller
     * has to fail instead of silently dropping the redo. */
    return -1;
  }
  if (novusfs_wal_used_bytes(fs) == 0) {
    return 0;
  }
  fs->sb.wal_tail_ptr = fs->sb.wal_write_ptr % fs->wal_bytes;
  if (novusfs_super_flush(fs) != 0) {
    return -1;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Recovery and verification                                           */
/* ------------------------------------------------------------------ */

/* Replay a contiguous DATA group only after its matching commit marker
 * has been validated. Each DATA record is visited a bounded number of
 * times; no TXID array or overflow fallback is required. */
static int wal_replay_group(novusfs_fs_t *fs, UINT64 off, UINT64 remaining,
                            UINT64 txid, UINT64 *applied) {
  while (remaining > 0) {
    wal_entry_t e;
    UINT64 esz = wal_entry_at(fs, off, &e, 1);
    UINT64 pay_off = (off + WAL_HDR_SIZE) % fs->wal_bytes;

    if (esz == 0 || esz > remaining || e.type != NOVUSFS_TX_DATA ||
        e.txid != txid || wal_apply_record(fs, &e, pay_off) != 0) {
      return -1;
    }
    (*applied)++;
    off = (off + esz) % fs->wal_bytes;
    remaining -= esz;
  }
  return 0;
}

UINT64 novusfs_wal_recover(novusfs_fs_t *fs) {
  UINT64 off, remaining, max_txid = 0;
  UINT64 group_off = 0, group_bytes = 0, group_txid = 0;
  UINT64 applied = 0;

  if (fs == NULL || !fs->mounted || fs->wal_corrupt) {
    return 0;
  }
  if (fs->wal_bytes == 0) {
    goto corrupt;
  }
  if (novusfs_wal_used_bytes(fs) == 0) {
    return 0;
  }

  /* Validate the whole live ring before modifying any home block. Also
   * recover the largest observed ID, including aborted transactions. */
  off = fs->sb.wal_tail_ptr % fs->wal_bytes;
  remaining = novusfs_wal_used_bytes(fs);
  while (remaining > 0) {
    wal_entry_t e;
    UINT64 esz = wal_entry_at(fs, off, &e, 1);

    if (esz == 0 || esz > remaining) {
      goto corrupt;
    }
    if (e.txid > max_txid) {
      max_txid = e.txid;
    }
    off = (off + esz) % fs->wal_bytes;
    remaining -= esz;
  }
  if (max_txid == ~0ull) {
    goto corrupt;
  }
  if (fs->next_txid <= max_txid) {
    fs->next_txid = max_txid + 1u;
  }

  /* The writer has one active transaction. An ID change without a commit
   * abandons the previous DATA group; a commit closes only the current
   * group, not every record in the ring with the same numeric ID. A
   * commit without DATA is legal (e.g. the old tail cut off its DATA). */
  off = fs->sb.wal_tail_ptr % fs->wal_bytes;
  remaining = novusfs_wal_used_bytes(fs);
  while (remaining > 0) {
    wal_entry_t e;
    UINT64 esz = wal_entry_at(fs, off, &e, 1);

    if (esz == 0 || esz > remaining) {
      goto corrupt;
    }
    if (e.type == NOVUSFS_TX_DATA) {
      if (group_txid != e.txid) {
        group_txid = e.txid;
        group_off = off;
        group_bytes = 0;
      }
      group_bytes += esz;
    } else {
      if (group_txid == e.txid && group_bytes != 0 &&
          wal_replay_group(fs, group_off, group_bytes, group_txid, &applied) != 0) {
        goto corrupt;
      }
      group_txid = 0;
      group_bytes = 0;
    }
    off = (off + esz) % fs->wal_bytes;
    remaining -= esz;
  }
  return applied;

corrupt:
  fs->wal_corrupt = 1;
  kputs("[WAL ] WARN recovery failed: bad entry or redo I/O error\n");
  return applied;
}

UINT64 novusfs_wal_verify(novusfs_fs_t *fs) {
  UINT64 off;
  UINT64 remaining;
  UINT64 valid = 0;

  if (fs == NULL || !fs->mounted) {
    return 0;
  }
  off = fs->sb.wal_tail_ptr % fs->wal_bytes;
  remaining = novusfs_wal_used_bytes(fs);
  while (remaining > 0) {
    wal_entry_t e;
    UINT64 esz = wal_entry_at(fs, off, &e, 1);

    if (esz == 0 || esz > remaining) {
      fs->wal_corrupt = 1;
      kputs("[WAL ] WARN verify: bad entry (magic/CRC) - log damaged\n");
      break;
    }
    valid++;
    off = (off + esz) % fs->wal_bytes;
    remaining -= esz;
  }
  return valid;
}
