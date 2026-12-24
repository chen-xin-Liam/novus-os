/**
 * Novus OS - ext4 metadata checksums (crc32c).
 *
 * mkfs.ext4 has enabled the metadata_csum feature by default since 2012, so
 * nearly every ext4 volume made by a current Linux carries a crc32c over the
 * superblock, each group descriptor, each block/inode bitmap and each inode.
 * The driver used to mount such a volume read-only because it could not keep
 * those checksums in step with the metadata it changed. This file is the
 * crc32c and the four checksum layouts, so writing to a default-formatted
 * volume leaves it consistent instead of "needs fsck".
 *
 * The seeds and covered ranges are the ones e2fsprogs and the Linux kernel
 * use (verified against a freshly made image with e2fsck):
 *
 *   csum_seed        crc32c(~0, s_uuid[16])       (or s_checksum_seed)
 *   superblock       crc32c(~0, sb, 0x3FC)
 *   group descriptor crc32c(seed, le32(group), desc[0..desc_size)) with
 *                    bg_checksum itself zeroed
 *   block bitmap     crc32c(seed, bitmap, blocks_per_group / 8)
 *   inode bitmap     crc32c(seed, bitmap, inodes_per_group / 8)
 *   inode            crc32c(seed, le32(ino), le32(i_generation),
 *                    raw_inode[0..inode_size)) with i_checksum zeroed
 */

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

#define EXT4_CRC32C_POLY 0x82F63B78u

static UINT32 g_crc_tab[256];
static UINT8  g_crc_ready;

static void crc32c_init(void) {
  UINT32 i;
  UINT32 c;

  for (i = 0u; i < 256u; i++) {
    UINT32 k;
    c = i;
    for (k = 0u; k < 8u; k++) {
      c = (c & 1u) != 0u ? (c >> 1) ^ EXT4_CRC32C_POLY : (c >> 1);
    }
    g_crc_tab[i] = c;
  }
  g_crc_ready = 1u;
}

UINT32 ext4_crc32c(UINT32 crc, const void *buf, UINT32 len) {
  const UINT8 *p = (const UINT8 *)buf;
  UINT32       i;

  if (!g_crc_ready) {
    crc32c_init();
  }
  for (i = 0u; i < len; i++) {
    crc = g_crc_tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
  }
  return crc;
}

void ext4_csum_seed_init(ext4_fs_t *fs) {
  if (fs == NULL) {
    return;
  }
  /* s_checksum_seed is only authoritative when the incompat bit says so;
   * otherwise the seed is derived from the uuid. */
  if ((fs->feature_incompat & EXT4_INCOMPAT_CSUM_SEED) == 0u) {
    fs->csum_seed = ext4_crc32c(0xFFFFFFFFu, fs->uuid, 16u);
  }
}

void ext4_csum_super(ext4_fs_t *fs, UINT8 *sb) {
  if (fs == NULL || sb == NULL || fs->metadata_csum == 0u) {
    return;
  }
  ext4_wr32(sb + 0x3FC, ext4_crc32c(0xFFFFFFFFu, sb, 0x3FCu));
}

/**
 * Check the superblock checksum a metadata_csum volume carries at 0x3FC.
 *
 * The superblock is 1024 bytes at offset 1024, so it is two sectors: a write
 * that is cut between them, or a sector that comes back stale after a power
 * loss, leaves a mixture of two superblocks in the same buffer. The mixture
 * is not obviously wrong - the magic still reads 0xEF53, the block size is
 * still a power of two - and s_first_data_block / s_log_block_size /
 * s_desc_size are all read out of it to decide where the group descriptors
 * are and how wide they are. Getting those wrong turns the next allocation
 * into a write into a random block.
 *
 * Returns 1 when the checksum matches, 0 when it does not. A volume without
 * the feature has no checksum to check and answers 1: this is a verification
 * of a claim the volume made, not a new requirement.
 */
int ext4_csum_super_ok(const ext4_fs_t *fs, const UINT8 *sb) {
  if (fs == NULL || sb == NULL || fs->metadata_csum == 0u) {
    return 1;
  }
  return (ext4_rd32(sb + 0x3FC) == ext4_crc32c(0xFFFFFFFFu, sb, 0x3FCu)) ? 1 : 0;
}

