/**
 * Novus OS - ext4 formatting (M12).
 *
 * Creates a file system that Linux can mount and that e2fsck accepts as
 * clean: the classic layout of one superblock, one group descriptor table,
 * and per group a block bitmap, an inode bitmap and an inode table.
 *
 * The layout rules that matter, and that a read-mostly implementation gets
 * away with ignoring:
 *   - s_clusters_per_group has to equal s_blocks_per_group while BIGALLOC is
 *     off. libext2fs rejects the whole superblock when it does not, so the
 *     volume is not even mountable on Linux.
 *   - the last block group is usually short, so its bitmap padding beyond the
 *     group's last block (and the inode bitmap's beyond inodes_per_group)
 *     must be marked used, and its free counts must use the real group size,
 *     not blocks_per_group.
 *   - lost+found has to be linked from the root directory, or e2fsck reports
 *     it unconnected and "fixes" both link counts.
 *   - every group's inode table must be zeroed, because free inodes carry no
 *     checksum to tell a reader that their contents are garbage.
 */

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

UINT64 ext4_gd_table_block(const ext4_fs_t *fs);
UINT8 *ext4_bitmap_buffer(void);

/* One block of scratch space while formatting. */
static UINT8 g_fmt[EXT4_BLOCK_MAX];

/* How many blocks the group actually owns. The last group is short unless
 * the volume happens to be a whole multiple of blocks_per_group. */
static UINT32 group_blocks_of(const ext4_fs_t *fs, UINT32 g) {
  UINT64 base = (UINT64)g * fs->blocks_per_group;
  UINT64 left = fs->blocks_count - base;

  return (UINT32)(left < fs->blocks_per_group ? left : fs->blocks_per_group);
}

/* Sparse-super rule: group 0, group 1, and every power of 3, 5 and 7. */
static int group_has_super(UINT32 g) {
  UINT32 n;

  if (g == 0u || g == 1u) {
    return 1;
  }
  for (n = 3u; n < g; n *= 3u) {
    /* walk the powers up to g */
  }
  if (n == g) {
    return 1;
  }
  for (n = 5u; n < g; n *= 5u) {
  }
  if (n == g) {
    return 1;
  }
  for (n = 7u; n < g; n *= 7u) {
  }
  return n == g;
}

/* Mark every bit in [from, to) of a bitmap. */
static void set_bits(UINT8 *bitmap, UINT32 from, UINT32 to) {
  UINT32 i;

  for (i = from; i < to; i++) {
    bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
  }
}

/* Write one directory block: "." and "..", plus one optional child. */
static int write_dir_block(ext4_fs_t *fs, UINT64 blk, UINT32 self,
                           UINT32 parent, UINT32 child_ino,
                           const char *child_name) {
  UINT8 *p = g_fmt;
  UINT32 name_len = 0;
  UINT32 used = 24u;

  if (child_name != NULL) {
    while (child_name[name_len] != '\0') {
      name_len++;
    }
    if (32u + name_len > fs->block_size) {
      return -1;
    }
  }

  memset(p, 0, fs->block_size);
  ext4_wr32(p + 0, self);
  ext4_wr16(p + 4, 12);
  p[6] = 1;
  p[7] = EXT4_FT_DIR;
  p[8] = '.';
  ext4_wr32(p + 12, parent);
  ext4_wr16(p + 16, (UINT16)(fs->block_size - 12u));
  p[18] = 2;
  p[19] = EXT4_FT_DIR;
  p[20] = '.';
  p[21] = '.';

  if (child_name != NULL) {
    UINT32 i;

    ext4_wr16(p + 16, 12); /* ".." hands its tail to the child entry */
    ext4_wr32(p + 24, child_ino);
    ext4_wr16(p + 28, (UINT16)(fs->block_size - 24u));
    p[30] = (UINT8)name_len;
    p[31] = EXT4_FT_DIR;
    for (i = 0; i < name_len; i++) {
      p[32 + i] = (UINT8)child_name[i];
    }
    used = 32u + name_len;
  }
  if (used > fs->block_size) {
    return -1;
  }
  return ext4_blk_write(fs, blk, p);
}

