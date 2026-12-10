/**
 * Novus OS - ext4 allocation (M12).
 *
 * The free space of a block group is described by two bitmaps: one bit
 * per block and one bit per inode. The driver keeps the free counters in
 * the group descriptors and the superblock in step with them.
 */

#include "kernel.h"
#include "blkdev.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

int ext4_sb_store(ext4_fs_t *fs);
UINT8 *ext4_bitmap_buffer(void);

/* A flex group shares one pair of bitmaps between eight groups, and the
 * shared bitmaps live in the first group of the flex group. */
static UINT32 flex_first_group(const ext4_fs_t *fs, UINT32 g) {
  if ((fs->feature_incompat & EXT4_INCOMPAT_FLEX_BG) != 0u) {
    return (g / 8u) * 8u;
  }
  return g;
}

static UINT64 flex_first_block(const ext4_fs_t *fs, UINT32 g) {
  UINT32 flex = flex_first_group(fs, g);

  return (UINT64)flex * fs->blocks_per_group + fs->first_data_block;
}

/* Blocks one bitmap of a flex group can describe: the block is 8 bits per
 * byte, and a flex group never spans more than eight groups. */
static UINT32 flex_block_bits(const ext4_fs_t *fs, UINT32 flex, UINT32 *span) {
  UINT32 groups = fs->group_count - flex;
  UINT64 bits = (UINT64)fs->block_size * 8u;

  if (groups > 8u) {
    groups = 8u;
  }
  if (bits > (UINT64)groups * fs->blocks_per_group) {
    bits = (UINT64)groups * fs->blocks_per_group;
  }
  *span = groups;
  return (UINT32)bits;
}

int ext4_alloc_block(ext4_fs_t *fs, UINT64 *out) {
  UINT8 *bitmap = ext4_bitmap_buffer();
  UINT32 g;

  if (fs == NULL || out == NULL || fs->read_only != 0u) {
    return -1;
  }
  for (g = 0; g < fs->group_count; g++) {
    UINT32 flex = flex_first_group(fs, g);
    UINT32 span;
    UINT32 bits;
    UINT64 base;
    UINT64 bitmap_blk;
    UINT32 i;

    /* The bitmap is shared, so scanning it once per group would walk the
     * same bits (and charge the same block) eight times. */
    if (g != flex) {
      continue;
    }
    bits = flex_block_bits(fs, flex, &span);
    base = flex_first_block(fs, g);
    bitmap_blk = fs->groups[flex].block_bitmap;
    if (ext4_blk_read(fs, bitmap_blk, bitmap) != 0) {
      continue;
    }
    for (i = 0; i < bits; i++) {
      UINT64 blk;
      UINT32 owner;

      if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) != 0u) {
        continue; /* already used */
      }
      blk = base + i;
      if (blk >= fs->blocks_count) {
        break;
      }
      /* In a flex group the bit is shared, but the free counter it has to
       * come off belongs to the group the block actually lives in. */
      owner = flex + (UINT32)(i / fs->blocks_per_group);
      if (owner >= flex + span) {
        break;
      }
      if (fs->groups[owner].free_blocks == 0u) {
        continue; /* that group is full even though the flex is not */
      }
      bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
      if (ext4_blk_write(fs, bitmap_blk, bitmap) != 0) {
        return -1;
      }
      /* The bitmap belongs to the flex leader's descriptor, so its crc32c
       * travels with that descriptor, not with the group that lost the
       * block. */
      ext4_csum_bitmap_store(fs, flex, 0, bitmap);
      fs->groups[owner].free_blocks--;
      if (fs->free_blocks > 0u) {
        fs->free_blocks--;
      }
      (void)ext4_group_update(fs, owner);
      if (flex != owner) {
        (void)ext4_group_update(fs, flex);
      }
      (void)ext4_sb_store(fs);
      *out = blk;
      return 0;
    }
  }
  return -1;
}

int ext4_free_block(ext4_fs_t *fs, UINT64 blk) {
  UINT8 *bitmap = ext4_bitmap_buffer();
  UINT32 g;
  UINT32 flex;
  UINT64 base;
  UINT32 i;

  if (fs == NULL) {
    return -1;
  }
  if (blk < fs->first_data_block) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  g = (UINT32)((blk - fs->first_data_block) / fs->blocks_per_group);
  if (g >= fs->group_count) {
    return -1;
  }
  flex = flex_first_group(fs, g);
  base = flex_first_block(fs, g);
  if (blk < base) {
    return -1;
  }
  i = (UINT32)(blk - base);
  if (i >= fs->block_size * 8u) {
    return -1;
  }
  if (ext4_blk_read(fs, fs->groups[flex].block_bitmap, bitmap) != 0) {
    return -1;
  }
  /* A block that is already free is not this caller's to release: paying the
   * free counters a second time lets the allocator hand the same block to two
   * owners, which is the cross-linked shape e2fsck reports as multiply-claimed
   * blocks. The bit is the authority, so refuse and leave the counters alone. */
  if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) == 0u) {
    return -1;
  }
  bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
  if (ext4_blk_write(fs, fs->groups[flex].block_bitmap, bitmap) != 0) {
    return -1;
  }
  ext4_csum_bitmap_store(fs, flex, 0, bitmap);
  fs->groups[g].free_blocks++;
  fs->free_blocks++;
  (void)ext4_group_update(fs, g);
  if (flex != g) {
    (void)ext4_group_update(fs, flex);
  }
  (void)ext4_sb_store(fs);
  return 0;
}