void ext4_csum_group_desc(ext4_fs_t *fs, UINT32 g, UINT8 *desc) {
  UINT32 c;
  UINT8  grp[4];

  if (fs == NULL || desc == NULL || fs->metadata_csum == 0u) {
    return;
  }
  /* The checksum field is part of what is hashed, so it must read as zero
   * while the hash is taken. */
  desc[0x1EU] = 0u;
  desc[0x1FU] = 0u;
  ext4_wr32(grp, g);
  c = ext4_crc32c(fs->csum_seed, grp, 4u);
  c = ext4_crc32c(c, desc, fs->desc_size);
  ext4_wr16(desc + 0x1EU, (UINT16)(c & 0xFFFFu));
}

/**
 * Check one group descriptor's checksum: crc32c(csum_seed, le32(group),
 * desc[0..desc_size)) with bg_checksum itself reading zero, which is exactly
 * what ext4_csum_group_desc() stamps.
 *
 * A descriptor is where the driver learns which block holds the block
 * bitmap, which holds the inode bitmap and where the inode table starts. All
 * three are 64-bit fields spanning a descriptor that a torn write can cut in
 * half, and a descriptor half old and half new still parses: the reader gets
 * one field from each version. Allocating through such a descriptor marks
 * bits in a bitmap that belongs to a different group, and the blocks that
 * bitmap already described get handed out a second time. The checksum makes
 * that state visible instead of plausible.
 *
 * Returns 1 when the checksum matches, 0 when it does not. Volumes without
 * the feature answer 1 (no checksum was ever written).
 */
int ext4_csum_group_desc_ok(const ext4_fs_t *fs, UINT32 g, const UINT8 *desc) {
  UINT8  tmp[64];
  UINT32 c;
  UINT8  grp[4];
  UINT32 dsz;

  if (fs == NULL || desc == NULL || fs->metadata_csum == 0u) {
    return 1;
  }
  dsz = fs->desc_size;
  if (dsz == 0u || dsz > (UINT32)sizeof(tmp)) {
    return 0;
  }
  memcpy(tmp, desc, dsz);
  /* The field is part of what is hashed, so it has to read as zero while the
   * hash is taken - the same rule the writer follows. */
  tmp[0x1EU] = 0u;
  tmp[0x1FU] = 0u;
  ext4_wr32(grp, g);
  c = ext4_crc32c(fs->csum_seed, grp, 4u);
  c = ext4_crc32c(c, tmp, dsz);
  return (ext4_rd16(desc + 0x1EU) == (UINT16)(c & 0xFFFFu)) ? 1 : 0;
}

void ext4_csum_inode(ext4_fs_t *fs, UINT32 ino, UINT8 *inode) {
  UINT32 c;
  UINT8  io[4];

  if (fs == NULL || inode == NULL || fs->metadata_csum == 0u) {
    return;
  }
  /* i_checksum_hi only exists when i_extra_isize reaches it. A 256-byte
   * inode whose i_extra_isize is 0 has just the 16-bit checksum, and the
   * bytes at 0x82 are then ordinary data that the hash has to cover as they
   * are - zeroing them (as if there were a high half) makes e2fsck disagree
   * with the checksum. */
  {
    UINT16 extra = (fs->inode_size > 0x80u) ? ext4_rd16(inode + 0x80) : 0u;
    int    has_hi = (fs->inode_size > 0x82u) && (extra >= 4u);

    ext4_wr16(inode + 0x7Cu, 0);
    if (has_hi) {
      ext4_wr16(inode + 0x82u, 0);
    }
    ext4_wr32(io, ino);
    /* i_generation sits at 0x64 and this driver never changes it, so it can
     * be read straight out of the inode being written. */
    c = ext4_crc32c(fs->csum_seed, io, 4u);
    c = ext4_crc32c(c, inode + 0x64, 4u);
    c = ext4_crc32c(c, inode, fs->inode_size);
    ext4_wr16(inode + 0x7Cu, (UINT16)(c & 0xFFFFu));
    if (has_hi) {
      ext4_wr16(inode + 0x82u, (UINT16)(c >> 16));
    }
  }
}

void ext4_csum_extent_block(ext4_fs_t *fs, UINT32 ino, UINT32 gen,
                            UINT8 *blk) {
  UINT32 max;
  UINT32 tail;
  UINT32 c;
  UINT8  io[4];
  UINT8  g[4];

  if (fs == NULL || blk == NULL || fs->metadata_csum == 0u) {
    return;
  }
  /* The tail sits right after the node's declared capacity, not at a fixed
   * offset: 12 + eh_max * 12. With the capacity ext4 uses it lands on the
   * last four bytes of the block. */
  max = ext4_rd16(blk + 4u);
  tail = 12u + max * 12u;
  if (tail + 4u > fs->block_size) {
    return;
  }
  ext4_wr32(blk + tail, 0);
  ext4_wr32(io, ino);
  ext4_wr32(g, gen);
  c = ext4_crc32c(fs->csum_seed, io, 4u);
  c = ext4_crc32c(c, g, 4u);
  c = ext4_crc32c(c, blk, tail);
  ext4_wr32(blk + tail, c);
}

