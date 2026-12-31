/**
 * Novus OS - NovusFS superblock, layout and raw block IO, M2.
 *
 * Layout (README 4.2), in 4096-byte blocks:
 *
 *   0                 superblock (primary)
 *   1                 superblock (backup, dual copy per 4.2.2)
 *   wal_start         WAL circular log          [wal_blocks]
 *   merkle_start      Merkle tree, RESERVED     [merkle_blocks]  (M3)
 *   free_bmap_start   free block bitmap         [free_bmap_blocks]
 *   inode_tbl_start   inode table               [inode_tbl_blocks]
 *   data_start        data blocks               [data_blocks]
 *
 * The Merkle region is carved out now even though M2 never writes a
 * node: sizing it from the data area means M3 can populate the tree
 * without moving a single block, which is what keeps the disk ABI
 * stable across milestones.
 *
 * The two superblock copies are written together on every flush and the
 * version counter is bumped first, so the older copy always remains
 * readable while the newer one is being written - the basis for the
 * "roll back to the previous superblock copy" rule of README 4.2.2.
 *
 * Nothing here panics: a superblock that fails magic or CRC falls back
 * to the other copy, and if both are damaged mount simply reports and
 * refuses (README 4.2.3).
 */

#include "novusfs.h"

/* Smallest image M2 will format: enough room for the metadata plus a
 * handful of data blocks. */
#define NOVUSFS_MIN_TOTAL_BLOCKS 160u

/* ------------------------------------------------------------------ */
/* Raw block IO (sector translation)                                   */
/* ------------------------------------------------------------------ */

int novusfs_read_block(novusfs_fs_t *fs, UINT64 blk, void *buf) {
  if (fs == NULL || fs->dev == NULL || buf == NULL) {
    return -1;
  }
  if (blk >= fs->dev->sector_count / NOVUSFS_SECTORS_PER_BLOCK ||
      (fs->sb.total_blocks != 0 && blk >= fs->sb.total_blocks)) {
    return -1; /* defensive: never issue an out-of-range transfer */
  }
  return blkdev_read(fs->dev, blk * (UINT64)NOVUSFS_SECTORS_PER_BLOCK,
                     NOVUSFS_SECTORS_PER_BLOCK, buf);
}

int novusfs_write_block(novusfs_fs_t *fs, UINT64 blk, const void *buf) {
  if (fs == NULL || fs->dev == NULL || buf == NULL) {
    return -1;
  }
  if (blk >= fs->dev->sector_count / NOVUSFS_SECTORS_PER_BLOCK ||
      (fs->sb.total_blocks != 0 && blk >= fs->sb.total_blocks)) {
    return -1;
  }
  return blkdev_write(fs->dev, blk * (UINT64)NOVUSFS_SECTORS_PER_BLOCK,
                      NOVUSFS_SECTORS_PER_BLOCK, buf);
}

/* ------------------------------------------------------------------ */
/* Scratch buffers                                                     */
/* ------------------------------------------------------------------ */

/* M3: allocator indirection. The default is the kernel heap; the boot
 * stage swaps in EFI AllocatePool before it touches the filesystem,
 * because kmalloc needs the kernel heap, which does not exist yet at
 * that point. */
static void *novusfs_default_alloc(UINT64 bytes) {
  return kmalloc(bytes);
}

static void novusfs_default_free(void *ptr) {
  kfree(ptr);
}

static novusfs_alloc_fn fs_alloc = novusfs_default_alloc;
static novusfs_free_fn  fs_free = novusfs_default_free;

void novusfs_set_allocator(novusfs_alloc_fn alloc_fn,
                           novusfs_free_fn free_fn) {
  fs_alloc = (alloc_fn != NULL) ? alloc_fn : novusfs_default_alloc;
  fs_free = (free_fn != NULL) ? free_fn : novusfs_default_free;
}

void *novusfs_alloc(UINT64 bytes) {
  return fs_alloc(bytes);
}

void novusfs_free(void *ptr) {
  fs_free(ptr);
}

