/**
 * Novus OS - ext4 internals shared by the driver files (M12).
 *
 * The ext4 driver is split by concern - volume, formatting, inodes,
 * directories - and these are the pieces they share. They are not part of
 * the public interface: only ext4.h is.
 */

#ifndef NOVUS_EXT4_INT_H
#define NOVUS_EXT4_INT_H

#include "ext4.h"
#include "ext4_le.h"

/* Read or write one block of the volume. */
int ext4_blk_read(ext4_fs_t *fs, UINT64 blk, void *buf);
int ext4_blk_write(ext4_fs_t *fs, UINT64 blk, const void *buf);

/* Allocation. The bitmaps are the authority; the group descriptors and
 * the superblock keep the free counters in step. */
int ext4_alloc_block(ext4_fs_t *fs, UINT64 *out);
int ext4_free_block(ext4_fs_t *fs, UINT64 blk);
int ext4_alloc_inode(ext4_fs_t *fs, UINT32 *out);
int ext4_free_inode(ext4_fs_t *fs, UINT32 ino);

/* Write the group descriptor of one group back to the volume. */
int ext4_group_update(ext4_fs_t *fs, UINT32 g);

/* i_crtime (the birth time) sits at 0x90 and belongs to the extra fields: it
 * exists only on an inode record that reaches past 0x93, and the record only
 * uses that area when i_extra_isize (0x80) covers it. 24 is the smallest
 * i_extra_isize that reaches the field (0x80 + 24 = 0x98), which is the same
 * rule e2fsprogs and Linux apply before touching i_crtime. */
#define EXT4_CRTIME_OFF       0x90u
#define EXT4_CRTIME_END       0x94u
#define EXT4_CRTIME_MIN_EXTRA 24u

/* The block that holds the inode table entry of `ino`. */
UINT64 ext4_inode_block(const ext4_fs_t *fs, UINT32 ino);

/* Inode timestamps. The driver used to leave i_atime/i_ctime/i_mtime/i_dtime
 * at zero, so every file it created read back as 1970-01-01 on any other OS
 * that mounted the volume, and a released inode could not be told from one
 * whose delete was half done. ext4_now() is the driver's one wall clock: the
 * kernel's rtc_unix() (0 before the clock is set means "do not stamp"), which
 * the host tests link their own version of, hence the weak reference.
 *
 * These live in the header because a test that links dir.c alone must not have
 * to pull inode.c in for two functions. */
extern UINT64 rtc_unix(void) __attribute__((weak));

static inline UINT32 ext4_now(void) {
  UINT64 (*clock_fn)(void) = rtc_unix;

  if (clock_fn == (UINT64 (*)(void))0) {
    return 0u;
  }
  return (UINT32)(clock_fn() & 0xFFFFFFFFull);
}

/* ctime and mtime for a caller that has an inode in hand. A volume with no
 * clock keeps whatever it had instead of claiming 1970. */
static inline void ext4_stamp_modify(ext4_inode_t *in) {
  UINT32 now;

  if (in == (ext4_inode_t *)0) {
    return;
  }
  now = ext4_now();
  if (now == 0u) {
    return;
  }
  in->ctime = now;
  in->mtime = now;
}

/* Drop every data block reference from an inode record. An inode that carries
 * the extents flag must keep a valid, zero-entry extent header: zeroing i_block
 * outright leaves the flag saying "this record holds an extent tree" above 60
 * bytes of zeros, which is what e2fsck reports as "corrupt extent header" and
 * what a real kernel refuses to walk. A volume without the extents feature
 * (an ext2/ext3 inode) gets the plain zeroed block map. */
static inline void ext4_inode_blocks_reset(ext4_inode_t *in) {
  UINT32 i;

  for (i = 0u; i < (UINT32)sizeof(in->i_block); i++) {
    in->i_block[i] = 0u;
  }
  if ((in->flags & EXT4_INODE_FLAG_EXTENTS) != 0u) {
    ext4_wr16(in->i_block + 0, EXT4_EXTENT_MAGIC);
    ext4_wr16(in->i_block + 2, 0); /* zero extents */
    ext4_wr16(in->i_block + 4, 4); /* room for four */
    ext4_wr16(in->i_block + 6, 0); /* depth: a leaf */
  }
}

/* Map one logical block of `in` to a physical one. Returns 1 when the block
 * is mapped, 0 when it is a hole and -1 on error. */
int ext4_map_block(ext4_fs_t *fs, UINT32 ino, const ext4_inode_t *in,
                   UINT32 lblk, UINT64 *phys);

