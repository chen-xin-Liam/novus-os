/**
 * Novus OS - ext4 allocation (M12).
 *
 * The free space of a block group is described by two bitmaps: one bit
 * per block and one bit per inode. The driver keeps the free counters in
 * the group descriptors and the superblock in step with them.
 */

#include "kernel.h"
#include "novus/block.h"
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

/* One line naming the bitmap the caller refused, so a serial log says which
 * half of which group disagreed with its descriptor. */
static void bitmap_refused(UINT32 leader, int inode_bitmap, const char *verb) {
  kputs("[EXT4] ");
  kputs((inode_bitmap != 0) ? "inode" : "block");
  kputs(" bitmap checksum mismatch in group ");
  kputs_dec(leader);
  kputs("; ");
  kputs(verb);
  kputs("\n");
}

/* Blocks a group keeps for its own metadata are never a caller's to allocate
 * or release.
 *
 * Every group lays its metadata down contiguously from the group's first
 * block: the superblock copy and the descriptor table where the sparse-super
 * rule puts them, then (on real volumes) the resize inode's reserved GDT
 * blocks, then the two bitmaps, then the inode table. The formatter marks that
 * whole span used, so a correct bitmap already reads "in use" - but a corrupt
 * extent run, a stale directory entry or a bitmap that lost a bit names one of
 * these blocks like any other data block. The free side would clear the bit
 * and pay the free counters for metadata that no file owned, and the allocator
 * would then hand the inode table (or a bitmap, or the superblock itself) to
 * the next file that grows. Both sides check the span instead of trusting the
 * bit.
 *
 * The span ends at the end of the inode table, the last metadata a group owns;
 * the blocks the formatter hands out as file data all sit behind it. */
static int block_is_group_meta(const ext4_fs_t *fs, UINT64 blk) {
  UINT64 itb = ((UINT64)fs->inodes_per_group * fs->inode_size +
                fs->block_size - 1u) / fs->block_size;
  UINT32 g;

  if (fs->block_size == 0u) {
    return 0;
  }
  for (g = 0; g < fs->group_count; g++) {
    UINT64 base = (UINT64)g * fs->blocks_per_group + fs->first_data_block;
    UINT64 end = fs->groups[g].inode_table + itb;

    if (blk < base) {
      return 0; /* groups are ordered: no later group covers it either */
    }
    if (blk < end) {
      return 1;
    }
  }
  return 0;
}

/* Put a bitmap block back the way it was before an edit that failed.
 *
 * A device that reports a failed write has not necessarily kept nothing: the
 * request can fail after some of its sectors reached the medium. A bitmap
 * block written in two versions is not "a bitmap with one wrong bit" any more.
 * Its crc32c lives in the group descriptor, which the failed edit never
 * updated, so from then on every alloc and free in that group reads a block
 * whose checksum does not match and refuses it as torn (see bitmap_refused()).
 * Nothing ever rewrites that block - the next edit reads it, sees the mismatch
 * and gives up before writing - so the whole group is lost for good: on the
 * 8 MiB system volume there is one group, which means the volume can never
 * allocate a block or an inode again, even after a remount.
 *
 * The pre-edit image is in the caller's buffer already, so one more write of
 * the whole block puts back exactly what the medium held: the edit differed
 * from the old image in one bit, so "the prefix that landed, then the rest of
 * the old image" is the old block byte for byte. The descriptor still holds
 * the checksum of that image, so a successful retry leaves a block the group
 * accepts again.
 *
 * Returns 0 when the block is whole again, -1 when the retry failed too. The
 * caller reports the original failure either way; the second failure only
 * means this group needs repair the driver cannot do from here. */
static int bitmap_block_restore(ext4_fs_t *fs, UINT64 blk, const UINT8 *bitmap) {
  if (ext4_blk_write(fs, blk, bitmap) == 0) {
    return 0;
  }
  kputs("[EXT4] bitmap block left torn; group needs repair\n");
  return -1;
}

