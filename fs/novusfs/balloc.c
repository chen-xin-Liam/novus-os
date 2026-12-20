/**
 * Novus OS - NovusFS free block bitmap (data block allocator), M2.
 *
 * The bitmap immediately follows the reserved Merkle region and covers
 * exactly the data area: bit `i` describes absolute block
 * `data_start + i`, 1 == in use. It is manipulated through the
 * novuslib-rs bitmap primitives already used by the PMM (README 16.4),
 * so no second bit-manipulation implementation exists in the tree.
 *
 * M2 scans the bitmap linearly; the region is one block (4096 bytes ==
 * 32768 bits) which comfortably covers the 16 MiB ramdisk, and the
 * scan is a single read-modify-write per bitmap block.
 *
 * Every helper here may clobber fs->scratch; callers must keep their
 * own data in fs->blkbuf instead.
 */

#include "novusfs.h"
#include "errno.h"

/* Translate an absolute block number into a bitmap bit index. */
static int bmap_bit_of(novusfs_fs_t *fs, UINT64 blk, UINT64 *bit) {
  if (fs == NULL || !fs->mounted || blk < fs->data_start) {
    return -1;
  }
  if (blk - fs->data_start >= fs->data_blocks) {
    return -1;
  }
  *bit = blk - fs->data_start;
  return 0;
}