int ext4_alloc_inode(ext4_fs_t *fs, UINT32 *out) {
  UINT8 *bitmap = ext4_bitmap_buffer();
  UINT32 g;

  if (fs == NULL || out == NULL || fs->read_only != 0u) {
    return -1;
  }
  for (g = 0; g < fs->group_count; g++) {
    UINT32 flex = flex_first_group(fs, g);
    UINT64 bitmap_blk;
    UINT64 first_ino;
    UINT32 groups;
    UINT64 bits;
    UINT32 i;

    if (g != flex) {
      continue; /* the bitmap is shared inside a flex group */
    }
    bitmap_blk = fs->groups[flex].inode_bitmap;
    first_ino = (UINT64)flex * fs->inodes_per_group + 1u;
    groups = fs->group_count - flex;
    if (groups > 8u) {
      groups = 8u;
    }
    bits = (UINT64)fs->block_size * 8u;
    if (bits > (UINT64)groups * fs->inodes_per_group) {
      bits = (UINT64)groups * fs->inodes_per_group;
    }
    if (ext4_blk_read(fs, bitmap_blk, bitmap) != 0) {
      continue;
    }
    for (i = 0; i < (UINT32)bits; i++) {
      UINT32 ino;
      UINT32 owner;

      if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) != 0u) {
        continue;
      }
      ino = (UINT32)(first_ino + i);
      if (ino == 0u || ino > fs->inodes_count) {
        break;
      }
      owner = flex + (UINT32)(i / fs->inodes_per_group);
      if (owner >= flex + groups) {
        break;
      }
      if (fs->groups[owner].free_inodes == 0u) {
        continue;
      }
      bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
      if (ext4_blk_write(fs, bitmap_blk, bitmap) != 0) {
        return -1;
      }
      ext4_csum_bitmap_store(fs, flex, 1, bitmap);
      {
        UINT32 idx = i % fs->inodes_per_group;
        UINT32 unused = fs->inodes_per_group - 1u - idx;

        if (fs->groups[owner].itable_unused > unused) {
          fs->groups[owner].itable_unused = unused;
        }
      }
      fs->groups[owner].free_inodes--;
      if (fs->free_inodes > 0u) {
        fs->free_inodes--;
      }
      (void)ext4_group_update(fs, owner);
      if (flex != owner) {
        (void)ext4_group_update(fs, flex);
      }
      (void)ext4_sb_store(fs);
      *out = ino;
      return 0;
    }
  }
  return -1;
}

int ext4_free_inode(ext4_fs_t *fs, UINT32 ino) {
  UINT8 *bitmap = ext4_bitmap_buffer();
  UINT32 g;
  UINT32 flex;
  UINT64 first_ino;
  UINT32 i;

  if (ino == 0u) {
    return -1;
  }
  if (fs == NULL) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  g = (ino - 1u) / fs->inodes_per_group;
  if (g >= fs->group_count) {
    return -1;
  }
  flex = flex_first_group(fs, g);
  first_ino = (UINT64)flex * fs->inodes_per_group + 1u;
  if (ino < first_ino) {
    return -1;
  }
  i = ino - (UINT32)first_ino;
  if (i >= fs->block_size * 8u) {
    return -1;
  }
  if (ext4_blk_read(fs, fs->groups[flex].inode_bitmap, bitmap) != 0) {
    return -1;
  }
  /* Same rule as ext4_free_block(): an inode bit that is already clear is not
   * released a second time, or one inode number ends up owned by two names. */
  if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) == 0u) {
    return -1;
  }
  bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
  if (ext4_blk_write(fs, fs->groups[flex].inode_bitmap, bitmap) != 0) {
    return -1;
  }
  ext4_csum_bitmap_store(fs, flex, 1, bitmap);
  fs->groups[g].free_inodes++;
  fs->free_inodes++;
  (void)ext4_group_update(fs, g);
  if (flex != g) {
    (void)ext4_group_update(fs, flex);
  }
  (void)ext4_sb_store(fs);
  return 0;
}