static int alloc_buffers(novusfs_fs_t *fs) {
  fs->scratch = (UINT8 *)fs_alloc(NOVUSFS_BLOCK_SIZE);
  fs->blkbuf = (UINT8 *)fs_alloc(NOVUSFS_BLOCK_SIZE);
  fs->walbuf = (UINT8 *)fs_alloc(WAL_HDR_SIZE + WAL_MAX_PAYLOAD);
  fs->crcbuf = (UINT8 *)fs_alloc(WAL_CRC_PREFIX + WAL_MAX_PAYLOAD);
  fs->bmapbuf = (UINT8 *)fs_alloc(NOVUSFS_BLOCK_SIZE);

  if (fs->scratch == NULL || fs->blkbuf == NULL || fs->walbuf == NULL ||
      fs->crcbuf == NULL || fs->bmapbuf == NULL) {
    if (fs->scratch != NULL) { fs_free(fs->scratch); fs->scratch = NULL; }
    if (fs->blkbuf != NULL) { fs_free(fs->blkbuf); fs->blkbuf = NULL; }
    if (fs->walbuf != NULL) { fs_free(fs->walbuf); fs->walbuf = NULL; }
    if (fs->crcbuf != NULL) { fs_free(fs->crcbuf); fs->crcbuf = NULL; }
    if (fs->bmapbuf != NULL) { fs_free(fs->bmapbuf); fs->bmapbuf = NULL; }
    return -1;
  }
  fs->bmap_blk = 0;
  fs->bmap_dirty = 0;
  return 0;
}

static void free_buffers(novusfs_fs_t *fs) {
  if (fs->scratch != NULL) { fs_free(fs->scratch); fs->scratch = NULL; }
  if (fs->blkbuf != NULL) { fs_free(fs->blkbuf); fs->blkbuf = NULL; }
  if (fs->walbuf != NULL) { fs_free(fs->walbuf); fs->walbuf = NULL; }
  if (fs->crcbuf != NULL) { fs_free(fs->crcbuf); fs->crcbuf = NULL; }
  if (fs->bmapbuf != NULL) { fs_free(fs->bmapbuf); fs->bmapbuf = NULL; }
  fs->bmap_blk = 0;
  fs->bmap_dirty = 0;
}

/* ------------------------------------------------------------------ */
/* Superblock                                                          */
/* ------------------------------------------------------------------ */

/* CRC-32 over every byte of the structure except the trailing
 * checksum field itself. */
static UINT32 super_crc(const novusfs_super_t *sb) {
  UINT64 len = sizeof(*sb) - sizeof(sb->checksum);
  return novus_rs_crc32(0, (const UINT8 *)sb, len);
}

/* Check a contiguous region without overflowing its end. */
static int region_end(UINT64 start, UINT64 count, UINT64 limit, UINT64 *end) {
  if (start > limit || count > limit - start) {
    return 0;
  }
  *end = start + count;
  return 1;
}

/* Validate one copy: magic, version, geometry and checksum. */
static int super_valid(const novusfs_super_t *sb, UINT64 capacity) {
  UINT64 end, wal_bytes;

  if (sb->magic != NOVUSFS_MAGIC) {
    return 0;
  }
  if (sb->version != NOVUSFS_VERSION) {
    return 0;
  }
  if (sb->block_size != NOVUSFS_BLOCK_SIZE) {
    return 0;
  }
  if (sb->checksum != super_crc(sb)) {
    return 0;
  }
  if (sb->total_blocks < NOVUSFS_MIN_TOTAL_BLOCKS ||
      sb->total_blocks > capacity || sb->wal_blocks != NOVUSFS_WAL_BLOCKS ||
      sb->wal_start != (UINT64)NOVUSFS_SB_BACKUP + 1u ||
      sb->free_bmap_blocks == 0 || sb->inode_count == 0 ||
      sb->inode_count > NOVUSFS_MAX_INODES ||
      sb->root_inode >= sb->inode_count ||
      sb->inode_tbl_blocks < (sb->inode_count + NOVUSFS_INODES_PER_BLOCK - 1u) /
                             NOVUSFS_INODES_PER_BLOCK) {
    return 0;
  }
  if (!region_end(sb->wal_start, sb->wal_blocks, sb->total_blocks, &end) ||
      sb->merkle_start != end ||
      !region_end(sb->merkle_start, sb->merkle_blocks, sb->total_blocks, &end) ||
      sb->free_bmap_start != end ||
      !region_end(sb->free_bmap_start, sb->free_bmap_blocks, sb->total_blocks, &end) ||
      sb->inode_tbl_start != end ||
      !region_end(sb->inode_tbl_start, sb->inode_tbl_blocks, sb->total_blocks, &end) ||
      sb->total_blocks - end < 16u) {
    return 0;
  }
  /* The free bitmap covers exactly free_bmap_blocks * 4096 * 8 data
   * blocks. A larger volume would accept writes and then silently report
   * ENOSPC once the bitmap ran out. */
  if ((sb->total_blocks - end) >
      sb->free_bmap_blocks * (UINT64)NOVUSFS_BLOCK_SIZE * 8u) {
    return 0;
  }
  wal_bytes = sb->wal_blocks * (UINT64)NOVUSFS_BLOCK_SIZE;
  if (sb->wal_write_ptr >= wal_bytes || sb->wal_tail_ptr >= wal_bytes ||
      ((sb->wal_write_ptr | sb->wal_tail_ptr) & 7u) != 0) {
    return 0;
  }
  return 1;
}