/* Which bitmap block holds `bit`, and at which byte offset. */
static int bmap_locate(novusfs_fs_t *fs, UINT64 bit, UINT64 *blk,
                       UINT64 *off) {
  UINT64 byte_off = bit / 8u;
  UINT64 b = byte_off / NOVUSFS_BLOCK_SIZE;

  if (b >= fs->sb.free_bmap_blocks) {
    return -1;
  }
  *blk = fs->sb.free_bmap_start + b;
  *off = byte_off % NOVUSFS_BLOCK_SIZE;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Staged bitmap block                                                 */
/* ------------------------------------------------------------------ */

/* Hand a dirty image to the medium.  Returns 0 on success. */
int novusfs_bmap_sync(novusfs_fs_t *fs) {
  if (fs == NULL || !fs->mounted || !fs->bmap_dirty) {
    return 0;
  }
  if (novusfs_write_block(fs, fs->bmap_blk, fs->bmapbuf) != 0) {
    return -1;
  }
  fs->bmap_dirty = 0;
  return 0;
}

/* Fold the dirty image into `txid` so the allocation becomes durable in the
 * same commit as the inode that names the block.  Called by novusfs_wal_commit()
 * before the commit marker is appended. */
int novusfs_bmap_commit(novusfs_fs_t *fs, UINT64 txid) {
  if (fs == NULL || !fs->mounted || !fs->bmap_dirty) {
    return 0;
  }
  if (novusfs_wal_log_block(fs, txid, fs->bmap_blk, fs->bmapbuf,
                    NOVUSFS_BLOCK_SIZE) != 0) {
    return -1;
  }
  /* The redo that commit() runs writes the home block right after the
   * marker, so the image on disk is current once the transaction lands. */
  fs->bmap_dirty = 0;
  return 0;
}

/* Drop the cached image without writing it.  Needed whenever the bitmap
 * block on the medium is replaced behind the cache's back (format). */
void novusfs_bmap_invalidate(novusfs_fs_t *fs) {
  if (fs == NULL) {
    return;
  }
  fs->bmap_blk = 0;
  fs->bmap_dirty = 0;
}

/* Return the editable image of bitmap block `bblk`, loading it when it is
 * not the one already held.  Only one block is cached: a volume large enough
 * to need several bitmap blocks still touches one of them per allocation. */
static UINT8 *bmap_image(novusfs_fs_t *fs, UINT64 bblk) {
  if (fs->bmapbuf == NULL) {
    return NULL;
  }
  if (fs->bmap_blk == bblk && fs->bmap_blk != 0) {
    return fs->bmapbuf;
  }
  if (fs->bmap_dirty) {
    /* One image is cached, so touching another block evicts this one. Inside
     * a transaction the dirty image has not been logged yet: the design is
     * that the block rides along with the commit (novusfs_bmap_commit), so
     * writing it home here would put a fresh allocation - or a staged free -
     * on the medium before the transaction that owns it. A failed commit
     * would then leave the bitmap claiming a block the inode never named, or
     * worse, freeing a block the inode still points at. Only volumes past
     * ~128 MiB have a second bitmap block, so this is rare, and refusing is
     * the safe answer: the caller reports "no room" instead of publishing
     * half a transaction. */
    if (fs->wal_active_txid != 0) {
      return NULL;
    }
    if (novusfs_bmap_sync(fs) != 0) {
      return NULL;
    }
  }
  if (novusfs_read_block(fs, bblk, fs->bmapbuf) != 0) {
    return NULL;
  }
  fs->bmap_blk = bblk;
  return fs->bmapbuf;
}

/* Finish an edit of the cached image.
 *
 * Inside a transaction the write is deferred to commit (that is the whole
 * point of the staging).  Outside one - formatting, the seed pass, a direct
 * write - there is no commit to ride along with, so the block goes straight
 * to the medium exactly as it used to. */
static int bmap_done(novusfs_fs_t *fs) {
  fs->bmap_dirty = 1;
  if (fs->wal_active_txid != 0) {
    return 0;
  }
  return novusfs_bmap_sync(fs);
}

int novusfs_balloc_is_used(novusfs_fs_t *fs, UINT64 blk) {
  UINT64 bit, bblk, boff;
  UINT8 *img;

  if (bmap_bit_of(fs, blk, &bit) != 0 ||
      bmap_locate(fs, bit, &bblk, &boff) != 0) {
    return -1;
  }
  img = bmap_image(fs, bblk);
  if (img == NULL) {
    return -1;
  }
  return (img[boff] >> (bit & 7u)) & 1u;
}

UINT64 novusfs_balloc_alloc(novusfs_fs_t *fs) {
  UINT64 b;

  if (fs == NULL || !fs->mounted) {
    return 0;
  }
  /* Walk the bitmap block by block: one read, one linear scan, one
   * update when a free bit turns up. */
  for (b = 0; b < fs->sb.free_bmap_blocks; b++) {
    UINT64 bblk = fs->sb.free_bmap_start + b;
    UINT64 base_bit = b * (UINT64)NOVUSFS_BLOCK_SIZE * 8u;
    UINT64 nbits = (UINT64)NOVUSFS_BLOCK_SIZE * 8u;
    UINT8 *img;
    INT64 idx;

    if (base_bit >= fs->data_blocks) {
      break;
    }
    if (fs->data_blocks - base_bit < nbits) {
      nbits = fs->data_blocks - base_bit;
    }
    img = bmap_image(fs, bblk);
    if (img == NULL) {
      return 0;
    }
    idx = novus_rs_bitmap_find_first_clear_run(img, nbits, 1);
    if (idx >= 0) {
      UINT64 bit = base_bit + (UINT64)idx;
      /* The bit and the inode that will name this block must reach the
       * medium together: a power cut in between used to leave the block
       * allocated with nothing pointing at it.  Inside a transaction the
       * block this image belongs to is logged at commit; outside one it is
       * written here. */
      novus_rs_bitmap_set(img, (UINT64)idx);
      if (bmap_done(fs) != 0) {
        img[(UINT64)idx / 8u] &= (UINT8)~(1u << ((UINT64)idx & 7u));
        return 0;
      }
      return fs->data_start + bit;
    }
  }
  return 0; /* data area exhausted */
}

void novusfs_balloc_free(novusfs_fs_t *fs, UINT64 blk) {
  UINT64 bit, bblk, boff;
  UINT8 *img;

  if (bmap_bit_of(fs, blk, &bit) != 0 ||
      bmap_locate(fs, bit, &bblk, &boff) != 0) {
    return;
  }
  img = bmap_image(fs, bblk);
  if (img == NULL) {
    return;
  }
  /* Clear the bit in place; LSB-first within the byte, matching the
   * novuslib-rs bit ordering. */
  img[boff] &= (UINT8)~(1u << (bit & 7u));
  (VOID)bmap_done(fs);
}

/* Mark `blk` used again, undoing a free that must not stand.
 *
 * The only caller is the failure path of an operation that already cleared
 * the block's owner: when the commit's redo could not be written home, the
 * inode on the medium still names the block, so handing it to the allocator
 * would let two files own one block. Returning it to "used" keeps the volume
 * in the state the caller is told about (the operation failed). */
int novusfs_balloc_reserve(novusfs_fs_t *fs, UINT64 blk) {
  UINT64 bit, bblk, boff;
  UINT8 *img;

  if (fs == NULL || !fs->mounted) {
    return -1;
  }
  if (bmap_bit_of(fs, blk, &bit) != 0 ||
      bmap_locate(fs, bit, &bblk, &boff) != 0) {
    return -1;
  }
  img = bmap_image(fs, bblk);
  if (img == NULL) {
    return -1;
  }
  img[boff] |= (UINT8)(1u << (bit & 7u));
  return bmap_done(fs);
}

struct novusfs_bmap_edit {
  novusfs_bmap_edit_t *next;
  UINT64 block;
  UINT8 image[NOVUSFS_BLOCK_SIZE];
};

int novusfs_bmap_stage_free(novusfs_fs_t *fs, novusfs_bmap_edit_t **edits,
                            UINT64 blk) {
  UINT64 bit, bblk, boff;
  novusfs_bmap_edit_t *edit;
  UINT8 mask;

  if (bmap_bit_of(fs, blk, &bit) != 0 ||
      bmap_locate(fs, bit, &bblk, &boff) != 0) {
    return SVC_EIO;
  }
  for (edit = *edits; edit != NULL && edit->block != bblk; edit = edit->next) {
  }
  if (edit == NULL) {
    edit = novusfs_alloc(sizeof(*edit));
    if (edit == NULL) {
      return SVC_ENOMEM;
    }
    if (novusfs_read_block(fs, bblk, edit->image) != 0) {
      novusfs_free(edit);
      return SVC_EIO;
    }
    edit->block = bblk;
    edit->next = *edits;
    *edits = edit;
  }
  mask = (UINT8)(1u << (bit & 7u));
  if ((edit->image[boff] & mask) == 0u) {
    return SVC_EIO;
  }
  edit->image[boff] &= (UINT8)~mask;
  return 0;
}

int novusfs_bmap_log_edits(novusfs_fs_t *fs, novusfs_bmap_edit_t *edits,
                           UINT64 txid) {
  UINT64 available = fs->wal_bytes - novusfs_wal_used_bytes(fs);
  UINT64 needed = novusfs_wal_entry_size(0u);
  novusfs_bmap_edit_t *edit;

  /* Resize starts with an empty WAL. Refuse rather than split the operation
   * if a volume with many bitmap blocks cannot fit this commit in the ring. */
  for (edit = edits; edit != NULL; edit = edit->next) {
    needed += novusfs_wal_entry_size(NOVUSFS_BLOCK_SIZE);
    if (needed >= available) {
      return SVC_ENOSPC;
    }
  }
  for (; edits != NULL; edits = edits->next) {
    if (novusfs_wal_log_block(fs, txid, edits->block, edits->image,
                              NOVUSFS_BLOCK_SIZE) != 0) {
      return SVC_EIO;
    }
  }
  return 0;
}

void novusfs_bmap_drop_edits(novusfs_bmap_edit_t *edits) {
  while (edits != NULL) {
    novusfs_bmap_edit_t *next = edits->next;

    novusfs_free(edits);
    edits = next;
  }
}

int novusfs_balloc_free_count_checked(novusfs_fs_t *fs, UINT64 *out) {
  UINT64 free_cnt = 0;
  UINT64 bit;

  if (fs == NULL || !fs->mounted) {
    return -1;
  }
  for (bit = 0; bit < fs->data_blocks; bit++) {
    UINT64 bblk, boff;
    UINT8 *img;

    if (bmap_locate(fs, bit, &bblk, &boff) != 0) {
      return -1;
    }
    /* A bitmap block is loaded only at its first byte; subsequent bits
     * in that block are counted from the same cached image. */
    if (boff == 0 || fs->bmap_blk != bblk) {
      img = bmap_image(fs, bblk);
      if (img == NULL) {
        return -1;
      }
    } else {
      img = fs->bmapbuf;
    }
    if (((img[boff] >> (bit & 7u)) & 1u) == 0u) {
      free_cnt++;
    }
  }
  *out = free_cnt;
  return 0;
}

UINT64 novusfs_balloc_free_count(novusfs_fs_t *fs) {
  UINT64 count;
  return novusfs_balloc_free_count_checked(fs, &count) == 0 ? count : 0;
}