/* Build one inode image. */
static void build_inode(UINT8 *out, UINT16 mode, UINT32 links, UINT64 size,
                        UINT32 blocks, UINT64 first_block, UINT32 extent_len) {
  UINT8 *eb;

  memset(out, 0, EXT4_INODE_SIZE);
  ext4_wr16(out + 0x00, mode);
  ext4_wr16(out + 0x02, 0);  /* uid */
  ext4_wr32(out + 0x04, (UINT32)(size & 0xFFFFFFFFu));
  ext4_wr16(out + 0x18, 0);  /* gid */
  ext4_wr16(out + 0x1A, (UINT16)links);
  ext4_wr32(out + 0x1C, blocks);
  ext4_wr32(out + 0x20, EXT4_INODE_FLAG_EXTENTS);
  eb = out + 0x28;
  ext4_wr16(eb + 0, EXT4_EXTENT_MAGIC);
  ext4_wr16(eb + 2, 1);          /* one extent */
  ext4_wr16(eb + 4, 4);          /* room for four */
  ext4_wr16(eb + 6, 0);          /* depth: a leaf */
  ext4_wr32(eb + 8, 0);          /* generation */
  ext4_wr32(eb + 12, 0);         /* the first logical block */
  ext4_wr16(eb + 16, (UINT16)extent_len);
  ext4_wr16(eb + 18, 0);
  ext4_wr32(eb + 20, (UINT32)first_block);
  ext4_wr16(out + 0x80, 32);     /* i_extra_isize */
  ext4_wr32(out + 0x6C, (UINT32)(size >> 32));
}

/* Put one inode into the inode table. */
static int write_inode(ext4_fs_t *fs, UINT32 ino, const UINT8 *image) {
  UINT32 index = (ino - 1u) % fs->inodes_per_group;
  UINT64 off = (UINT64)index * fs->inode_size;
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT32 within = (UINT32)(off % fs->block_size);

  if (ext4_blk_read(fs, blk, g_fmt) != 0) {
    return -1;
  }
  memcpy(g_fmt + within, image, fs->inode_size);
  return ext4_blk_write(fs, blk, g_fmt);
}