/* Undo a bitmap edit whose descriptor or superblock write failed.
 *
 * The bitmap block is written first so the bit exists before the descriptor
 * names it, and the descriptor follows carrying the bitmap's new checksum and
 * the free count. A failure on that second write leaves the on-disk bitmap
 * carrying a bit its descriptor never checksummed: on a metadata_csum volume
 * every later alloc or free in the group refuses it as a torn bitmap, so one
 * lost descriptor write turned the whole group unusable. The old counters and
 * the old descriptor checksum only exist in memory, so put the bit back to
 * `old_bit`, restore the copied group descriptors and write the old version of
 * both back. If one of these writes fails too the medium is beyond saving, but
 * the first fault is answered with the state the volume had before it. */
static void undo_bitmap_edit(ext4_fs_t *fs, int inode, UINT32 owner,
                             UINT32 flex, const ext4_group_t *old_owner,
                             const ext4_group_t *old_flex, UINT32 old_free,
                             UINT64 bitmap_blk, UINT8 *bitmap, UINT32 i,
                             int old_bit) {
  if (old_bit != 0) {
    bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
  } else {
    bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
  }
  if (inode != 0) {
    fs->free_inodes = old_free;
  } else {
    fs->free_blocks = old_free;
  }
  fs->groups[owner] = *old_owner;
  if (flex != owner) {
    fs->groups[flex] = *old_flex;
  }
  (void)bitmap_block_restore(fs, bitmap_blk, bitmap);
  (void)ext4_group_update(fs, owner);
  if (flex != owner) {
    (void)ext4_group_update(fs, flex);
  }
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
    /* The bits are about to be trusted: a torn bitmap reads as an ordinary
     * one and the first clear bit it shows may already belong to a file. Skip
     * this flex group instead of refusing the volume - the next group's
     * bitmap is a different block with its own checksum. */
    if (ext4_csum_bitmap_ok(fs, flex, 0, bitmap) == 0) {
      bitmap_refused(flex, 0, "refusing to allocate");
      continue;
    }
    for (i = 0; i < bits; i++) {
      UINT64 blk;
      UINT32 owner;
      ext4_group_t old_owner;
      ext4_group_t old_flex;
      UINT32 old_free;

      if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) != 0u) {
        continue; /* already used */
      }
      blk = base + i;
      if (blk >= fs->blocks_count) {
        break;
      }
      /* A metadata bit that went missing does not make the block free: the
       * span is metadata whatever the bitmap says. */
      if (block_is_group_meta(fs, blk) != 0) {
        continue;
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
      old_owner = fs->groups[owner];
      old_flex = fs->groups[flex];
      old_free = fs->free_blocks;
      bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
      if (ext4_blk_write(fs, bitmap_blk, bitmap) != 0) {
        /* Put the bit back first, then the whole block: the failed write may
         * have left half of the new image on the medium, and a bitmap whose
         * halves come from two versions is refused by every later call. */
        bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
        (void)bitmap_block_restore(fs, bitmap_blk, bitmap);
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
      if (ext4_group_update(fs, owner) != 0 ||
          (flex != owner && ext4_group_update(fs, flex) != 0) ||
          ext4_sb_store(fs) != 0) {
        undo_bitmap_edit(fs, 0, owner, flex, &old_owner, &old_flex, old_free,
                         bitmap_blk, bitmap, i, 0);
        return -1;
      }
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
  /* A group bitmap describes block_size * 8 bits, which is more than the group
   * itself and, for the last group, more than the volume: the tail bits stand
   * for no block at all. Charging one of them to the free pool makes the volume
   * report more room than the medium has, and the superblock's free count no
   * longer agrees with the bits a recount would find. Refuse the number, the
   * same way ext4_alloc_block() refuses to hand one out. */
  if (blk >= fs->blocks_count) {
    return -1;
  }
  /* The superblock, the descriptor table, both bitmaps and the whole inode
   * table are metadata: their bits are set from the moment the volume is
   * formatted, so the "already free" guard below cannot stop a release, and
   * clearing one turns metadata into a block the allocator will hand to the
   * next file. Refuse the number before touching the bitmap. */
  if (block_is_group_meta(fs, blk) != 0) {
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
  /* Clearing a bit in a rectangle of two versions, and then stamping a
   * checksum over the result, makes the mixture permanent: the "freed" block
   * is still referenced by whatever held the newer version of that byte. */
  if (ext4_csum_bitmap_ok(fs, flex, 0, bitmap) == 0) {
    bitmap_refused(flex, 0, "freeing refused");
    return -1;
  }
  /* A block that is already free is not this caller's to release: paying the
   * free counters a second time lets the allocator hand the same block to two
   * owners, which is the cross-linked shape e2fsck reports as multiply-claimed
   * blocks. The bit is the authority, so refuse and leave the counters alone. */
  if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) == 0u) {
    return -1;
  }
  {
    ext4_group_t old_owner = fs->groups[g];
    ext4_group_t old_flex = fs->groups[flex];
    UINT32       old_free = fs->free_blocks;

    bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
    if (ext4_blk_write(fs, fs->groups[flex].block_bitmap, bitmap) != 0) {
      /* Same rule as ext4_alloc_block(): the bit goes back and so does the
       * whole block, or the group's bitmap keeps a checksum no caller accepts. */
      bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
      (void)bitmap_block_restore(fs, fs->groups[flex].block_bitmap, bitmap);
      return -1;
    }
    ext4_csum_bitmap_store(fs, flex, 0, bitmap);
    fs->groups[g].free_blocks++;
    fs->free_blocks++;
    if (ext4_group_update(fs, g) != 0 ||
        (flex != g && ext4_group_update(fs, flex) != 0) ||
        ext4_sb_store(fs) != 0) {
      undo_bitmap_edit(fs, 0, g, flex, &old_owner, &old_flex, old_free,
                       fs->groups[flex].block_bitmap, bitmap, i, 1);
      return -1;
    }
  }
  return 0;
}

