/**
 * Novus OS - NovusFS directories, M2.
 *
 * A directory is an inode of mode NOVUSFS_IDIR whose data blocks hold a
 * flat array of fixed 64-byte novusfs_dirent_t records (64 per block).
 * An entry with ino == 0 is a free slot: removal clears the field in
 * place instead of compacting the array, which keeps removal a single
 * block update and keeps slot indices stable.
 *
 * An entry with ino != 0 owns its name: dir_add() walks the records it is
 * about to write next to and refuses a name that is already there. Two
 * entries for one name leave the first inode unreachable while it still
 * holds its blocks, and make unlink() clear only one of them.
 *
 * Directory size therefore always stays a multiple of the record size,
 * and the slot count is derived from it - there is no separate entry
 * count to keep in sync.
 *
 * Contract with the caller: the mutating entry points take the
 * directory inode by pointer, update it in place and only touch the
 * directory's data blocks on disk. Persisting the inode itself is the
 * caller's job (see novusfs_inode_write_batch), so a transaction that
 * also updates the parent directory can stage both inodes and emit a
 * single redo record per inode-table block.
 *
 * Transaction rule (M2): a given block is logged at most once per
 * transaction. Data blocks reach the disk only when the transaction
 * commits, so a second record for a block would have to be staged from
 * the pre-transaction image on disk and would undo the first. Staging
 * every change of one block into a single image (as novusfs_dir_init
 * does) is both correct and cheaper.
 */

#include "novusfs.h"

/* strlen for the freestanding kernel (kernel.h has no string.h). */
static UINT64 dir_strlen(const char *s) {
  UINT64 n = 0;
  if (s == NULL) {
    return 0;
  }
  while (s[n] != '\0') {
    n++;
  }
  return n;
}

/* Compare a stored (length-counted) name against a C string. */
static int dir_name_eq(const novusfs_dirent_t *de, const char *name) {
  UINT64 i;

  for (i = 0;; i++) {
    if (name[i] == '\0') {
      return i == (UINT64)de->name_len;
    }
    if (i >= (UINT64)de->name_len) {
      return 0;
    }
    if ((UINT8)name[i] != de->name[i]) {
      return 0;
    }
  }
}

static UINT64 dir_slots(const novusfs_inode_t *din) {
  return (UINT64)din->size / NOVUSFS_DIRENT_SIZE;
}

/* Persist a directory data block: through the log inside a transaction,
 * straight to disk when txid == 0 (formatting). */
static int dir_write_block(novusfs_fs_t *fs, UINT64 txid, UINT64 blk,
                           const UINT8 *buf) {
  if (txid != 0) {
    return novusfs_wal_log_block(fs, txid, blk, buf, NOVUSFS_BLOCK_SIZE);
  }
  return novusfs_write_block(fs, blk, buf);
}

/* Resolve slot `i` of directory `din` to (block, offset). `alloc` lets
 * the caller grow the directory. Returns 0 when the slot is absent. */
static UINT64 dir_slot_block(novusfs_fs_t *fs, novusfs_inode_t *din,
                             UINT64 i, UINT64 *off, int alloc) {
  /* Slot indices are byte offsets in the flat record array; inode_bmap
   * supplies the direct-to-indirect transition when this crosses a block.
   * Directory traversal therefore does not duplicate pointer-depth logic. */
  UINT64 byte_off = i * NOVUSFS_DIRENT_SIZE;
  UINT64 lblk = byte_off / NOVUSFS_BLOCK_SIZE;

  *off = byte_off % NOVUSFS_BLOCK_SIZE;
  return novusfs_inode_bmap(fs, din, lblk, alloc);
}

UINT32 novusfs_dir_lookup(novusfs_fs_t *fs, UINT32 dir_ino,
                          const char *name) {
  novusfs_inode_t din;
  UINT64 slots;
  UINT64 i;
  UINT64 cached = 0;
  int have = 0;

  if (name == NULL || name[0] == '\0') {
    return 0;
  }
  if (novusfs_inode_read(fs, dir_ino, &din) != 0) {
    /* Not "the name is absent": the directory itself could not be read. */
    fs->lookup_err = 1u;
    return 0;
  }
  if (din.mode != NOVUSFS_IDIR) {
    return 0;
  }
  slots = dir_slots(&din);
  for (i = 0; i < slots; i++) {
    UINT64 off;
    UINT64 blk = dir_slot_block(fs, &din, i, &off, 0);
    novusfs_dirent_t de;

    if (blk == 0) {
      break;
    }
    if (!have || cached != blk) {
      if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
        /* The scan stopped before the end: "not found" is not established. */
        fs->lookup_err = 1u;
        return 0;
      }
      cached = blk;
      have = 1;
    }
    memcpy(&de, fs->blkbuf + off, sizeof(de));
    if (de.ino != 0 && dir_name_eq(&de, name)) {
      return de.ino;
    }
  }
  return 0;
}