int ext4_format(ext4_fs_t *fs, blkdev_t *dev, UINT64 bytes) {
  UINT8 sb[EXT4_SUPER_SIZE];
  UINT8 inode[EXT4_INODE_SIZE];
  UINT8 *bitmap;
  UINT64 blocks;
  UINT32 groups;
  UINT32 g;
  UINT32 b;
  UINT32 itb;
  UINT32 per_gd;
  UINT32 gd_blocks;
  UINT64 root_block = 0;
  UINT64 lost_block = 0;
  UINT32 free_blocks = 0;
  UINT32 free_inodes = 0;

  if (fs == NULL || dev == NULL) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->block_size = EXT4_BLOCK_MAX;
  fs->block_shift = 2; /* 1024 << 2 = 4096 bytes */
  blocks = bytes / fs->block_size;
  if (blocks < 64u) {
    kputs("[EXT4] volume too small\n");
    return -1;
  }
  fs->blocks_count = blocks;
  fs->blocks_per_group = 32768u;
  fs->inodes_per_group = 1024u;
  groups = (UINT32)((blocks + fs->blocks_per_group - 1u) /
                    fs->blocks_per_group);
  if (groups == 0u || groups > EXT4_MAX_GROUPS) {
    /* Capping the group count while keeping s_blocks_count would describe a
     * volume whose tail no bitmap covers - e2fsck calls that corruption. */
    kputs("[EXT4] volume too large for the group table\n");
    return -1;
  }
  fs->group_count = groups;
  fs->inodes_count = groups * fs->inodes_per_group;
  fs->first_data_block = 0;
  fs->inode_size = EXT4_INODE_SIZE;
  fs->desc_size = 64u; /* the 64-bit feature uses the wide descriptor */
  fs->feature_compat = 0;
  fs->feature_incompat = EXT4_INCOMPAT_FILETYPE | EXT4_INCOMPAT_EXTENTS |
                         EXT4_INCOMPAT_64BIT;
  fs->feature_ro_compat = EXT4_RO_COMPAT_SPARSE_SUPER |
                          EXT4_RO_COMPAT_LARGE_FILE |
                          EXT4_RO_COMPAT_HUGE_FILE |
                          EXT4_RO_COMPAT_DIR_NLINK |
                          EXT4_RO_COMPAT_EXTRA_ISIZE;
  fs->root_ino = EXT4_ROOT_INO;
  fs->lost_found_ino = EXT4_LOST_FOUND_INO;
  itb = (fs->inodes_per_group * fs->inode_size + fs->block_size - 1u) /
        fs->block_size;

  /* Block 0 carries the boot block and the superblock, block 1 the group
   * descriptor table. The first group's own metadata starts right after it,
   * so no block is left reserved but unreferenced (e2fsck counts that as a
   * bitmap difference). */
  for (g = 0; g < groups; g++) {
    UINT64 base = (UINT64)g * fs->blocks_per_group;
    UINT32 gb = group_blocks_of(fs, g);
    UINT32 head = group_has_super(g) ? 2u : 0u; /* backup sb + gdt */
    UINT32 meta = head + 2u + itb;

    if (gb < meta + ((g == 0u) ? 2u : 0u)) {
      kputs("[EXT4] group too small for its metadata\n");
      return -1;
    }
    /* The root and lost+found data blocks sit right behind the inode table
     * of the first group and are just as used as the metadata. */
    if (g == 0u) {
      meta += 2u;
    }
    fs->groups[g].block_bitmap = base + head;
    fs->groups[g].inode_bitmap = base + head + 1u;
    fs->groups[g].inode_table = base + head + 2u;
    if (g == 0u) {
      root_block = fs->groups[g].inode_table + itb;
      lost_block = root_block + 1u;
    }
    free_blocks += gb - meta;
    free_inodes += (g == 0u) ? (fs->inodes_per_group - EXT4_FIRST_INO)
                             : fs->inodes_per_group;
  }
  fs->free_blocks = free_blocks;
  fs->free_inodes = free_inodes;

  memset(sb, 0, sizeof(sb));
  ext4_wr32(sb + 0x00, fs->inodes_count);
  ext4_wr32(sb + 0x04, (UINT32)(fs->blocks_count & 0xFFFFFFFFu));
  ext4_wr32(sb + 0x08, 0); /* reserved blocks: none */
  ext4_wr32(sb + 0x0C, fs->free_blocks);
  ext4_wr32(sb + 0x10, fs->free_inodes);
  ext4_wr32(sb + 0x14, fs->first_data_block);
  ext4_wr32(sb + 0x18, fs->block_shift);
  ext4_wr32(sb + 0x1C, fs->block_shift); /* log_cluster_size tracks blocks */
  ext4_wr32(sb + 0x20, fs->blocks_per_group);
  /* libext2fs rejects the superblock when clusters_per_group differs from
   * blocks_per_group and BIGALLOC is off: the volume would not open. */
  ext4_wr32(sb + 0x24, fs->blocks_per_group);
  ext4_wr32(sb + 0x28, fs->inodes_per_group);
  ext4_wr16(sb + 0x36, 0xFFFFu); /* no periodic mount check */
  ext4_wr16(sb + 0x38, EXT4_SUPER_MAGIC);
  ext4_wr16(sb + 0x3A, 1); /* clean */
  ext4_wr16(sb + 0x3C, 1); /* errors: continue */
  ext4_wr32(sb + 0x4C, 1); /* revision 1 */
  ext4_wr32(sb + 0x54, EXT4_FIRST_INO);
  ext4_wr16(sb + 0x58, (UINT16)fs->inode_size);
  ext4_wr32(sb + 0x5C, fs->feature_compat);
  ext4_wr32(sb + 0x60, fs->feature_incompat);
  ext4_wr32(sb + 0x64, fs->feature_ro_compat);
  memcpy(sb + 0x68, "novus-ext4-0001", 16);
  /* s_volume_name[16]: only the five letters are ours; the rest of the
   * field is the zero padding the memset above left (copying 16 bytes out
   * of the 6-byte literal read ten bytes past it). */
  memcpy(sb + 0x78, "novus", 5);
  ext4_wr32(sb + 0x164, (UINT32)(fs->blocks_count >> 32));
  ext4_wr32(sb + 0x168, (UINT32)(fs->blocks_count >> 32));
  ext4_wr16(sb + 0x170, 32); /* s_min_extra_isize */
  ext4_wr16(sb + 0x172, 32); /* s_want_extra_isize */
  ext4_wr16(sb + 0xFE, (UINT16)fs->desc_size);
  if (blkdev_write(dev, EXT4_SUPER_OFFSET / BLKDEV_SECTOR_SIZE,
                   EXT4_SUPER_SIZE / BLKDEV_SECTOR_SIZE, sb) != 0) {
    return -1;
  }

  /* The group descriptors, spread over as many blocks as they need. */
  per_gd = fs->block_size / fs->desc_size;
  gd_blocks = (groups + per_gd - 1u) / per_gd;
  for (b = 0; b < gd_blocks; b++) {
    memset(g_fmt, 0, fs->block_size);
    for (g = b * per_gd; g < groups && g < (b + 1u) * per_gd; g++) {
      UINT8 *p = g_fmt + (g % per_gd) * fs->desc_size;

      ext4_wr32(p + 0x00, (UINT32)(fs->groups[g].block_bitmap & 0xFFFFFFFFu));
      ext4_wr32(p + 0x04, (UINT32)(fs->groups[g].inode_bitmap & 0xFFFFFFFFu));
      ext4_wr32(p + 0x08, (UINT32)(fs->groups[g].inode_table & 0xFFFFFFFFu));
      if (fs->desc_size == 64u) {
        ext4_wr32(p + 0x20, (UINT32)(fs->groups[g].block_bitmap >> 32));
        ext4_wr32(p + 0x24, (UINT32)(fs->groups[g].inode_bitmap >> 32));
        ext4_wr32(p + 0x28, (UINT32)(fs->groups[g].inode_table >> 32));
      }
    }
    if (ext4_blk_write(fs, ext4_gd_table_block(fs) + b, g_fmt) != 0) {
      return -1;
    }
  }

  /* The bitmaps: metadata and reserved inodes are marked used, and the
   * padding past the end of a short group is marked used too. */
  bitmap = ext4_bitmap_buffer();
  memset(g_fmt, 0, fs->block_size); /* the zero block the inode tables want */
  for (g = 0; g < groups; g++) {
    UINT32 gb = group_blocks_of(fs, g);
    UINT32 meta = (group_has_super(g) ? 2u : 0u) + 2u + itb +
                  ((g == 0u) ? 2u : 0u); /* inode table + root/lost data */
    UINT32 bits = fs->block_size * 8u;
    UINT32 i;

    memset(bitmap, 0, fs->block_size);
    set_bits(bitmap, 0, meta);
    if (gb < bits) {
      set_bits(bitmap, gb, bits);
    }
    if (ext4_blk_write(fs, fs->groups[g].block_bitmap, bitmap) != 0) {
      return -1;
    }
    memset(bitmap, 0, fs->block_size);
    if (g == 0u) {
      set_bits(bitmap, 0, EXT4_FIRST_INO);
    }
    if (fs->inodes_per_group < fs->block_size * 8u) {
      set_bits(bitmap, fs->inodes_per_group, fs->block_size * 8u);
    }
    if (ext4_blk_write(fs, fs->groups[g].inode_bitmap, bitmap) != 0) {
      return -1;
    }
    fs->groups[g].free_blocks = gb - meta;
    fs->groups[g].free_inodes =
        (g == 0u) ? (fs->inodes_per_group - EXT4_FIRST_INO)
                  : fs->inodes_per_group;
    fs->groups[g].used_dirs = (g == 0u) ? 2u : 0u;
    fs->groups[g].itable_unused = 0u;
    /* Free inodes carry no checksum: a stale table would hand out garbage. */
    for (i = 0; i < itb; i++) {
      if (ext4_blk_write(fs, fs->groups[g].inode_table + i, g_fmt) != 0) {
        return -1;
      }
    }
  }

  build_inode(inode, 0, 0, 0, 0, 0, 0);
  if (write_inode(fs, EXT4_BAD_BLOCKS_INO, inode) != 0) {
    return -1;
  }
  /* The root counts its own ".", lost+found's "..", and the entry the parent
   * would carry - for the root that is itself. */
  build_inode(inode, 0x41EDu, 3, fs->block_size, fs->block_size / 512u,
              root_block, 1);
  if (write_inode(fs, EXT4_ROOT_INO, inode) != 0) {
    return -1;
  }
  build_inode(inode, 0x41EDu, 2, fs->block_size, fs->block_size / 512u,
              lost_block, 1);
  if (write_inode(fs, EXT4_LOST_FOUND_INO, inode) != 0) {
    return -1;
  }
  if (write_dir_block(fs, root_block, EXT4_ROOT_INO, EXT4_ROOT_INO,
                      EXT4_LOST_FOUND_INO, "lost+found") != 0) {
    return -1;
  }
  if (write_dir_block(fs, lost_block, EXT4_LOST_FOUND_INO, EXT4_ROOT_INO,
                      0, NULL) != 0) {
    return -1;
  }

  /* The counters in the descriptors and the superblock. */
  for (g = 0; g < groups; g++) {
    if (ext4_group_update(fs, g) != 0) {
      return -1;
    }
  }
  /* Backup superblocks and descriptor tables for the sparse groups. The
   * copy sits at the first block of its group (block-aligned), unlike the
   * primary, which lives 1024 bytes into block 0. */
  for (g = 1u; g < groups; g++) {
    UINT8 backup[EXT4_SUPER_SIZE];

    if (!group_has_super(g)) {
      continue;
    }
    memcpy(backup, sb, sizeof(backup));
    ext4_wr16(backup + 0x5A, (UINT16)g); /* s_block_group_nr */
    if (blkdev_write(dev,
                     ((UINT64)g * fs->blocks_per_group * fs->block_size) /
                         BLKDEV_SECTOR_SIZE,
                     EXT4_SUPER_SIZE / BLKDEV_SECTOR_SIZE, backup) != 0) {
      return -1;
    }
    for (b = 0; b < gd_blocks; b++) {
      UINT8 gd[EXT4_BLOCK_MAX];

      if (ext4_blk_read(fs, ext4_gd_table_block(fs) + b, gd) != 0 ||
          ext4_blk_write(fs, (UINT64)g * fs->blocks_per_group + 1u + b,
                         gd) != 0) {
        return -1;
      }
    }
  }

  fs->mounted = 1;
  kputs("[EXT4] formatted: ");
  kputs_hex(fs->blocks_count);
  kputs(" blocks, ");
  kputs_hex(fs->inodes_count);
  kputs(" inodes, ");
  kputs_hex(fs->group_count);
  kputs(" groups\n");
  return 0;
}