/* Recount every group's free blocks from its bitmap, bounded by the volume's
 * own block count. ext4_mount() calls this when it had to shrink the volume to
 * the size of the medium: the counters in the superblock and group descriptors
 * were written for the volume the formatter saw, and every bit past the end of
 * the medium is a block that cannot exist. Leaving those counted means the
 * volume reports free space - and a group keeps accepting allocations - for
 * blocks the device does not have. The bitmaps are the authority for what is
 * free, so counting them again under the real end is exact, not a guess.
 * Returns -1 when a bitmap the recount needs cannot be read, leaving the
 * recorded counters alone. */
int ext4_recount_free(ext4_fs_t *fs) {
  UINT8 *bitmap = ext4_bitmap_buffer();
  UINT64 total = 0;
  UINT32 g;

  if (fs == NULL) {
    return -1;
  }
  for (g = 0; g < fs->group_count; g++) {
    UINT32 flex = flex_first_group(fs, g);
    UINT32 span;
    UINT32 bits;
    UINT64 base;
    UINT32 j;

    if (g != flex) {
      continue; /* the bitmap is shared inside a flex group */
    }
    bits = flex_block_bits(fs, flex, &span);
    base = flex_first_block(fs, flex);
    if (base >= fs->blocks_count) {
      /* The whole flex group is past the end of the medium: no block it could
       * describe exists any more. */
      for (j = 0; j < span; j++) {
        fs->groups[flex + j].free_blocks = 0;
      }
      continue;
    }
    if ((UINT64)bits > fs->blocks_count - base) {
      bits = (UINT32)(fs->blocks_count - base);
    }
    if (ext4_blk_read(fs, fs->groups[flex].block_bitmap, bitmap) != 0) {
      return -1;
    }
    /* The recount answers "how many blocks are free" out of these bits, and
     * the mount path uses the answer to decide how much room the volume has.
     * A torn bitmap would produce a count that is neither version's. */
    if (ext4_csum_bitmap_ok(fs, flex, 0, bitmap) == 0) {
      bitmap_refused(flex, 0, "recount refused");
      return -1;
    }
    for (j = 0; j < span; j++) {
      UINT32 owner = flex + j;
      UINT64 from = (UINT64)j * fs->blocks_per_group;
      UINT64 to = from + fs->blocks_per_group;
      UINT64 k;
      UINT32 free_here = 0;

      if (from >= (UINT64)bits) {
        /* This group starts past the end; the tail of the flex group that is
         * still inside is covered by the groups before it. */
        fs->groups[owner].free_blocks = 0;
        continue;
      }
      if (to > (UINT64)bits) {
        to = (UINT64)bits;
      }
      for (k = from; k < to; k++) {
        if ((bitmap[k / 8u] & (UINT8)(1u << (k % 8u))) == 0u) {
          free_here++;
        }
      }
      fs->groups[owner].free_blocks = free_here;
      total += free_here;
    }
  }
  /* s_free_blocks_count is a 32-bit field in the superblock; a recount that
   * does not fit is reported as "as many as the field can hold" rather than
   * truncated to a number no reader could make sense of. */
  if (total > 0xFFFFFFFFu) {
    total = 0xFFFFFFFFu;
  }
  fs->free_blocks = (UINT32)total;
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
    /* Same rule as the block bitmap: a mixture of two versions reads as an
     * ordinary bitmap and the first clear bit may name an inode that is in
     * use - handing it to a new file overwrites that file's record. */
    if (ext4_csum_bitmap_ok(fs, flex, 1, bitmap) == 0) {
      bitmap_refused(flex, 1, "refusing to allocate");
      continue;
    }
    for (i = 0; i < (UINT32)bits; i++) {
      UINT32 ino;
      UINT32 owner;
      ext4_group_t old_owner;
      ext4_group_t old_flex;
      UINT32 old_free;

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
      old_owner = fs->groups[owner];
      old_flex = fs->groups[flex];
      old_free = fs->free_inodes;
      bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
      if (ext4_blk_write(fs, bitmap_blk, bitmap) != 0) {
        /* Put the bit back first, then the whole block: the failed write may
         * have left half of the new image on the medium, and a bitmap whose
         * halves come from two versions is refused by every later call. */
        bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
        (void)bitmap_block_restore(fs, bitmap_blk, bitmap);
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
      if (ext4_group_update(fs, owner) != 0 ||
          (flex != owner && ext4_group_update(fs, flex) != 0) ||
          ext4_sb_store(fs) != 0) {
        undo_bitmap_edit(fs, 1, owner, flex, &old_owner, &old_flex, old_free,
                         bitmap_blk, bitmap, i, 0);
        return -1;
      }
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
  /* 1..10 are reserved: bad blocks, the root directory, the ACL index and ACL
   * data, the boot loader, the undelete directory, the resize inode, the
   * journal, the exclude inode and the replica inode. A dirent that names one
   * of them is corrupt, and honouring its release would clear the bit so the
   * allocator hands the number out: a new file would get inode 2 and its record
   * would replace the root directory (inode 8 the journal, and so on). The
   * double-release guard cannot catch this - the bit is set and has been since
   * the volume was made - so the reserved range is refused outright. */
  if (ino < EXT4_FIRST_INO) {
    return -1;
  }
  if (fs == NULL) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  /* Same rule as ext4_free_block(): the inode bitmap of the last group is
   * longer than the inode table, and an inode number past s_inodes_count is not
   * an inode this volume has. Freeing it would inflate the free inode counter
   * with numbers no file can ever own. */
  if (ino > fs->inodes_count) {
    return -1;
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
  if (ext4_csum_bitmap_ok(fs, flex, 1, bitmap) == 0) {
    bitmap_refused(flex, 1, "freeing refused");
    return -1;
  }
  /* Same rule as ext4_free_block(): an inode bit that is already clear is not
   * released a second time, or one inode number ends up owned by two names. */
  if ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) == 0u) {
    return -1;
  }
  {
    ext4_group_t old_owner = fs->groups[g];
    ext4_group_t old_flex = fs->groups[flex];
    UINT32       old_free = fs->free_inodes;

    bitmap[i / 8u] &= (UINT8)~(1u << (i % 8u));
    if (ext4_blk_write(fs, fs->groups[flex].inode_bitmap, bitmap) != 0) {
      /* Same rule as ext4_alloc_inode(): restore the bit and the whole block,
       * so a torn inode bitmap does not cost the group. */
      bitmap[i / 8u] |= (UINT8)(1u << (i % 8u));
      (void)bitmap_block_restore(fs, fs->groups[flex].inode_bitmap, bitmap);
      return -1;
    }
    ext4_csum_bitmap_store(fs, flex, 1, bitmap);
    fs->groups[g].free_inodes++;
    fs->free_inodes++;
    if (ext4_group_update(fs, g) != 0 ||
        (flex != g && ext4_group_update(fs, flex) != 0) ||
        ext4_sb_store(fs) != 0) {
      undo_bitmap_edit(fs, 1, g, flex, &old_owner, &old_flex, old_free,
                       fs->groups[flex].inode_bitmap, bitmap, i, 1);
      return -1;
    }
  }
  return 0;
}