/* Versions are 32-bit serial numbers. Adjacent updates remain ordered
 * across wraparound; equal or half-range-separated versions prefer primary. */
static int super_newer(UINT32 candidate, UINT32 current) {
  UINT32 delta = candidate - current;
  return delta != 0 && delta < 0x80000000u;
}

/* Derive the values that are pure functions of the geometry. */
static void super_derive(novusfs_fs_t *fs) {
  /* The data area is the suffix after the inode table; the bitmap and
   * inode-table starts are stored geometry, while its end is total_blocks.
   * WAL sizing is independent and is used for ring offsets, not sectors. */
  fs->data_start = fs->sb.inode_tbl_start + fs->sb.inode_tbl_blocks;
  fs->data_blocks = fs->sb.total_blocks - fs->data_start;
  fs->wal_bytes = fs->sb.wal_blocks * (UINT64)NOVUSFS_BLOCK_SIZE;
}

static int super_write_copy(novusfs_fs_t *fs, UINT64 blk,
                            const novusfs_super_t *sb) {
  memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);
  memcpy(fs->blkbuf, sb, sizeof(*sb));
  return novusfs_write_block(fs, blk, fs->blkbuf);
}

/* Undo the fields novusfs_super_flush() stamped into sb when the pair could
 * not be published.
 *
 * It deliberately does not restore the whole struct. `last_sb` is the last
 * *published* superblock, i.e. one generation older; the ring pointers
 * (wal_write_ptr / wal_tail_ptr) are advanced by the transaction in flight,
 * not by this flush. Assigning the struct back rewound them to the previous
 * group, so the retried flush published "ring empty" while this
 * transaction's records still sat after the tail. The redo walk then found
 * no group to replay, the home blocks kept their old contents, and
 * novusfs_wal_commit_applied() still returned 0 - a truncate that freed
 * nothing and wrote no inode reported success. */
static void super_restore_stamp(novusfs_fs_t *fs,
                                const novusfs_super_t *old) {
  fs->sb.magic = old->magic;
  fs->sb.version = old->version;
  fs->sb.block_size = old->block_size;
  fs->sb.sb_version = old->sb_version;
  fs->sb.checksum = old->checksum;
}