/**
 * Check an inode against the checksum ext4_csum_inode() stamped at 0x7C (low
 * half) and 0x82 (high half, only when i_extra_isize reaches it).
 *
 * The inode is 256 bytes inside a table block that is written whole, so a
 * torn write can leave one half of the record from the old version and the
 * other from the new: i_size from before the write, i_block from after it.
 * The mixture parses - every number is a plausible one - and the reader then
 * maps blocks the file no longer owns, or reports a size the blocks do not
 * cover. The checksum is what makes the two-version record visible.
 *
 * A slot whose checksum field is zero has never been stamped, so there is no
 * claim to check: mkfs leaves free inodes in a lazily initialised table with
 * the field at zero, and so does this driver for the inodes it created before
 * a volume was switched to metadata_csum. Those slots are accepted, the same
 * rule a directory block with a zero tail follows.
 *
 * Returns 1 when the inode matches, 0 when it does not. Volumes without the
 * feature answer 1.
 */
int ext4_csum_inode_ok(const ext4_fs_t *fs, UINT32 ino, const UINT8 *inode) {
  UINT32 c;
  UINT32 pos;
  UINT8  io[4];
  UINT8  zero[2];
  UINT16 low;
  UINT16 hi;
  UINT16 extra;
  int    has_hi;

  if (fs == NULL || inode == NULL || fs->metadata_csum == 0u) {
    return 1;
  }
  if (fs->inode_size < 0x80u) {
    return 0;
  }
  extra = (fs->inode_size > 0x80u) ? ext4_rd16(inode + 0x80) : 0u;
  has_hi = (fs->inode_size > 0x82u) && (extra >= 4u);
  low = ext4_rd16(inode + 0x7Cu);
  hi = (has_hi != 0) ? ext4_rd16(inode + 0x82u) : 0u;
  if (low == 0u && hi == 0u) {
    return 1; /* never stamped: nothing to compare against */
  }

  zero[0] = 0u;
  zero[1] = 0u;
  ext4_wr32(io, ino);
  /* Same three-part hash the writer takes: inode number, generation, then the
   * record with both checksum halves reading as zero. */
  c = ext4_crc32c(fs->csum_seed, io, 4u);
  c = ext4_crc32c(c, inode + 0x64, 4u);
  c = ext4_crc32c(c, inode, 0x7Cu);
  c = ext4_crc32c(c, zero, 2u);
  pos = 0x7Eu;
  if (pos < fs->inode_size) {
    UINT32 end = (fs->inode_size < 0x82u) ? fs->inode_size : 0x82u;

    if (pos < end) {
      c = ext4_crc32c(c, inode + pos, end - pos);
    }
  }
  if (has_hi != 0) {
    c = ext4_crc32c(c, zero, 2u);
    pos = 0x84u;
  } else {
    pos = 0x82u;
  }
  if (pos < fs->inode_size) {
    c = ext4_crc32c(c, inode + pos, fs->inode_size - pos);
  }
  if (low != (UINT16)(c & 0xFFFFu)) {
    return 0;
  }
  if (has_hi != 0 && hi != (UINT16)((c >> 16) & 0xFFFFu)) {
    return 0;
  }
  return 1;
}

/**
 * Check one extent tree node against the crc32c ext4_csum_extent_block()
 * stamped four bytes past its declared capacity (12 + eh_max * 12).
 *
 * A leaf block holds several extents and a split rewrites it in place, so a
 * write cut in half leaves some runs from the old leaf and some from the new
 * one, with eh_entries counting a mixture. Reading that maps logical blocks to
 * physical blocks the file never owned; the reader has no other way to tell,
 * because every run looks well formed. The tail the writer stamps is the only
 * witness that the node is one version and not two.
 *
 * A node whose tail is zero was never stamped (no checksum was ever written
 * there) and is accepted, mirroring the writer's no-op.
 *
 * Returns 1 when the node matches, 0 when it does not. Volumes without the
 * feature answer 1.
 */