/* Insert one extent into an inode's extent tree, growing the tree when the
 * inode's own node runs out of room. `in` is updated in place; the caller
 * writes the inode back. */
int ext4_add_extent(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in, UINT32 lblk,
                    UINT32 len, UINT64 phys);

/* Does this volume describe file blocks with extent trees? An ext2/ext3 volume
 * (or an ext4 one made with -O ^extent) does not: its inodes are classic block
 * maps, and an extent header written there is an inode no other driver reads. */
int ext4_extents_on(ext4_fs_t *fs);

/* Name a block the caller allocated and filled at `lblk` in a classic block
 * map, creating the indirect blocks the map is missing. The block itself is
 * counted by the call, and stays with the caller when the call fails with -1:
 * every pointer slot the call wrote was put back to zero, so the caller can
 * release the block. Returns -2 when the call failed and a pointer slot it
 * wrote could not be cleared - the map on the medium may still name the
 * caller's block, so the caller must NOT release it (leaking is the safe
 * outcome). */
int blockmap_link(ext4_fs_t *fs, ext4_inode_t *in, UINT32 lblk, UINT64 blk);

/* Rollback pair for a block-map link whose inode write failed: snapshot the
 * pointer blocks blockmap_link() is about to rewrite, then undo the link and
 * hand the block(s) back. */
int ext4_blockmap_link_snap(ext4_fs_t *fs, const ext4_inode_t *in, UINT32 lblk);
int ext4_blockmap_link_undo(ext4_fs_t *fs, const ext4_inode_t *now, UINT32 lblk,
                            UINT64 newblk);

/* Free every data block of an inode and reset its extent tree. Returns -1
 * when the tree is not one this driver can walk, in which case nothing was
 * released. */
int ext4_inode_truncate(ext4_fs_t *fs, UINT32 ino);

/* Would ext4_inode_truncate() be able to free this inode's blocks? Answered
 * before a name is removed, so an un-walkable tree leaves the name in place. */
int ext4_inode_can_free(ext4_fs_t *fs, UINT32 ino);

/* How many extents fit in one extent tree node. */
#define EXT4_EXTENTS_PER_LEAF 4u

/* metadata_csum: see csum.c. Every helper is a no-op on a volume without the
 * feature, so callers never test it themselves. */
UINT32 ext4_crc32c(UINT32 crc, const void *buf, UINT32 len);
void   ext4_csum_seed_init(ext4_fs_t *fs);
void   ext4_csum_super(ext4_fs_t *fs, UINT8 *sb);
void   ext4_csum_group_desc(ext4_fs_t *fs, UINT32 g, UINT8 *desc);
void   ext4_csum_inode(ext4_fs_t *fs, UINT32 ino, UINT8 *inode);
void   ext4_csum_extent_block(ext4_fs_t *fs, UINT32 ino, UINT32 gen,
                              UINT8 *blk);
void   ext4_csum_bitmap_store(ext4_fs_t *fs, UINT32 leader, int inode_bitmap,
                              const UINT8 *bitmap);
/* Read-side checks: 1 when the metadata still matches its checksum, 0 when it
 * does not. A volume without metadata_csum has nothing to check and always
 * answers 1, so a caller can refuse on 0 without asking first. */
int    ext4_csum_super_ok(const ext4_fs_t *fs, const UINT8 *sb);
int    ext4_csum_group_desc_ok(const ext4_fs_t *fs, UINT32 g, const UINT8 *desc);
/* The same read for the two records the block map runs on: the inode itself
 * and every extent tree node. A slot that is all zero (a free inode in a
 * lazily initialised table) and a node whose tail is zero (never stamped) are
 * accepted, so a volume that was never checksummed in one place still works. */
int    ext4_csum_inode_ok(const ext4_fs_t *fs, UINT32 ino, const UINT8 *inode);
int    ext4_csum_extent_block_ok(const ext4_fs_t *fs, UINT32 ino, UINT32 gen,
                                 const UINT8 *blk);
/* The bitmap check: the value lives in the descriptor of the flex group that
 * owns the bitmap, so this is also the check that ties a descriptor's claim to
 * the bits it points at. */
int    ext4_csum_bitmap_ok(const ext4_fs_t *fs, UINT32 leader, int inode_bitmap,
                           const UINT8 *bitmap);

/* The group whose descriptor holds the block/inode bitmap of group `g`: in a
 * flex group that is its first member. */
UINT32 ext4_flex_leader(const ext4_fs_t *fs, UINT32 g);

#endif /* NOVUS_EXT4_INT_H */