int novusfs_super_flush(novusfs_fs_t *fs) {
  novusfs_super_t old;
  int have_old;

  if (fs == NULL || fs->dev == NULL || fs->blkbuf == NULL) {
    return -1;
  }
  have_old = fs->last_sb_valid != 0u;
  old = fs->last_sb;
  fs->sb.magic = NOVUSFS_MAGIC;
  fs->sb.version = NOVUSFS_VERSION;
  fs->sb.block_size = NOVUSFS_BLOCK_SIZE;
  fs->sb.sb_version++;
  fs->sb.checksum = super_crc(&fs->sb);

  /* This is an ordered pair of block writes, not an atomic pair: a failure
   * after the primary write can leave the backup carrying older bytes.
   * Mount validates both copies and selects the newer valid version.  That
   * rule makes a half-written pair dangerous in the other direction too: if
   * the primary succeeded and only the backup failed, mount would select the
   * new primary even though this flush reports failure and the caller is
   * rolling back its transaction.  Put the previous copy back on both slots
   * before returning the error so a failed flush leaves no new version
   * visible. */
  if (super_write_copy(fs, NOVUSFS_SB_PRIMARY, &fs->sb) != 0) {
    /* A failed write is not proof the medium is untouched: a controller can
     * report the error after the block (or a prefix of it) already landed,
     * and a partial 4 KiB write can still contain the whole superblock
     * struct.  The backup slot is still the old copy, so leaving a newer
     * valid primary behind would make mount select it and publish the
     * transaction this call is reporting as failed.  Put the previous copy
     * back on the primary slot and flush it, exactly as the backup-write
     * failure below does. */
    if (have_old) {
      int wr = super_write_copy(fs, NOVUSFS_SB_PRIMARY, &old);
      int fl = blkdev_flush(fs->dev);

      if (wr != 0 || fl != 0) {
        kputs("[NOVS] WARN superblock rollback incomplete after primary write failed\n");
      }
      super_restore_stamp(fs, &old);
    }
    return -1;
  }
  if (super_write_copy(fs, NOVUSFS_SB_BACKUP, &fs->sb) != 0) {
    /* The primary carries the new version while the backup does not. */
    if (have_old) {
      if (super_write_copy(fs, NOVUSFS_SB_PRIMARY, &old) != 0 ||
          super_write_copy(fs, NOVUSFS_SB_BACKUP, &old) != 0) {
        kputs("[NOVS] WARN superblock rollback incomplete after backup write failed\n");
      } else {
        (VOID)blkdev_flush(fs->dev);
      }
      super_restore_stamp(fs, &old);
    }
    return -1;
  }
  /* Both copies carry the mount pointer, and the device only acknowledges
   * them into its write cache. A power loss before the cache reaches the
   * medium leaves the previous version (or a torn pair) behind even though
   * the redo it describes is already durable, so the pair is not usable as
   * a commit point until this flush returns. */
  if (blkdev_flush(fs->dev) != 0) {
    /* A failed cache flush leaves it unknown which of the new copies will
     * survive; write the previous pair back and flush it too, so a later
     * successful flush cannot publish a superblock this call reported as
     * failed. */
    if (have_old) {
      if (super_write_copy(fs, NOVUSFS_SB_PRIMARY, &old) != 0 ||
          super_write_copy(fs, NOVUSFS_SB_BACKUP, &old) != 0 ||
          blkdev_flush(fs->dev) != 0) {
        kputs("[NOVS] WARN superblock rollback incomplete after flush failed\n");
      }
      super_restore_stamp(fs, &old);
    }
    return -1;
  }
  fs->last_sb = fs->sb;
  fs->last_sb_valid = 1u;
  return 0;
}