int novusfs_dir_add(novusfs_fs_t *fs, novusfs_inode_t *din,
                    const char *name, UINT32 ino, UINT64 txid) {
  novusfs_dirent_t de;
  UINT64 slots;
  UINT64 nlen;
  UINT64 i;
  UINT64 off;
  UINT64 blk;

  if (fs == NULL || din == NULL || name == NULL || ino == 0) {
    return -1;
  }
  if (din->mode != NOVUSFS_IDIR) {
    return -1;
  }
  nlen = dir_strlen(name);
  if (nlen == 0 || nlen > NOVUSFS_NAME_MAX) {
    return -1;
  }

  memset(&de, 0, sizeof(de));
  de.ino = ino;
  de.rec_len = (UINT16)NOVUSFS_DIRENT_SIZE;
  de.name_len = (UINT16)nlen;
  memcpy(de.name, name, nlen);

  slots = dir_slots(din);

  /* One name, one entry - checked here as well as in the creators.
   *
   * This is the only layer that can see what is actually stored, and every
   * caller above had to decide "the name is free" from a lookup that answers 0
   * both for "absent" and for "the block could not be read". Appending on top of
   * a name that is already there leaves the first inode unreachable while it
   * still holds its blocks, and unlink() then clears only one record - "rm"
   * reports success and the name still resolves. The scan cannot be left to the
   * free-slot loop below either: that loop returns at the first free record,
   * which is in front of an entry that a removal earlier in the directory put
   * there. dir_lookup() walks every block once and reports a failed walk
   * through fs->lookup_err. */
  fs->lookup_err = 0u;
  if (novusfs_dir_lookup(fs, din->ino, name) != 0u) {
    kputs("[NOVS] dir_add: name already exists\n");
    return -1;
  }
  if (fs->lookup_err != 0u) {
    kputs("[NOVS] dir_add: directory unreadable, refusing to add\n");
    return -1;
  }

  /* First pass: reuse a slot freed by an earlier removal. */
  for (i = 0; i < slots; i++) {
    UINT64 cur = dir_slot_block(fs, din, i, &off, 0);
    novusfs_dirent_t cur_de;

    if (cur == 0) {
      break;
    }
    if (novusfs_read_block(fs, cur, fs->blkbuf) != 0) {
      return -1;
    }
    memcpy(&cur_de, fs->blkbuf + off, sizeof(cur_de));
    if (cur_de.ino == 0) {
      memcpy(fs->blkbuf + off, &de, sizeof(de));
      din->mtime = ++fs->mtime_counter;
      return dir_write_block(fs, txid, cur, fs->blkbuf);
    }
  }

  /* Second pass: append one slot, growing the directory as needed. */
  /* size advances only after the block image is staged successfully;
   * removed trailing slots remain part of the array and can be reused.
   * A failed block write returns before publishing the larger size. */
  i = slots;
  blk = dir_slot_block(fs, din, i, &off, 1);
  if (blk == 0) {
    return -1;
  }
  if (off == 0) {
    /* The slot opens a brand new block: start from zeroes so the
     * remaining slots read as free. */
    memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);
  } else if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
    return -1;
  }
  memcpy(fs->blkbuf + off, &de, sizeof(de));
  if (dir_write_block(fs, txid, blk, fs->blkbuf) != 0) {
    return -1;
  }
  din->size = (UINT32)((i + 1u) * NOVUSFS_DIRENT_SIZE);
  din->mtime = ++fs->mtime_counter;
  return 0;
}

int novusfs_dir_remove(novusfs_fs_t *fs, novusfs_inode_t *din,
                       const char *name, UINT64 txid) {
  UINT64 slots;
  UINT64 i;

  if (fs == NULL || din == NULL || name == NULL || name[0] == '\0') {
    return -1;
  }
  /* "." and ".." are this directory's own records, written by dir_init() and
   * rewritten by dir_set_parent(). They are not removable entries: clearing
   * them leaves a directory with no self reference (or, for "..", no parent
   * link, which makes dir_set_parent() fail "no .. anywhere" on the next
   * move). dir_add() still accepts both because dir_init() writes them. */
  if (name[0] == '.' &&
      (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
    return -1;
  }
  if (din->mode != NOVUSFS_IDIR) {
    return -1;
  }
  slots = dir_slots(din);
  for (i = 0; i < slots; i++) {
    UINT64 off;
    UINT64 blk = dir_slot_block(fs, din, i, &off, 0);
    novusfs_dirent_t de;

    if (blk == 0) {
      break;
    }
    if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
      return -1;
    }
    memcpy(&de, fs->blkbuf + off, sizeof(de));
    if (de.ino != 0 && dir_name_eq(&de, name)) {
      /* Clearing only ino preserves the slot's place and keeps size (and
       * every later record index) unchanged for readers and future reuse.
       * Later inserts can reuse the hole without renumbering other entries. */
      de.ino = 0;
      memcpy(fs->blkbuf + off, &de, sizeof(de));
      if (dir_write_block(fs, txid, blk, fs->blkbuf) != 0) {
        return -1;
      }
      din->mtime = ++fs->mtime_counter;
      return 0;
    }
  }
  return -1; /* not found */
}