int ext4_csum_extent_block_ok(const ext4_fs_t *fs, UINT32 ino, UINT32 gen,
                              const UINT8 *blk) {
  UINT32 max;
  UINT32 tail;
  UINT32 c;
  UINT8  io[4];
  UINT8  g[4];

  if (fs == NULL || blk == NULL || fs->metadata_csum == 0u) {
    return 1;
  }
  max = ext4_rd16(blk + 4u);
  tail = 12u + max * 12u;
  if (tail + 4u > fs->block_size) {
    /* A capacity that points outside the block is not something a stamped
     * node can say: there is no tail to compare against. */
    return 0;
  }
  if (ext4_rd32(blk + tail) == 0u) {
    return 1;
  }
  ext4_wr32(io, ino);
  ext4_wr32(g, gen);
  c = ext4_crc32c(fs->csum_seed, io, 4u);
  c = ext4_crc32c(c, g, 4u);
  c = ext4_crc32c(c, blk, tail);
  return (ext4_rd32(blk + tail) == c) ? 1 : 0;
}

void ext4_csum_bitmap_store(ext4_fs_t *fs, UINT32 leader, int inode_bitmap,
                            const UINT8 *bitmap) {
  UINT32 c;
  UINT32 len;

  if (fs == NULL || bitmap == NULL || fs->metadata_csum == 0u) {
    return;
  }
  if (leader >= fs->group_count) {
    return;
  }
  len = (inode_bitmap != 0) ? (fs->inodes_per_group / 8u)
                            : (fs->blocks_per_group / 8u);
  if (len > fs->block_size) {
    len = fs->block_size;
  }
  c = ext4_crc32c(fs->csum_seed, bitmap, len);
  if (inode_bitmap != 0) {
    fs->groups[leader].inode_bitmap_csum = c;
  } else {
    fs->groups[leader].block_bitmap_csum = c;
  }
}

/**
 * Check a block or inode bitmap against the crc32c its group descriptor
 * carries: bg_block_bitmap_csum_lo/hi at 0x18/0x38 and
 * bg_inode_bitmap_csum_lo/hi at 0x1A/0x3A. The covered range is the same one
 * ext4_csum_bitmap_store() hashes - blocks_per_group / 8 (or
 * inodes_per_group / 8) bytes from the start of the bitmap block.
 *
 * The bitmaps are the authority for what is free: the allocator hands out the
 * first clear bit it meets, and the free counters are just a cache of what
 * those bits say. A bitmap block is written whole, so a write cut in half
 * leaves some bytes from the old version beside some from the new, and the
 * mixture reads as a perfectly ordinary bitmap - every bit is 0 or 1. The
 * allocator then hands out a block the mixture says is free while the real
 * version had already given it to a file, and two owners write to one block.
 * The same mixture in the other direction makes the allocator skip blocks that
 * are free, or, worse, makes ext4_free_block() clear a bit that the newer
 * version had set for another file.
 *
 * The value lives in the descriptor, so this is also the check that ties a
 * descriptor's claim to the block it points at: a torn descriptor that
 * survives its own crc32c (it can: the same write that retargets the bitmap
 * block also restamps the descriptor) still cannot match a bitmap that was
 * never checksummed against it.
 *
 * A descriptor whose checksum field is zero has never been stamped - the
 * fixtures switch the feature on in place, and e2fsck-created volumes with
 * uninitialised bitmap blocks can carry one - so there is no claim to check
 * and the bitmap is accepted, the same rule the inode and extent readers
 * follow.
 *
 * Returns 1 when the bitmap matches, 0 when it does not. Volumes without the
 * feature answer 1.
 */
int ext4_csum_bitmap_ok(const ext4_fs_t *fs, UINT32 leader, int inode_bitmap,
                        const UINT8 *bitmap) {
  UINT32 c;
  UINT32 len;
  UINT32 stored;

  if (fs == NULL || bitmap == NULL || fs->metadata_csum == 0u) {
    return 1;
  }
  if (leader >= fs->group_count) {
    return 0;
  }
  /* Same length the writer hashed, including the bytes past the last block or
   * inode of a partial group. */
  len = (inode_bitmap != 0) ? (fs->inodes_per_group / 8u)
                            : (fs->blocks_per_group / 8u);
  if (len > fs->block_size) {
    len = fs->block_size;
  }
  stored = (inode_bitmap != 0) ? fs->groups[leader].inode_bitmap_csum
                               : fs->groups[leader].block_bitmap_csum;
  if (stored == 0u) {
    return 1; /* never stamped: nothing to compare against */
  }
  c = ext4_crc32c(fs->csum_seed, bitmap, len);
  /* A 32-byte descriptor has room for the low half only; the writer stored
   * exactly that, so a single group descriptor must not pretend to know the
   * high half either. */
  if (fs->desc_size != 64u) {
    return (((stored ^ c) & 0xFFFFu) == 0u) ? 1 : 0;
  }
  return (stored == c) ? 1 : 0;
}