int novusfs_super_read(novusfs_fs_t *fs, blkdev_t *dev) {
  novusfs_super_t primary, backup;
  UINT64 total_blocks;
  int primary_ok = 0, backup_ok = 0;

  if (fs == NULL || dev == NULL) {
    return -1;
  }
  /* The memset below would drop the scratch buffers of a session that is
   * still live (novusfs_format() leaves the volume mounted) and the caller
   * would leak them - 16 KiB every time, on a kernel heap that a repeated
   * "format, then mount" sequence would eat. Refuse instead: an unmount is
   * the only way one session ends, and that also keeps two buffer sets from
   * ever pointing at the same device. */
  if (fs->mounted) {
    kputs("[NOVS] WARN mount refused: filesystem is still mounted\n");
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  total_blocks = dev->sector_count / NOVUSFS_SECTORS_PER_BLOCK;
  if (total_blocks < NOVUSFS_MIN_TOTAL_BLOCKS) {
    kputs("[NOVS] WARN image too small for NovusFS\n");
    return -1;
  }
  if (alloc_buffers(fs) != 0) {
    kputs("[NOVS] WARN out of memory for FS buffers\n");
    return -1;
  }
  fs->sb.total_blocks = total_blocks;

  /* Keep the device capacity in fs->sb until both copies are read. */
  if (novusfs_read_block(fs, NOVUSFS_SB_PRIMARY, fs->blkbuf) == 0) {
    memcpy(&primary, fs->blkbuf, sizeof(primary));
    primary_ok = super_valid(&primary, total_blocks);
  }
  if (novusfs_read_block(fs, NOVUSFS_SB_BACKUP, fs->blkbuf) == 0) {
    memcpy(&backup, fs->blkbuf, sizeof(backup));
    backup_ok = super_valid(&backup, total_blocks);
  }
  if (!primary_ok) {
    kputs("[NOVS] WARN primary superblock bad, trying backup\n");
  }
  if (primary_ok || backup_ok) {
    if (backup_ok && (!primary_ok ||
                      super_newer(backup.sb_version, primary.sb_version))) {
      memcpy(&fs->sb, &backup, sizeof(backup));
      kputs("[NOVS] mounted from backup superblock\n");
    } else {
      memcpy(&fs->sb, &primary, sizeof(primary));
    }
    super_derive(fs);
    fs->last_sb = fs->sb;
    fs->last_sb_valid = 1u;
    fs->mounted = 1;
    fs->next_txid = 1;
    return 0;
  }

  kputs("[NOVS] ERROR both superblock copies unusable, mount refused\n");
  free_buffers(fs);
  memset(fs, 0, sizeof(*fs));
  return -1;
}

int novusfs_format_layout(novusfs_fs_t *fs, blkdev_t *dev) {
  UINT64 total_blocks;
  UINT64 meta_fixed;
  UINT64 merkle;
  UINT64 b;

  if (fs == NULL || dev == NULL) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;

  total_blocks = dev->sector_count / NOVUSFS_SECTORS_PER_BLOCK;
  if (total_blocks < NOVUSFS_MIN_TOTAL_BLOCKS) {
    kputs("[NOVS] WARN cannot format: image too small\n");
    return -1;
  }
  if (alloc_buffers(fs) != 0) {
    kputs("[NOVS] WARN out of memory for FS buffers\n");
    return -1;
  }
  meta_fixed = (UINT64)NOVUSFS_SB_BACKUP + 1u +
               (UINT64)NOVUSFS_WAL_BLOCKS +
               (UINT64)NOVUSFS_BMAP_BLOCKS +
               (UINT64)NOVUSFS_INODE_TBL_BLOCKS;
  /* Reserve from total_blocks, not from the data area: the tree covers
   * the bitmap and the inode table as well (see novusfs.h). */
  merkle = novusfs_merkle_reserve(total_blocks);
  if (meta_fixed + merkle >= total_blocks) {
    merkle = 0; /* no room to reserve anything: M3 will notice */
  }
  /* Refuse a volume whose data suffix cannot be covered by the single
   * free-bitmap block; otherwise every write past that point fails with
   * ENOSPC even though the disk is mostly empty. */
  if ((total_blocks - meta_fixed - merkle) >
      (UINT64)NOVUSFS_BMAP_BLOCKS * (UINT64)NOVUSFS_BLOCK_SIZE * 8u) {
    kputs("[NOVS] WARN image too large for the free bitmap\n");
    free_buffers(fs);
    memset(fs, 0, sizeof(*fs));
    return -1;
  }

  /* Regions are contiguous and each start is the prior region's end:
   * the reserved tree sits between WAL and bitmap, while the data suffix
   * begins only after the fixed-size bitmap and inode table. */
  fs->sb.magic = NOVUSFS_MAGIC;
  fs->sb.version = NOVUSFS_VERSION;
  fs->sb.block_size = NOVUSFS_BLOCK_SIZE;
  fs->sb.total_blocks = total_blocks;
  fs->sb.inode_count = NOVUSFS_MAX_INODES;
  fs->sb.inode_tbl_blocks = NOVUSFS_INODE_TBL_BLOCKS;
  fs->sb.free_bmap_blocks = NOVUSFS_BMAP_BLOCKS;
  fs->sb.wal_start = (UINT64)NOVUSFS_SB_BACKUP + 1u;
  fs->sb.wal_blocks = NOVUSFS_WAL_BLOCKS;
  fs->sb.merkle_start = fs->sb.wal_start + fs->sb.wal_blocks;
  fs->sb.merkle_blocks = merkle;
  fs->sb.free_bmap_start = fs->sb.merkle_start + merkle;
  fs->sb.inode_tbl_start = fs->sb.free_bmap_start + fs->sb.free_bmap_blocks;
  fs->sb.wal_write_ptr = 0;
  fs->sb.wal_tail_ptr = 0;
  fs->sb.root_inode = 0;   /* set by the caller once the root exists */
  fs->sb.sb_version = 0;

  super_derive(fs);
  if (fs->data_blocks < 16u) {
    kputs("[NOVS] WARN cannot format: no usable data area\n");
    free_buffers(fs);
    memset(fs, 0, sizeof(*fs));
    return -1;
  }

  /* Zero the WAL region: an empty ring must not contain stale bytes
   * that a later scan could mistake for records. */
  memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);
  for (b = 0; b < fs->sb.wal_blocks; b++) {
    if (novusfs_write_block(fs, fs->sb.wal_start + b, fs->blkbuf) != 0) {
      kputs("[NOVS] WARN WAL zeroing failed\n");
      free_buffers(fs);
      memset(fs, 0, sizeof(*fs));
      return -1;
    }
  }

  /* Empty bitmap: every data block starts free. */
  for (b = 0; b < fs->sb.free_bmap_blocks; b++) {
    if (novusfs_write_block(fs, fs->sb.free_bmap_start + b, fs->blkbuf) != 0) {
      kputs("[NOVS] WARN bitmap init failed\n");
      free_buffers(fs);
      memset(fs, 0, sizeof(*fs));
      return -1;
    }
  }

  /* A bitmap image cached by an earlier session is now stale: formatting
   * just replaced the block on the medium.  Writing that image back would
   * clear the allocation bits of everything the seed pass sets from here
   * on, so the cache has to be dropped before the first allocation. */
  novusfs_bmap_invalidate(fs);

  /* Empty inode table: mode == NOVUSFS_IFREE everywhere. */  for (b = 0; b < fs->sb.inode_tbl_blocks; b++) {
    if (novusfs_write_block(fs, fs->sb.inode_tbl_start + b, fs->blkbuf) != 0) {
      kputs("[NOVS] WARN inode table init failed\n");
      free_buffers(fs);
      memset(fs, 0, sizeof(*fs));
      return -1;
    }
  }

  fs->mounted = 1;
  fs->next_txid = 1;
  return novusfs_super_flush(fs);
}