/* "." and ".." always land in the first block of a freshly allocated
 * directory, so both are staged into one block image and emitted as ONE
 * redo record.
 *
 * Doing it as two novusfs_dir_add() calls would be wrong: the second
 * call stages its image from the copy on disk, which until the
 * transaction commits still lacks the first entry - the two records
 * would describe the same block and the later one would silently drop
 * ".". The general rule for M2 is therefore: a given block is logged at
 * most once per transaction.
 */
int novusfs_dir_init(novusfs_fs_t *fs, novusfs_inode_t *din,
                     UINT32 parent_ino, UINT64 txid) {
  novusfs_dirent_t de;
  UINT64 off;
  UINT64 blk;

  if (fs == NULL || din == NULL || din->ino == 0) {
    return -1;
  }
  if (din->mode != NOVUSFS_IDIR || din->size != 0) {
    return -1; /* only meaningful on a freshly allocated directory */
  }
  blk = dir_slot_block(fs, din, 0, &off, 1);
  if (blk == 0 || off != 0) {
    return -1;
  }
  memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);

  memset(&de, 0, sizeof(de));
  de.ino = din->ino;
  de.rec_len = (UINT16)NOVUSFS_DIRENT_SIZE;
  de.name_len = 1u;
  de.name[0] = '.';
  memcpy(fs->blkbuf, &de, sizeof(de));

  memset(&de, 0, sizeof(de));
  de.ino = parent_ino;
  de.rec_len = (UINT16)NOVUSFS_DIRENT_SIZE;
  de.name_len = 2u;
  de.name[0] = '.';
  de.name[1] = '.';
  memcpy(fs->blkbuf + NOVUSFS_DIRENT_SIZE, &de, sizeof(de));

  if (dir_write_block(fs, txid, blk, fs->blkbuf) != 0) {
    return -1;
  }
  din->size = 2u * NOVUSFS_DIRENT_SIZE;
  din->mtime = ++fs->mtime_counter;
  return 0;
}

/* Rewrite only the ".." entry's inode number. One block image, one redo
 * record: a remove-then-add pair would stage the same block twice and the
 * second record would undo the first at replay time. */
int novusfs_dir_set_parent(novusfs_fs_t *fs, novusfs_inode_t *din,
                           UINT32 parent_ino, UINT64 txid) {
  UINT64 slots;
  UINT64 i;

  if (fs == NULL || din == NULL || parent_ino == 0u || din->ino == 0u) {
    return -1;
  }
  if (din->mode != NOVUSFS_IDIR) {
    return -1;
  }
  slots = dir_slots(din);
  for (i = 0; i < slots; i++) {
    UINT64 off;
    UINT64 blk = dir_slot_block(fs, din, i, &off, 0);
    novusfs_dirent_t de;

    if (blk == 0) {
      break;
    }
    if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
      return -1;
    }
    memcpy(&de, fs->blkbuf + off, sizeof(de));
    if (de.ino != 0 && de.name_len == 2u && de.name[0] == '.' &&
        de.name[1] == '.') {
      if (de.ino == parent_ino) {
        return 0; /* already right: no block rewritten, no log record */
      }
      de.ino = parent_ino;
      memcpy(fs->blkbuf + off, &de, sizeof(de));
      if (dir_write_block(fs, txid, blk, fs->blkbuf) != 0) {
        return -1;
      }
      din->mtime = ++fs->mtime_counter;
      return 0;
    }
  }
  return -1; /* no ".." anywhere: the directory is not one dir_init made */
}

int novusfs_dir_readdir(novusfs_fs_t *fs, UINT32 dir_ino,
                        novusfs_readdir_cb cb, void *ctx) {
  novusfs_inode_t din;
  UINT64 slots;
  UINT64 i;
  UINT64 cached = 0;
  int have = 0;

  if (cb == NULL) {
    return -1;
  }
  if (novusfs_inode_read(fs, dir_ino, &din) != 0) {
    return -1;
  }
  if (din.mode != NOVUSFS_IDIR) {
    return -1;
  }
  slots = dir_slots(&din);
  for (i = 0; i < slots; i++) {
    UINT64 off;
    UINT64 blk = dir_slot_block(fs, &din, i, &off, 0);
    novusfs_dirent_t de;
    char nbuf[NOVUSFS_NAME_MAX + 1u];

    if (blk == 0) {
      break;
    }
    if (!have || cached != blk) {
      if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
        return -1;
      }
      cached = blk;
      have = 1;
    }
    memcpy(&de, fs->blkbuf + off, sizeof(de));
    if (de.ino == 0 || de.name_len > NOVUSFS_NAME_MAX) {
      continue;
    }
    memcpy(nbuf, de.name, de.name_len);
    nbuf[de.name_len] = '\0';
    /* The cached image lives in fs->blkbuf, and the callback is free to run
     * any other FS call: novusfs_read(), novusfs_stat(), a lookup - each of
     * them reuses that same buffer. Keeping the cache valid across the call
     * made every entry after the first one decode from whatever the callback
     * left behind (a host check saw a 26-entry directory read back as one
     * entry). Drop it and re-read for the next slot. */
    have = 0;
    cb(ctx, de.ino, nbuf);
  }
  return 0;
}