/* Detach from the device and hand the scratch buffers back to the heap.
 * The image itself is left untouched, so a following novusfs_mount()
 * sees exactly what was on disk (this is what the selftest uses to
 * prove that data survives a remount). */
void novusfs_unmount(novusfs_fs_t *fs) {
  if (fs == NULL) {
    return;
  }
  /* No transaction may still be open, but a dirty bitmap image must not be
   * dropped silently: writing it through keeps the medium's copy of the
   * allocator in step with what this session handed out. */
  (void)novusfs_bmap_sync(fs);
  /* A WAL state that still names an active transaction would make the next
   * mount replay a transaction this session never committed. */
  fs->wal_active_txid = 0;
  free_buffers(fs);
  memset(fs, 0, sizeof(*fs));
}

void novusfs_dump_layout(novusfs_fs_t *fs) {
  if (fs == NULL || !fs->mounted) {
    kputs("[NOVS] layout: not mounted\n");
    return;
  }
  kputs("[NOVS] layout total=");
  kputs_hex(fs->sb.total_blocks);
  kputs(" wal@");
  kputs_hex(fs->sb.wal_start);
  kputs(" merkle@");
  kputs_hex(fs->sb.merkle_start);
  kputs(" bmap@");
  kputs_hex(fs->sb.free_bmap_start);
  kputs(" inode@");
  kputs_hex(fs->sb.inode_tbl_start);
  kputs(" data@");
  kputs_hex(fs->data_start);
  kputs("\n");
}
