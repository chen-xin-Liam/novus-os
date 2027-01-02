/**
 * Novus OS - ext4 inodes and the extent tree (M12).
 *
 * An inode stores either classic block pointers or, when the EXTENTS
 * feature is on, a tree of extents: runs of blocks that belong together.
 * The tree starts in the inode itself (i_block) and grows into index
 * blocks when a file needs more than four runs.
 *
 * The layout of a tree node:
 *
 *   header   magic 0xF30A, entries, max, depth, generation
 *   leaf     depth 0: one extent per entry
 *            extent: logical block, length, physical block (64 bit)
 *   index    depth > 0: one child pointer per entry
 *            index: logical block, child block (64 bit)
 */

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

static UINT8 g_blk[EXT4_BLOCK_MAX];
/* A second node buffer: a leaf split trims the old leaf and fills the new one
 * in the same step, and the two must not share bytes. */
static UINT8 g_blk2[EXT4_BLOCK_MAX];
/* A third buffer for the block-map code and the write-rollback walkers, whose
 * outer block must survive a lookup of the old tree. */
static UINT8 g_blk3[EXT4_BLOCK_MAX];

/* The version of an inode table block before the current edit. One block holds
 * up to 16 inodes (4096 / 256) and the driver edits one record by rewriting
 * the whole block, so a write that fails after part of it landed can leave the
 * new record on the medium while the caller is told -1. Every caller reads -1
 * as "the file did not change" - the write paths then hand the fresh block back
 * to the bitmap and the caller loops or reports a short count - so a record
 * that did move breaks that promise: the file's size and block map change under
 * a failure that said they had not. The snapshot is taken only before the
 * patch and only used when the write fails; 4 KiB is the same per-block scratch
 * the driver already keeps. */
static UINT8 g_ino_prev[EXT4_BLOCK_MAX];

/* Deepest extent tree this driver walks: inode root -> index block -> leaf. */
#define EXT4_EXTENT_DEPTH_MAX 2u

/* ---- clock -------------------------------------------------------------- */

/* ext4_now() and ext4_stamp_modify() live in ext4_int.h: dir.c needs them and
 * a directory test links dir.c without this file. */

/* ---- inode ------------------------------------------------------------- */

int ext4_inode_read(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *out) {
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT32 index = (ino - 1u) % fs->inodes_per_group;
  UINT64 off = (UINT64)index * fs->inode_size;
  UINT32 within = (UINT32)(off % fs->block_size);
  const UINT8 *p;

  if (ino == 0u || blk == 0u) {
    return -1;
  }
  if (ext4_blk_read(fs, blk, g_blk) != 0) {
    return -1;
  }
  p = g_blk + within;
  /* metadata_csum: a record whose two halves come from different versions
   * still parses - i_size from before a write, i_block from after it - and
   * the caller would then map blocks the file does not own. The checksum is
   * the only thing that can tell; a virgin slot is let through (see
   * ext4_csum_inode_ok()). */
  if (!ext4_csum_inode_ok(fs, ino, p)) {
    kputs("[EXT4] inode checksum mismatch; read refused\n");
    return -1;
  }
  memset(out, 0, sizeof(*out));
  out->mode = ext4_rd16(p + 0x00);
  out->atime = ext4_rd32(p + 0x08);
  out->ctime = ext4_rd32(p + 0x0C);
  out->mtime = ext4_rd32(p + 0x10);
  out->dtime = ext4_rd32(p + 0x14);
  out->gen = ext4_rd32(p + 0x64);
  out->links = ext4_rd16(p + 0x1A);
  out->blocks = ext4_rd32(p + 0x1C);
  out->flags = ext4_rd32(p + 0x20);
  out->size = (UINT64)ext4_rd32(p + 0x04);
  if ((fs->feature_ro_compat & EXT4_RO_COMPAT_LARGE_FILE) != 0u) {
    out->size |= (UINT64)ext4_rd32(p + 0x6C) << 32;
  }
  memcpy(out->i_block, p + 0x28, sizeof(out->i_block));
  if (fs->inode_size > 128u &&
      (fs->feature_ro_compat & EXT4_RO_COMPAT_EXTRA_ISIZE) != 0u) {
    out->extra_isize = ext4_rd16(p + 0x80);
  }
  /* i_crtime only exists on an inode record long enough to hold it, and only
   * when i_extra_isize says the extra fields are in use. The two guards are
   * different questions: a 128-byte record has no byte 0x90 at all, while a
   * 256-byte record whose writer claimed no extra fields must not be given a
   * birth time - that would put a value inside a region the previous owner of
   * the record never declared. */
  if (fs->inode_size >= EXT4_CRTIME_END && out->extra_isize >= EXT4_CRTIME_MIN_EXTRA) {
    out->crtime = ext4_rd32(p + EXT4_CRTIME_OFF);
  }
  return 0;
}

int ext4_inode_write(ext4_fs_t *fs, UINT32 ino, const ext4_inode_t *in) {
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT32 index = (ino - 1u) % fs->inodes_per_group;
  UINT64 off = (UINT64)index * fs->inode_size;
  UINT32 within = (UINT32)(off % fs->block_size);
  UINT8 *p;

  if (ino == 0u || blk == 0u) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  if (ext4_blk_read(fs, blk, g_blk) != 0) {
    return -1;
  }
  memcpy(g_ino_prev, g_blk, fs->block_size);
  p = g_blk + within;
  ext4_wr16(p + 0x00, in->mode);
  ext4_wr32(p + 0x04, (UINT32)(in->size & 0xFFFFFFFFu));
  ext4_wr32(p + 0x08, in->atime);
  ext4_wr32(p + 0x0C, in->ctime);
  ext4_wr32(p + 0x10, in->mtime);
  ext4_wr32(p + 0x14, in->dtime);
  ext4_wr16(p + 0x1A, in->links);
  ext4_wr32(p + 0x1C, in->blocks);
  ext4_wr32(p + 0x20, in->flags);
  memcpy(p + 0x28, in->i_block, sizeof(in->i_block));
  if (fs->inode_size > 128u) {
    ext4_wr16(p + 0x80, in->extra_isize);
    ext4_wr32(p + 0x6C, (UINT32)(in->size >> 32));
  }
  /* Birth time, under the same two guards as the read: a record too short to
   * hold it, or one whose i_extra_isize does not reach it, keeps whatever bytes
   * are there instead of gaining a field its own header says it does not use. */
  if (fs->inode_size >= EXT4_CRTIME_END &&
      in->extra_isize >= EXT4_CRTIME_MIN_EXTRA) {
    ext4_wr32(p + EXT4_CRTIME_OFF, in->crtime);
  }
  /* metadata_csum: the inode checksum covers the inode number, the
   * generation (left alone here) and every byte of the raw inode. */
  ext4_csum_inode(fs, ino, p);
  if (ext4_blk_write(fs, blk, g_blk) == 0) {
    return 0;
  }
  /* The edit was reported as failed, but part - possibly all - of it may have
   * landed. -1 is read as "the file did not change", so the block goes back to
   * the version the caller believed was still there. If this write fails too
   * not even the snapshot can help, and the mismatch is reported by whoever
   * reads the record next. */
  if (ext4_blk_write(fs, blk, g_ino_prev) == 0) {
    kputs("[EXT4] inode write failed; block restored\n");
  }
  return -1;
}

int ext4_stat(ext4_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if (size != NULL) {
    *size = in.size;
  }
  if (mode != NULL) {
    *mode = in.mode;
  }
  return 0;
}

/* ---- the extent tree --------------------------------------------------- */

static int inode_has_block_map(const ext4_inode_t *in);
static int blockmap_lookup(ext4_fs_t *fs, const ext4_inode_t *in, UINT32 lblk,
                           UINT64 *phys);
int blockmap_link(ext4_fs_t *fs, ext4_inode_t *in, UINT32 lblk, UINT64 blk);
int ext4_extents_on(ext4_fs_t *fs);
static int blockmap_free_tree(ext4_fs_t *fs, UINT64 blk, UINT32 depth,
                              int dry_run, UINT32 *freed, int *free_failed);
static int extent_run_ok(const ext4_fs_t *fs, UINT64 start, UINT32 len);
static UINT32 blockmap_lblk_path(const ext4_fs_t *fs, UINT32 lblk,
                                 UINT32 *depth_out, UINT32 slot_out[3]);

/* Map one logical block to a physical one.
 * Returns 1 when the block is mapped, 0 when it is a hole and -1 on
 * error. */
/* The walk behind ext4_map_block(). `unwritten` may be NULL; when it is given
 * it is set to 1 if the run that covers `lblk` carries the unwritten marker in
 * its length (ee_len > 0x8000): the blocks belong to the file, but their
 * contents are whatever the medium held before the file reserved them. Readers
 * must treat such a block as zeros and writers must not put data there without
 * converting the extent first. */
static int map_walk(ext4_fs_t *fs, UINT32 ino, const ext4_inode_t *in,
                    UINT32 lblk, UINT64 *phys, int *unwritten) {
  /* The walk starts in the inode's own 60 bytes and continues in a whole
   * block for every index step. Copying a child into a 60-byte buffer used to
   * truncate a leaf to its first four extents, so the fifth run of a promoted
   * tree read back as a hole. */
  const UINT8 *node = in->i_block;
  UINT32       depth;
  UINT32       entries;
  UINT32       i;
  UINT32       node_max = EXT4_EXTENTS_PER_LEAF;
  UINT32       blk_max = (fs->block_size - 12u) / 12u;
  UINT32       want_depth = 0xFFFFFFFFu; /* the root states its own depth */

  *phys = 0;
  if (unwritten != NULL) {
    *unwritten = 0;
  }
  /* An inode that owns blocks but carries no extent header is a classic block
   * map (the ext2/ext3 layout). Reading one used to stop here with -1, so such
   * a file could be stat'ed and - since the last batch - deleted, but never
   * read. */
  if (ext4_rd16(node) != EXT4_EXTENT_MAGIC &&
      (ext4_extents_on(fs) == 0 || inode_has_block_map(in))) {
    return blockmap_lookup(fs, in, lblk, phys);
  }
  for (;;) {
    if (ext4_rd16(node) != EXT4_EXTENT_MAGIC) {
      return -1;
    }
    entries = ext4_rd16(node + 2);
    depth = ext4_rd16(node + 6);
    /* Geometry before walking. A node is either the inode's own 60-byte root
     * (4 slots) or one whole block (blk_max slots), a tree this driver walks
     * has at most two index levels, and a child sits exactly one level below
     * its parent. The header fields were trusted as read: an entry count
     * larger than the buffer made the scan read past the node (a torn leaf
     * with entries=600 read 3 KiB of the neighbouring static buffer as
     * extents), and a child pointing back up the tree made the loop spin for
     * ever. Refuse such a node instead. */
    if (depth > EXT4_EXTENT_DEPTH_MAX) {
      kputs("[EXT4] extent tree deeper than depth 2; read refused\n");
      return -1;
    }
    if (want_depth != 0xFFFFFFFFu && depth != want_depth) {
      kputs("[EXT4] extent node depth disagrees with its parent; read refused\n");
      return -1;
    }
    if (entries > node_max) {
      kputs("[EXT4] extent node entry count out of range; read refused\n");
      return -1;
    }
    if (depth == 0u) {
      for (i = 0; i < entries; i++) {
        const UINT8 *e = node + 12u + i * 12u;
        UINT32 first = ext4_rd32(e);
        UINT32 len = ext4_rd16(e + 4);
        UINT64 start;
        int    un = 0;

        if (len > 32768u) {
          len = len & 0x7FFFu; /* the high bit marks an unwritten extent */
          un = 1;
        }
        if (lblk < first || lblk >= first + len) {
          continue;
        }
        start = ((UINT64)ext4_rd16(e + 6) << 32) | ext4_rd32(e + 8);
        *phys = start + (lblk - first);
        if (unwritten != NULL) {
          *unwritten = un;
        }
        return 1;
      }
      return 0; /* a hole */
    }
    /* An index node: pick the child whose range covers the block. */
    {
      UINT32 chosen = 0;
      int    found = 0;

      for (i = 0; i < entries; i++) {
        const UINT8 *e = node + 12u + i * 12u;

        if (ext4_rd32(e) <= lblk) {
          chosen = i;
          found = 1;
        }
      }
      if (!found) {
        return 0;
      }
      {
        const UINT8 *e = node + 12u + chosen * 12u;
        UINT64 child = ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);

        if (ext4_blk_read(fs, child, g_blk) != 0) {
          return -1;
        }
        /* An index node is a file block like any other: a torn one points at
         * extents the file never had. */
        if (!ext4_csum_extent_block_ok(fs, ino, in->gen, g_blk)) {
          kputs("[EXT4] extent block checksum mismatch; read refused\n");
          return -1;
        }
        node = g_blk;
        node_max = blk_max;
        want_depth = depth - 1u;
      }
    }
  }
}

/* Where a logical block lives. An unwritten run answers 1 with its physical
 * block, exactly as before: callers that walk the map itself (directories, the
 * rollback collector, the tests) want the location, not a verdict on its
 * contents. ext4_read()/ext4_write() use map_walk() directly so they can also
 * ask whether the run is unwritten. */
int ext4_map_block(ext4_fs_t *fs, UINT32 ino, const ext4_inode_t *in,
                    UINT32 lblk, UINT64 *phys) {
  return map_walk(fs, ino, in, lblk, phys, NULL);
}

/* Insert one extent into a leaf node, keeping the order by logical
 * block. Returns 0 when the node had no room. */
static int ext4_leaf_insert(UINT8 *leaf, UINT32 lblk, UINT32 len,
                            UINT64 phys, UINT32 max_extents) {
  UINT32 entries = ext4_rd16(leaf + 2);
  UINT32 i;
  UINT32 pos;

  if (entries >= max_extents) {
    return -1;
  }
  /* Find the first extent that starts after the new one. */
  pos = entries;
  for (i = 0; i < entries; i++) {
    if (ext4_rd32(leaf + 12u + i * 12u) > lblk) {
      pos = i;
      break;
    }
  }
  /* Move the tail one slot to the right. */
  for (i = entries; i > pos; i--) {
    memcpy(leaf + 12u + i * 12u, leaf + 12u + (i - 1u) * 12u, 12u);
  }
  {
    UINT8 *e = leaf + 12u + pos * 12u;

    ext4_wr32(e + 0, lblk);
    ext4_wr16(e + 4, (UINT16)len);
    ext4_wr16(e + 6, (UINT16)(phys >> 32));
    ext4_wr32(e + 8, (UINT32)(phys & 0xFFFFFFFFu));
  }
  ext4_wr16(leaf + 2, (UINT16)(entries + 1u));
  return 0;
}

/* Insert one extent into a depth-2 tree (root in the inode -> index node ->
 * leaf). The read path has always walked all three levels; the write path
 * assumed that anything deeper than the inode's own node was a depth-1 tree,
 * so on a depth-2 inode it read the *index* node into the leaf buffer and
 * inserted an extent record over its child pointer: the leaf's block number
 * lost its low bytes (they became ee_len/ee_start_hi), the tree stopped
 * mapping the file's existing data, and the call still reported success.
 *
 * A leaf with room is updated in place, which covers every write until the
 * leaf fills. Splitting a full leaf would have to insert an index entry into
 * the middle node (and split that node when it is full too), so that case is
 * refused with nothing modified; the caller hands its fresh block back. */
static int extent_insert_depth2(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in,
                                const UINT8 *root, UINT32 entries, UINT32 lblk,
                                UINT32 len, UINT64 phys) {
  UINT32 leaf_max = (fs->block_size - 12u) / 12u;
  UINT32 chosen = 0u;
  UINT32 found = 0u;
  UINT32 mid_entries;
  UINT32 i;
  UINT64 mid_block;
  UINT64 leaf_block;
  const UINT8 *e;

  for (i = 0u; i < entries; i++) {
    e = root + 12u + i * 12u;
    if (ext4_rd32(e) <= lblk) {
      chosen = i;
      found = 1u;
    }
  }
  if (found == 0u) {
    return -1; /* no root entry covers this logical block */
  }
  e = root + 12u + chosen * 12u;
  mid_block = ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
  if (ext4_blk_read(fs, mid_block, g_blk) != 0) {
    return -1;
  }
  if (ext4_rd16(g_blk) != EXT4_EXTENT_MAGIC || ext4_rd16(g_blk + 6) != 1u) {
    kputs("[EXT4] extent index node is not depth 1; write refused\n");
    return -1;
  }
  mid_entries = ext4_rd16(g_blk + 2);
  if (mid_entries == 0u || mid_entries > leaf_max) {
    return -1;
  }
  if (!ext4_csum_extent_block_ok(fs, ino, in->gen, g_blk)) {
    kputs("[EXT4] extent block checksum mismatch; write refused\n");
    return -1;
  }
  found = 0u;
  for (i = 0u; i < mid_entries; i++) {
    e = g_blk + 12u + i * 12u;
    if (ext4_rd32(e) <= lblk) {
      chosen = i;
      found = 1u;
    }
  }
  if (found == 0u) {
    return -1; /* no index entry covers this logical block */
  }
  e = g_blk + 12u + chosen * 12u;
  leaf_block = ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
  if (ext4_blk_read(fs, leaf_block, g_blk2) != 0) {
    return -1;
  }
  if (ext4_rd16(g_blk2) != EXT4_EXTENT_MAGIC || ext4_rd16(g_blk2 + 6) != 0u ||
      ext4_rd16(g_blk2 + 2) > leaf_max) {
    kputs("[EXT4] extent leaf is not depth 0; write refused\n");
    return -1;
  }
  if (!ext4_csum_extent_block_ok(fs, ino, in->gen, g_blk2)) {
    kputs("[EXT4] extent block checksum mismatch; write refused\n");
    return -1;
  }
  if (ext4_leaf_insert(g_blk2, lblk, len, phys, leaf_max) != 0) {
    /* Full leaf: nothing has been written, so the caller's block goes back to
     * the bitmap and the tree stays exactly as it was. */
    kputs("[EXT4] depth-2 extent leaf is full; write refused\n");
    return -1;
  }
  ext4_csum_extent_block(fs, ino, in->gen, g_blk2);
  if (ext4_blk_write(fs, leaf_block, g_blk2) != 0) {
    return -1;
  }
  return 0;
}

/* Add one extent to an inode, growing the tree when the inode's own
 * node runs out of room. */
int ext4_add_extent(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in,
                    UINT32 lblk, UINT32 len, UINT64 phys) {
  UINT8 root[60];
  UINT32 depth;
  UINT32 entries;

  memcpy(root, in->i_block, sizeof(root));
  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    /* No tree yet: start one. */
    memset(root, 0, sizeof(root));
    ext4_wr16(root + 0, EXT4_EXTENT_MAGIC);
    ext4_wr16(root + 2, 0);
    ext4_wr16(root + 4, EXT4_EXTENTS_PER_LEAF);
    ext4_wr16(root + 6, 0);
  }
  depth = ext4_rd16(root + 6);
  entries = ext4_rd16(root + 2);
  /* The inode's own root has room for four slots. A header claiming more is
   * torn or foreign, and every loop below walks root[12..60] by that count -
   * an overflow read that can also turn into an extent index chosen from
   * stack bytes and written back to the medium. */
  if (entries > EXT4_EXTENTS_PER_LEAF) {
    kputs("[EXT4] extent root entry count out of range; write refused\n");
    return -1;
  }

  if (depth == 0u) {
    if (entries < EXT4_EXTENTS_PER_LEAF) {
      if (ext4_leaf_insert(root, lblk, len, phys, EXT4_EXTENTS_PER_LEAF) != 0) {
        return -1;
      }
      memcpy(in->i_block, root, sizeof(root));
      return 0;
    }
    /* The inode's own node is full: promote the tree to depth 1. The four
     * extents move into a fresh leaf block and the inode keeps a single index
     * entry pointing at it, which is the shape the reader below and the free
     * path already walk. Returning success without doing this used to drop
     * the new extent while the caller still wrote the data and grew i_size,
     * leaving a hole and a leaked block. */
    {
      UINT64 leaf = 0;
      UINT32 leaf_max = (fs->block_size - 12u) / 12u;
      UINT8  gen[4];
      UINT32 first;

      if (ext4_alloc_block(fs, &leaf) != 0) {
        return -1;
      }
      memcpy(gen, root + 8u, sizeof(gen));
      /* g_blk is filled only after the allocation: the allocator reads and
       * writes bitmaps through it. */
      memset(g_blk, 0, fs->block_size);
      ext4_wr16(g_blk + 0, EXT4_EXTENT_MAGIC);
      ext4_wr16(g_blk + 2, EXT4_EXTENTS_PER_LEAF);
      ext4_wr16(g_blk + 4, (UINT16)leaf_max);
      ext4_wr16(g_blk + 6, 0);
      ext4_wr32(g_blk + 8, 0);
      memcpy(g_blk + 12u, root + 12u, EXT4_EXTENTS_PER_LEAF * 12u);
      if (ext4_leaf_insert(g_blk, lblk, len, phys, leaf_max) != 0) {
        (void)ext4_free_block(fs, leaf);
        return -1;
      }
      first = ext4_rd32(g_blk + 12u); /* the leaf's lowest logical block */
      ext4_csum_extent_block(fs, ino, in->gen, g_blk);
      if (ext4_blk_write(fs, leaf, g_blk) != 0) {
        (void)ext4_free_block(fs, leaf);
        return -1;
      }
      memset(root, 0, sizeof(root));
      ext4_wr16(root + 0, EXT4_EXTENT_MAGIC);
      ext4_wr16(root + 2, 1);
      ext4_wr16(root + 4, EXT4_EXTENTS_PER_LEAF);
      ext4_wr16(root + 6, 1);
      memcpy(root + 8u, gen, sizeof(gen));
      ext4_wr32(root + 12u, first);
      ext4_wr32(root + 16u, (UINT32)(leaf & 0xFFFFFFFFu));
      ext4_wr16(root + 20u, (UINT16)(leaf >> 32));
      /* The promoted leaf is a block of the file as much as its data is. */
      in->blocks += fs->block_size / 512u;
      memcpy(in->i_block, root, sizeof(root));
      return 0;
    }
  }

  /* Anything deeper than depth 1 is not a tree this writer grows by splitting:
   * handle the one case that needs no split (a depth-2 leaf with room), and
   * refuse the rest before their index nodes can be mistaken for leaves. */
  if (depth > 2u) {
    kputs("[EXT4] extent tree deeper than depth 2; write refused\n");
    return -1;
  }
  if (depth == 2u) {
    return extent_insert_depth2(fs, ino, in, root, entries, lblk, len, phys);
  }

  /* Depth 1: the inode holds index entries, each pointing at a leaf. */
  {
    UINT32 chosen = 0;
    UINT32 i;
    int    found = 0;
    UINT64 leaf_block;

    for (i = 0; i < entries; i++) {
      const UINT8 *e = root + 12u + i * 12u;

      if (ext4_rd32(e) <= lblk) {
        chosen = i;
        found = 1;
      }
    }
    if (!found) {
      return -1;
    }
    {
      const UINT8 *e = root + 12u + chosen * 12u;

      leaf_block = ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
    }
    if (ext4_blk_read(fs, leaf_block, g_blk) != 0) {
      return -1;
    }
    /* The index entry promised a depth-0 leaf with an entry count that fits
     * the block. Without this check a torn header with entries=600 fell past
     * ext4_leaf_insert()'s "full" refusal into the split code, which walked
     * and copied that many slots out of g_blk (into g_blk2, the destination
     * of the split) and stamped the result as a valid leaf. */
    if (ext4_rd16(g_blk) != EXT4_EXTENT_MAGIC || ext4_rd16(g_blk + 6) != 0u ||
        ext4_rd16(g_blk + 2) > (fs->block_size - 12u) / 12u) {
      kputs("[EXT4] extent leaf geometry invalid; write refused\n");
      return -1;
    }
    /* Inserting into a torn leaf and stamping it would make its garbage runs
     * permanent, which is the same rule the directory create path follows. */
    if (!ext4_csum_extent_block_ok(fs, ino, in->gen, g_blk)) {
      kputs("[EXT4] extent block checksum mismatch; write refused\n");
      return -1;
    }
    if (ext4_leaf_insert(g_blk, lblk, len, phys,
                         (fs->block_size - 12u) / 12u) == 0) {
      ext4_csum_extent_block(fs, ino, in->gen, g_blk);
      if (ext4_blk_write(fs, leaf_block, g_blk) != 0) {
        return -1;
      }
      memcpy(in->i_block, root, sizeof(root));
      return 0;
    }
    /* The leaf is full: a new one needs a free index entry. */
    if (entries >= EXT4_EXTENTS_PER_LEAF) {
      return -1;
    }
    {
      UINT64 fresh = 0;
      UINT32 leaf_max = (fs->block_size - 12u) / 12u;
      UINT32 n = ext4_rd16(g_blk + 2);
      UINT32 total;
      UINT32 keep;
      UINT32 move;
      UINT32 pos;
      UINT32 split_key;
      UINT32 j;
      UINT8  newext[12];
      UINT8 *slot;

      if (ext4_alloc_block(fs, &fresh) != 0) {
        return -1;
      }
      /* Where the new run belongs among the leaf's runs. */
      pos = n;
      for (j = 0; j < n; j++) {
        if (ext4_rd32(g_blk + 12u + j * 12u) > lblk) {
          pos = j;
          break;
        }
      }
      ext4_wr32(newext + 0, lblk);
      ext4_wr16(newext + 4, (UINT16)len);
      ext4_wr16(newext + 6, (UINT16)(phys >> 32));
      ext4_wr32(newext + 8, (UINT32)(phys & 0xFFFFFFFFu));
      /* A full leaf that also receives a run from the middle of its range
       * cannot hand just that run a leaf of its own: the new index key would
       * then sit before the old leaf's last runs, and the reader - which picks
       * the last key not above the block - would look for those runs in the
       * new leaf and report a hole. Fill the gap by splitting the runs in
       * half, so the two leaves cover disjoint, ordered ranges. */
      total = n + 1u;
      keep = total / 2u;
      move = total - keep;
      if (keep < pos) {
        split_key = ext4_rd32(g_blk + 12u + keep * 12u);
      } else if (keep == pos) {
        split_key = lblk;
      } else {
        split_key = ext4_rd32(g_blk + 12u + (keep - 1u) * 12u);
      }
      memset(g_blk2, 0, fs->block_size);
      ext4_wr16(g_blk2 + 0, EXT4_EXTENT_MAGIC);
      ext4_wr16(g_blk2 + 2, (UINT16)move);
      ext4_wr16(g_blk2 + 4, (UINT16)leaf_max);
      ext4_wr16(g_blk2 + 6, 0);
      for (j = 0; j < move; j++) {
        UINT32 s = keep + j;
        UINT8 *dst = g_blk2 + 12u + j * 12u;

        if (s < pos) {
          memcpy(dst, g_blk + 12u + s * 12u, 12u);
        } else if (s == pos) {
          memcpy(dst, newext, sizeof(newext));
        } else {
          memcpy(dst, g_blk + 12u + (s - 1u) * 12u, 12u);
        }
      }
      /* Trim the old leaf in place, and put the new run where it belongs.
       * Walking downwards keeps every source slot intact until it is copied:
       * a kept entry only ever moves to a higher slot. */
      j = keep;
      while (j > 0u) {
        j--;
        if (j == pos) {
          memcpy(g_blk + 12u + j * 12u, newext, sizeof(newext));
        } else if (j > pos) {
          memcpy(g_blk + 12u + j * 12u, g_blk + 12u + (j - 1u) * 12u, 12u);
        }
        /* j < pos: the old entry already sits at its slot. */
      }
      ext4_wr16(g_blk + 2, (UINT16)keep);
      /* The new leaf goes to the medium *before* the old one is trimmed.
       * Writing the trimmed old leaf first and then losing the write of the
       * fresh leaf (the allocator's block never made it) freed the fresh block
       * and returned -1, but the old leaf on disk had already dropped every
       * run that was meant to move: those extents were gone from the tree and
       * their data blocks stayed allocated with nothing naming them. Publishing
       * the fresh leaf first leaves the old leaf whole on any failure, and the
       * fresh block - still unreferenced because the inode root is (also) only
       * written after both - simply goes back to the bitmap. */
      ext4_csum_extent_block(fs, ino, in->gen, g_blk2);
      if (ext4_blk_write(fs, fresh, g_blk2) != 0) {
        (void)ext4_free_block(fs, fresh);
        return -1;
      }
      ext4_csum_extent_block(fs, ino, in->gen, g_blk);
      if (ext4_blk_write(fs, leaf_block, g_blk) != 0) {
        (void)ext4_free_block(fs, fresh);
        return -1;
      }
      /* The new leaf is a block of the file as much as its data is, and it is
       * counted once: the same line used to run twice on the promotion path. */
      in->blocks += fs->block_size / 512u;
      /* Keep the index sorted: the new key sits right after the chosen one. */
      for (j = entries; j > chosen + 1u; j--) {
        memcpy(root + 12u + j * 12u, root + 12u + (j - 1u) * 12u, 12u);
      }
      slot = root + 12u + (chosen + 1u) * 12u;
      ext4_wr32(slot + 0, split_key);
      ext4_wr32(slot + 4, (UINT32)(fresh & 0xFFFFFFFFu));
      ext4_wr16(slot + 8, (UINT16)(fresh >> 32));
      ext4_wr16(root + 2, (UINT16)(entries + 1u));
      memcpy(in->i_block, root, sizeof(root));
      return 0;
    }
  }
}

/* ---- rolling back a file write whose inode write failed ------------------
 * ext4_write() builds the file's new map as it goes and only writes the inode
 * at the end to publish it. Along the way existing extent leaves are rewritten
 * in place - a depth-1 leaf split even trims the old leaf on the medium before
 * the inode root stops naming it - and fresh leaf blocks and data blocks are
 * allocated. If that last inode write fails, the old inode on the medium still
 * describes the old map: every block the write allocated was charged to the
 * bitmap with nothing naming it (a leak), and after a split the old inode
 * pointed at a leaf that had already lost the extents moved to the fresh one
 * (existing file data turned into holes).
 *
 * The rollback below snapshots each existing leaf before it is touched and,
 * before restoring those snapshots, walks the in-memory new tree to list every
 * data block and tree block that the old tree does not name. The snapshots go
 * back first; only then are the listed blocks returned to the bitmap. A block
 * the old map still names is never freed, and when a snapshot could not be
 * taken or restored nothing is freed at all: a leak is the only failure the
 * volume is allowed to show. */
#define WR_SNAP_MAX 8u
#define WR_FREE_MAX 512u
static UINT64 g_wr_snap_blk[WR_SNAP_MAX];
static UINT8  g_wr_snap_buf[WR_SNAP_MAX][EXT4_BLOCK_MAX];
static UINT32 g_wr_snap_n;
static int    g_wr_snap_fail;
static UINT64 g_wr_free[WR_FREE_MAX];
static UINT32 g_wr_free_n;
static int    g_wr_free_ovf;
static UINT64 g_wr_kids[(EXT4_BLOCK_MAX - 12u) / 12u];

static void wr_snap_reset(void) {
  g_wr_snap_n = 0u;
  g_wr_snap_fail = 0;
  g_wr_free_n = 0u;
  g_wr_free_ovf = 0;
}

static UINT32 wr_snap_find(UINT64 blk) {
  UINT32 i;

  for (i = 0u; i < g_wr_snap_n; i++) {
    if (g_wr_snap_blk[i] == blk) {
      return i;
    }
  }
  return g_wr_snap_n;
}

static void wr_snap_save(ext4_fs_t *fs, UINT64 blk) {
  if (blk == 0u || g_wr_snap_fail != 0) {
    return;
  }
  if (wr_snap_find(blk) < g_wr_snap_n) {
    return;
  }
  if (g_wr_snap_n >= WR_SNAP_MAX) {
    g_wr_snap_fail = 1;
    return;
  }
  if (ext4_blk_read(fs, blk, g_wr_snap_buf[g_wr_snap_n]) != 0) {
    g_wr_snap_fail = 1;
    return;
  }
  g_wr_snap_blk[g_wr_snap_n] = blk;
  g_wr_snap_n++;
}

static UINT64 wr_idx_block(const UINT8 *e) {
  return ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
}

/* Snapshot the leaf ext4_add_extent() is about to rewrite in place for
 * `lblk` (depth 1 or 2). A depth-0 root changes only in memory. */
static void wr_snap_extent_leaf(ext4_fs_t *fs, const ext4_inode_t *in,
                                UINT32 lblk) {
  const UINT8 *root = in->i_block;
  UINT32 depth, entries, i, chosen = 0u, found = 0u;
  UINT64 child;

  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    return;
  }
  depth = ext4_rd16(root + 6);
  if (depth == 0u || depth > 2u) {
    return;
  }
  entries = ext4_rd16(root + 2);
  if (entries > EXT4_EXTENTS_PER_LEAF) {
    return; /* ext4_add_extent() refuses this root */
  }
  for (i = 0u; i < entries; i++) {
    if (ext4_rd32(root + 12u + i * 12u) <= lblk) {
      chosen = i;
      found = 1u;
    }
  }
  if (found == 0u) {
    return;
  }
  child = wr_idx_block(root + 12u + chosen * 12u);
  if (depth == 1u) {
    wr_snap_save(fs, child);
    return;
  }
  if (child == 0u || !extent_run_ok(fs, child, 1u)) {
    return;
  }
  if (ext4_blk_read(fs, child, g_blk3) != 0) {
    g_wr_snap_fail = 1;
    return;
  }
  if (ext4_rd16(g_blk3) != EXT4_EXTENT_MAGIC ||
      ext4_rd16(g_blk3 + 6) != 1u) {
    return; /* ext4_add_extent() refuses this middle node */
  }
  entries = ext4_rd16(g_blk3 + 2);
  if (entries > (fs->block_size - 12u) / 12u) {
    return;
  }
  found = 0u;
  for (i = 0u; i < entries; i++) {
    if (ext4_rd32(g_blk3 + 12u + i * 12u) <= lblk) {
      chosen = i;
      found = 1u;
    }
  }
  if (found != 0u) {
    wr_snap_save(fs, wr_idx_block(g_blk3 + 12u + chosen * 12u));
  }
}

/* Snapshot the existing indirect blocks blockmap_link() is about to rewrite
 * in place for `lblk`. Levels that do not exist yet are created by the link
 * itself and hang off the in-memory inode until it is written, so the medium
 * does not name them and they need no snapshot. */
static void wr_snap_blockmap_path(ext4_fs_t *fs, const ext4_inode_t *in,
                                  UINT32 lblk) {
  UINT32 depth = 0u, slots[3], d;
  UINT64 cur;

  if (blockmap_lblk_path(fs, lblk, &depth, slots) == 0u) {
    return; /* a direct slot lives in the inode, which is not written yet */
  }
  cur = ext4_rd32(in->i_block + (12u + depth - 1u) * 4u);
  for (d = depth; d >= 1u; d--) {
    if (cur == 0u) {
      return;
    }
    wr_snap_save(fs, cur);
    if (g_wr_snap_fail != 0 || d == 1u) {
      return;
    }
    if (ext4_blk_read(fs, cur, g_blk2) != 0) {
      g_wr_snap_fail = 1;
      return;
    }
    cur = ext4_rd32(g_blk2 + slots[d - 1u] * 4u);
    if (cur != 0u && !extent_run_ok(fs, cur, 1u)) {
      g_wr_snap_fail = 1;
      return;
    }
  }
}

/* ---- rolling back a classic block-map write ----------------------------
 * blockmap_link() writes the new pointer into an existing indirect block (or
 * creates the missing levels and writes them) before ext4_write() publishes
 * the inode. When that last inode write fails the pointer blocks on the
 * medium already name the new data blocks while the inode still carries the
 * old size and i_blocks: the blocks are charged to the bitmap with nothing
 * the published inode reaches. The block maps are small enough to list whole:
 * read the new tree while the medium still holds this call's pointer blocks,
 * restore the snapshots, read the old tree and return every block only the
 * new tree names. Overflow or an unreadable tree keeps them all (a leak). */
#define BM_LIST_MAX 512u
static UINT64 g_bm_now[BM_LIST_MAX];
static UINT64 g_bm_old[BM_LIST_MAX];

static void bm_list_add(UINT64 *list, UINT32 *n, int *ovf, UINT64 blk) {
  UINT32 i;

  if (blk == 0u || *ovf != 0) {
    return;
  }
  for (i = 0u; i < *n; i++) {
    if (list[i] == blk) {
      return;
    }
  }
  if (*n >= BM_LIST_MAX) {
    *ovf = 1;
    return;
  }
  list[*n] = blk;
  (*n)++;
}

static int bm_collect_tree(ext4_fs_t *fs, UINT64 blk, UINT32 depth,
                           UINT64 *list, UINT32 *n, int *ovf) {
  UINT32 i, cnt = fs->block_size / 4u;
  UINT8 *buf;

  if (!extent_run_ok(fs, blk, 1u)) {
    return -1;
  }
  bm_list_add(list, n, ovf, blk);
  if (depth == 0u) {
    return 0;
  }
  if (depth > 3u) {
    return -1;
  }
  buf = (depth == 3u) ? g_blk : (depth == 2u ? g_blk2 : g_blk3);
  if (ext4_blk_read(fs, blk, buf) != 0) {
    return -1;
  }
  for (i = 0u; i < cnt; i++) {
    UINT64 child = ext4_rd32(buf + i * 4u);

    if (child == 0u) {
      continue;
    }
    if (bm_collect_tree(fs, child, depth - 1u, list, n, ovf) != 0) {
      return -1;
    }
  }
  return 0;
}

static int bm_collect_inode(ext4_fs_t *fs, const ext4_inode_t *in,
                            UINT64 *list, UINT32 *n, int *ovf) {
  UINT32 i, depth;

  for (i = 0u; i < 12u; i++) {
    UINT64 p = ext4_rd32(in->i_block + i * 4u);

    if (p != 0u) {
      bm_list_add(list, n, ovf, p);
    }
  }
  for (depth = 1u; depth <= 3u; depth++) {
    UINT64 p = ext4_rd32(in->i_block + (12u + depth - 1u) * 4u);

    if (p == 0u) {
      continue;
    }
    if (bm_collect_tree(fs, p, depth, list, n, ovf) != 0) {
      return -1;
    }
  }
  return 0;
}

static int wr_rollback_blockmap(ext4_fs_t *fs, const ext4_inode_t *old,
                                const ext4_inode_t *now) {
  UINT32 now_n = 0u, old_n = 0u, i, j, left = 0u;
  int now_ovf = 0, old_ovf = 0, restored = 1;

  if (g_wr_snap_fail != 0) {
    kputs("[EXT4] write rollback: block-map snapshot unavailable; new blocks kept\n");
    return 0;
  }
  if (bm_collect_inode(fs, now, g_bm_now, &now_n, &now_ovf) != 0) {
    kputs("[EXT4] write rollback: new block map unreadable; new blocks kept\n");
    return 0;
  }
  for (i = 0u; i < g_wr_snap_n; i++) {
    if (ext4_blk_write(fs, g_wr_snap_blk[i], g_wr_snap_buf[i]) != 0) {
      restored = 0;
    }
  }
  if (restored == 0) {
    kputs("[EXT4] write rollback: block-map restore failed; new blocks kept\n");
    return 0;
  }
  if (bm_collect_inode(fs, old, g_bm_old, &old_n, &old_ovf) != 0) {
    kputs("[EXT4] write rollback: old block map unreadable; new blocks kept\n");
    return 0;
  }
  if (now_ovf != 0 || old_ovf != 0) {
    kputs("[EXT4] write rollback: block-map list overflow; new blocks kept\n");
    return 0;
  }
  for (i = 0u; i < now_n; i++) {
    int shared = 0;

    for (j = 0u; j < old_n; j++) {
      if (g_bm_old[j] == g_bm_now[i]) {
        shared = 1;
        break;
      }
    }
    if (shared != 0) {
      continue;
    }
    if (ext4_free_block(fs, g_bm_now[i]) != 0) {
      left++;
    }
  }
  if (left != 0u) {
    kputs("[EXT4] write rollback: some blocks could not be freed\n");
  }
  return left == 0u ? 1 : 0;
}

/* Look `lblk` up in one leaf node; 1 mapped, 0 hole, -1 malformed. */
static int wr_leaf_find(const UINT8 *buf, UINT32 max_entries, UINT32 lblk,
                        UINT64 *phys) {
  UINT32 entries = ext4_rd16(buf + 2);
  UINT32 i;

  if (entries > max_entries) {
    return -1;
  }
  for (i = 0u; i < entries; i++) {
    const UINT8 *e = buf + 12u + i * 12u;
    UINT32 first = ext4_rd32(e);
    UINT32 len = ext4_rd16(e + 4);

    if (len > 32768u) {
      len &= 0x7FFFu; /* unwritten extent */
    }
    if (lblk < first || lblk - first >= len) {
      continue;
    }
    *phys = ((UINT64)ext4_rd16(e + 6) << 32 | (UINT64)ext4_rd32(e + 8)) +
            (lblk - first);
    return 1;
  }
  return 0;
}

/* The block `blk` as the old tree holds it: the snapshot taken before this
 * write touched it, or the medium when it was not touched. */
static const UINT8 *wr_old_view(ext4_fs_t *fs, UINT64 blk, UINT8 *scratch) {
  UINT32 s = wr_snap_find(blk);

  if (s < g_wr_snap_n) {
    return g_wr_snap_buf[s];
  }
  if (ext4_blk_read(fs, blk, scratch) != 0) {
    return NULL;
  }
  return scratch;
}

/* Map `lblk` through the inode as it was before this write. The in-memory
 * root and the snapshots stand in for what the medium held before ext4_write()
 * started rewriting leaves. Returns 1 mapped, 0 hole, -1 unreadable. */
static int wr_old_map(ext4_fs_t *fs, const ext4_inode_t *old, UINT32 lblk,
                      UINT64 *phys) {
  const UINT8 *root = old->i_block;
  const UINT8 *leaf;
  UINT32 depth, entries, i, chosen = 0u, found = 0u, leaf_max;
  UINT64 child;

  *phys = 0;
  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    return -1;
  }
  depth = ext4_rd16(root + 6);
  entries = ext4_rd16(root + 2);
  if (depth > 2u || entries > EXT4_EXTENTS_PER_LEAF) {
    return -1;
  }
  if (depth == 0u) {
    return wr_leaf_find(root, EXT4_EXTENTS_PER_LEAF, lblk, phys);
  }
  for (i = 0u; i < entries; i++) {
    if (ext4_rd32(root + 12u + i * 12u) <= lblk) {
      chosen = i;
      found = 1u;
    }
  }
  if (found == 0u) {
    return 0;
  }
  child = wr_idx_block(root + 12u + chosen * 12u);
  if (depth == 2u) {
    UINT32 me;

    if (!extent_run_ok(fs, child, 1u) ||
        ext4_blk_read(fs, child, g_blk3) != 0 ||
        ext4_rd16(g_blk3) != EXT4_EXTENT_MAGIC ||
        ext4_rd16(g_blk3 + 6) != 1u) {
      return -1;
    }
    leaf_max = (fs->block_size - 12u) / 12u;
    me = ext4_rd16(g_blk3 + 2);
    if (me > leaf_max) {
      return -1;
    }
    found = 0u;
    for (i = 0u; i < me; i++) {
      if (ext4_rd32(g_blk3 + 12u + i * 12u) <= lblk) {
        chosen = i;
        found = 1u;
      }
    }
    if (found == 0u) {
      return 0;
    }
    child = wr_idx_block(g_blk3 + 12u + chosen * 12u);
  }
  if (!extent_run_ok(fs, child, 1u)) {
    return -1;
  }
  leaf = wr_old_view(fs, child, g_blk);
  if (leaf == NULL) {
    return -1;
  }
  leaf_max = (fs->block_size - 12u) / 12u;
  if (ext4_rd16(leaf) != EXT4_EXTENT_MAGIC || ext4_rd16(leaf + 6) != 0u ||
      ext4_rd16(leaf + 2) > leaf_max) {
    return -1;
  }
  return wr_leaf_find(leaf, leaf_max, lblk, phys);
}

/* Is `want` one of the tree blocks (leaf or middle) the old inode names? */
static int wr_old_has_block(ext4_fs_t *fs, const ext4_inode_t *old,
                            UINT64 want) {
  const UINT8 *root = old->i_block;
  UINT32 depth, entries, i;

  if (want == 0u || ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    return 0;
  }
  depth = ext4_rd16(root + 6);
  entries = ext4_rd16(root + 2);
  if (depth < 1u || depth > 2u || entries > EXT4_EXTENTS_PER_LEAF) {
    return 0;
  }
  for (i = 0u; i < entries; i++) {
    if (wr_idx_block(root + 12u + i * 12u) == want) {
      return 1;
    }
  }
  if (depth == 2u) {
    UINT32 leaf_max = (fs->block_size - 12u) / 12u;

    for (i = 0u; i < entries; i++) {
      UINT64 mid = wr_idx_block(root + 12u + i * 12u);
      UINT32 me, j;

      if (!extent_run_ok(fs, mid, 1u) ||
          ext4_blk_read(fs, mid, g_blk3) != 0 ||
          ext4_rd16(g_blk3) != EXT4_EXTENT_MAGIC ||
          ext4_rd16(g_blk3 + 6) != 1u) {
        continue;
      }
      me = ext4_rd16(g_blk3 + 2);
      if (me > leaf_max) {
        continue;
      }
      for (j = 0u; j < me; j++) {
        if (wr_idx_block(g_blk3 + 12u + j * 12u) == want) {
          return 1;
        }
      }
    }
  }
  return 0;
}

static void wr_add_free(UINT64 blk) {
  UINT32 i;

  if (blk == 0u || g_wr_free_ovf != 0) {
    return;
  }
  for (i = 0u; i < g_wr_free_n; i++) {
    if (g_wr_free[i] == blk) {
      return;
    }
  }
  if (g_wr_free_n >= WR_FREE_MAX) {
    g_wr_free_ovf = 1;
    return;
  }
  g_wr_free[g_wr_free_n] = blk;
  g_wr_free_n++;
}

/* List the data blocks of one leaf of the new tree that the old map does not
 * name (or names elsewhere). */
static void wr_collect_leaf(ext4_fs_t *fs, const ext4_inode_t *old,
                            const UINT8 *leaf, UINT32 max_entries) {
  UINT32 entries = ext4_rd16(leaf + 2);
  UINT32 i;

  if (entries > max_entries) {
    kputs("[EXT4] write rollback: new leaf malformed; blocks kept\n");
    g_wr_free_ovf = 1;
    return;
  }
  for (i = 0u; i < entries; i++) {
    const UINT8 *e = leaf + 12u + i * 12u;
    UINT32 first = ext4_rd32(e);
    UINT32 raw = ext4_rd16(e + 4);
    UINT32 len = raw;
    UINT64 phys;
    UINT32 j;

    if (raw == 0u) {
      continue;
    }
    if (raw > 32768u) {
      continue; /* unwritten extents were not allocated here */
    }
    phys = ((UINT64)ext4_rd16(e + 6) << 32) | (UINT64)ext4_rd32(e + 8);
    for (j = 0u; j < len; j++) {
      UINT64 op = 0;
      int rc;

      if (first > 0xFFFFFFFFu - j) {
        break;
      }
      rc = wr_old_map(fs, old, first + j, &op);
      if (rc < 0) {
        kputs("[EXT4] write rollback: old map unreadable; block kept\n");
        continue;
      }
      if (rc == 1 && op == phys + j) {
        continue; /* the old file already owned this block */
      }
      wr_add_free(phys + j);
    }
  }
}

/* Walk the new in-memory tree over the medium (which still holds this write's
 * leaves - snapshots are restored only afterwards) and list everything the old
 * inode does not name. */
static void wr_collect_now(ext4_fs_t *fs, const ext4_inode_t *old,
                           const ext4_inode_t *now) {
  const UINT8 *root = now->i_block;
  UINT32 depth, entries, i, leaf_max = (fs->block_size - 12u) / 12u;

  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    kputs("[EXT4] write rollback: new inode has no extent root; blocks kept\n");
    g_wr_free_ovf = 1;
    return;
  }
  depth = ext4_rd16(root + 6);
  entries = ext4_rd16(root + 2);
  if (depth > 2u || entries > EXT4_EXTENTS_PER_LEAF) {
    g_wr_free_ovf = 1;
    return;
  }
  if (depth == 0u) {
    wr_collect_leaf(fs, old, root, EXT4_EXTENTS_PER_LEAF);
    return;
  }
  for (i = 0u; i < entries; i++) {
    UINT64 child = wr_idx_block(root + 12u + i * 12u);

    if (depth == 1u) {
      if (!extent_run_ok(fs, child, 1u) ||
          ext4_blk_read(fs, child, g_blk2) != 0 ||
          ext4_rd16(g_blk2) != EXT4_EXTENT_MAGIC ||
          ext4_rd16(g_blk2 + 6) != 0u) {
        g_wr_free_ovf = 1;
        continue;
      }
      wr_collect_leaf(fs, old, g_blk2, leaf_max);
      if (wr_old_has_block(fs, old, child) == 0) {
        wr_add_free(child);
      }
      continue;
    }
    /* depth 2: inode root -> middle (index) -> leaves. */
    {
      UINT32 me, j;

      if (!extent_run_ok(fs, child, 1u) ||
          ext4_blk_read(fs, child, g_blk2) != 0 ||
          ext4_rd16(g_blk2) != EXT4_EXTENT_MAGIC ||
          ext4_rd16(g_blk2 + 6) != 1u) {
        g_wr_free_ovf = 1;
        continue;
      }
      me = ext4_rd16(g_blk2 + 2);
      if (me > leaf_max) {
        g_wr_free_ovf = 1;
        continue;
      }
      for (j = 0u; j < me; j++) {
        g_wr_kids[j] = wr_idx_block(g_blk2 + 12u + j * 12u);
      }
      for (j = 0u; j < me; j++) {
        if (g_wr_kids[j] == 0u || !extent_run_ok(fs, g_wr_kids[j], 1u) ||
            ext4_blk_read(fs, g_wr_kids[j], g_blk2) != 0 ||
            ext4_rd16(g_blk2) != EXT4_EXTENT_MAGIC ||
            ext4_rd16(g_blk2 + 6) != 0u) {
          g_wr_free_ovf = 1;
          continue;
        }
        wr_collect_leaf(fs, old, g_blk2, leaf_max);
      }
      for (j = 0u; j < me; j++) {
        if (g_wr_kids[j] != 0u && wr_old_has_block(fs, old, g_wr_kids[j]) == 0) {
          wr_add_free(g_wr_kids[j]);
        }
      }
      if (wr_old_has_block(fs, old, child) == 0) {
        wr_add_free(child);
      }
    }
  }
}

/* Undo a write whose inode never reached the medium. Returns 1 when the volume
 * is back as the old inode describes it, 0 when the state could not be fully
 * restored (in which case nothing was freed). */
static int wr_rollback(ext4_fs_t *fs, const ext4_inode_t *old,
                       const ext4_inode_t *now, int blockmap) {
  UINT32 i;
  int restored = 1;
  UINT32 left = 0u;

  if (blockmap != 0) {
    return wr_rollback_blockmap(fs, old, now);
  }
  if (g_wr_snap_fail != 0) {
    kputs("[EXT4] write rollback: snapshot unavailable; new blocks kept\n");
    return 0;
  }
  g_wr_free_n = 0u;
  g_wr_free_ovf = 0;
  wr_collect_now(fs, old, now);
  /* Put the leaves back first, so the medium holds the old tree before any
   * block it names can be handed out again. */
  for (i = 0u; i < g_wr_snap_n; i++) {
    if (ext4_blk_write(fs, g_wr_snap_blk[i], g_wr_snap_buf[i]) != 0) {
      restored = 0;
    }
  }
  if (restored == 0) {
    kputs("[EXT4] write rollback: leaf restore failed; new blocks kept\n");
    return 0;
  }
  if (g_wr_free_ovf != 0) {
    kputs("[EXT4] write rollback: undo list overflow; new blocks kept\n");
    return 0;
  }
  for (i = 0u; i < g_wr_free_n; i++) {
    if (ext4_free_block(fs, g_wr_free[i]) != 0) {
      left++;
    }
  }
  if (left != 0u) {
    kputs("[EXT4] write rollback: some blocks could not be freed\n");
  }
  return left == 0u ? 1 : 0;
}

/* ---- file data --------------------------------------------------------- */

int ext4_readlink(ext4_fs_t *fs, UINT32 ino, char *buf, UINT32 cap) {
  ext4_inode_t in;
  UINT32       want;
  INT64        n;

  if (fs == NULL || buf == NULL || cap == 0u) {
    return -1;
  }
  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if ((in.mode & 0xF000u) != 0xA000u) {
    return -1;
  }
  if (in.size > 0xFFFFFFFFull) {
    return -1;
  }
  want = (UINT32)in.size;
  if (want > cap) {
    want = cap;
  }
  if (want == 0u) {
    return 0;
  }
  if ((in.mode & 0xF000u) == 0xA000u && in.size <= 60u && in.blocks == 0u) {
    /* Fast symlink: i_block holds the target bytes, not block pointers. */
    memcpy(buf, in.i_block, want);
    return (int)want;
  }
  n = ext4_read(fs, ino, 0, buf, want);
  if (n < 0 || n > (INT64)want) {
    return -1;
  }
  return (int)n;
}

INT64 ext4_read(ext4_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len) {
  ext4_inode_t in;
  UINT8       *dst = (UINT8 *)buf;
  UINT32       done = 0;

  if (fs == NULL || buf == NULL) {
    return -1;
  }
  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if (off >= in.size) {
    return 0;
  }
  /* A block number is 32 bits in both on-disk layouts and in every helper this
   * loop calls, so an i_size past block 2^32-1 (a damaged inode, or one the
   * write path should never have let grow that far) must read as end of file
   * instead of wrapping onto block 0 and handing the file's first bytes back
   * at an address they never lived at. */
  {
    UINT64 span = (UINT64)0x100000000ull * fs->block_size;

    if (off >= span) {
      return 0;
    }
    if ((UINT64)len > span - off) {
      len = (UINT32)(span - off);
    }
  }
  if (off + len > in.size) {
    len = (UINT32)(in.size - off);
  }
  while (done < len) {
    UINT64 pos = off + done;
    UINT32 lblk = (UINT32)(pos / fs->block_size);
    UINT32 within = (UINT32)(pos % fs->block_size);
    UINT32 n = fs->block_size - within;
    UINT64 phys = 0;
    int    unwritten = 0;
    int    rc;

    if (n > len - done) {
      n = len - done;
    }
    rc = map_walk(fs, ino, &in, lblk, &phys, &unwritten);
    if (rc < 0) {
      return -1;
    }
    if (rc == 0 || unwritten != 0) {
      /* A hole reads as zeros. So does a block of an unwritten extent: the
       * run is allocated, but its bytes are whatever the medium held before
       * the file reserved it - a freed file's contents, or another file's
       * data after a resize. ext4 promises zeros there, and handing the stale
       * bytes back would be a quiet data leak, not just a wrong read. */
      memset(dst + done, 0, n);
    } else {
      if (ext4_blk_read(fs, phys, g_blk) != 0) {
        return -1;
      }
      memcpy(dst + done, g_blk + within, n);
    }
    done += n;
  }
  return (INT64)done;
}

/* ---- releasing a preallocated run -----------------------------------------
 * ext4_write() may not put data into a block whose extent still says its
 * contents are undefined. The general conversion is a tree edit - split the run
 * into the prefix, the block being written and the suffix, then zero the
 * neighbours - and this driver does not do that. One case needs no surgery at
 * all: a write that covers the run from its first block to its last. The run
 * keeps its start, its length and its position, and the only thing that has to
 * change is the bit in ee_len that marks it unwritten. Doing that is what makes
 * a copy onto a file Linux preallocated with fallocate() work, instead of the
 * whole file being refused.
 *
 * mode 0 asks the question and clears the bit when the run is covered whole;
 * mode 1 puts it back after a failed write, so a run nothing was stored into
 * still reads as zeros.
 *
 * Returns 0 when the flag was rewritten, 1 when this call cannot do it (the
 * medium is untouched) and -1 when the extent node could not be written back.
 */
static int ext_flag_run(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in,
                        UINT32 lblk, UINT32 last, int mode,
                        UINT32 *run_first, UINT32 *run_len) {
  UINT8  *node = in->i_block;
  UINT32  depth, entries, i;
  UINT32  node_max = EXT4_EXTENTS_PER_LEAF;
  UINT32  blk_max = (fs->block_size - 12u) / 12u;
  UINT32  want_depth = 0xFFFFFFFFu;
  UINT64  node_blk = 0;
  int     in_root = 1;

  for (;;) {
    if (ext4_rd16(node) != EXT4_EXTENT_MAGIC) {
      return 1;
    }
    entries = ext4_rd16(node + 2);
    depth = ext4_rd16(node + 6);
    if (depth > EXT4_EXTENT_DEPTH_MAX ||
        (want_depth != 0xFFFFFFFFu && depth != want_depth) ||
        entries > node_max) {
      return 1; /* a tree map_walk() itself would refuse */
    }
    if (depth == 0u) {
      break;
    }
    {
      UINT32 chosen = 0;
      int    found = 0;

      for (i = 0; i < entries; i++) {
        if (ext4_rd32(node + 12u + i * 12u) <= lblk) {
          chosen = i;
          found = 1;
        }
      }
      if (!found) {
        return 1;
      }
      node_blk = ((UINT64)ext4_rd16(node + 12u + chosen * 12u + 8) << 32) |
                 ext4_rd32(node + 12u + chosen * 12u + 4);
      if (ext4_blk_read(fs, node_blk, g_blk) != 0) {
        return 1;
      }
      if (!ext4_csum_extent_block_ok(fs, ino, in->gen, g_blk)) {
        return 1;
      }
      node = g_blk;
      node_max = blk_max;
      want_depth = depth - 1u;
      in_root = 0;
    }
  }
  for (i = 0; i < entries; i++) {
    UINT8 *e = node + 12u + i * 12u;
    UINT32 first = ext4_rd32(e);
    UINT32 raw = ext4_rd16(e + 4);
    UINT32 real;

    real = raw & 0x7FFFu;
    if (mode == 0) {
      if (raw <= 32768u) {
        continue; /* an initialised run: nothing to release */
      }
      if (lblk < first || lblk >= first + real) {
        continue;
      }
      /* Only a write that owns the whole run may clear the bit: the blocks it
       * does not cover would otherwise read as whatever the medium holds. */
      if (first < lblk || (UINT64)first + real - 1u > (UINT64)last) {
        return 1;
      }
      *run_first = first;
      *run_len = real;
      ext4_wr16(e + 4, (UINT16)real);
    } else {
      if (first != *run_first || real != *run_len) {
        continue;
      }
      ext4_wr16(e + 4, (UINT16)(real | 0x8000u));
    }
    if (in_root != 0) {
      /* The root lives in the inode record: the inode write at the end of
       * ext4_write() publishes it, checksum included. */
      return 0;
    }
    ext4_csum_extent_block(fs, ino, in->gen, node);
    if (ext4_blk_write(fs, node_blk, node) != 0) {
      return -1;
    }
    return 0;
  }
  return 1;
}

/* ---- splitting a preallocated run for a partial write --------------------
 * A write that covers only some blocks of an unwritten run turns each block
 * it lands in into an initialised one-block extent, leaving the blocks on
 * either side unwritten. The leaf is rebuilt in sorted order and adjacent
 * extents of the same kind are merged, so a sequential write into blocks
 * 2..4 ends with the single extent it started with rather than three runs.
 *
 * The leaf has to have room for the two extra entries a middle-block split
 * needs. The dry call (apply == 0) runs before the data block is written so
 * a full inode root or leaf refuses without touching the medium; the apply
 * call then rewrites the leaf (or the inode root) once the bytes are safely
 * stored. A failed leaf write is put back from the untouched copy in g_blk,
 * so the caller can fall back to the unwritten extent it started with. */
static int ext_split_append(UINT8 *leaf, UINT32 *count, UINT32 max,
                            UINT32 lblk, UINT32 raw, UINT64 phys) {
  if (*count > 0u) {
    UINT8  *pe = leaf + 12u + (*count - 1u) * 12u;
    UINT32  pfirst = ext4_rd32(pe);
    UINT32  praw = ext4_rd16(pe + 4);
    UINT32  plen = (praw > 32768u) ? (praw & 0x7FFFu) : praw;
    UINT32  nlen = (raw > 32768u) ? (raw & 0x7FFFu) : raw;
    UINT64  pphys = ((UINT64)ext4_rd16(pe + 6) << 32) |
                    (UINT64)ext4_rd32(pe + 8);
    int     p_unwritten = (praw > 32768u);
    int     n_unwritten = (raw > 32768u);
    UINT32  merged = plen + nlen;
    UINT32  limit = p_unwritten ? 0x7FFFu : 0x8000u;

    if (p_unwritten == n_unwritten &&
        (UINT64)pfirst + plen == (UINT64)lblk &&
        pphys + plen == phys && merged <= limit) {
      ext4_wr16(pe + 4, (UINT16)(p_unwritten ? (merged | 0x8000u) : merged));
      return 0;
    }
  }
  if (*count >= max) {
    return 1;
  }
  {
    UINT8 *e = leaf + 12u + (*count) * 12u;

    ext4_wr32(e + 0, lblk);
    ext4_wr16(e + 4, (UINT16)raw);
    ext4_wr16(e + 6, (UINT16)(phys >> 32));
    ext4_wr32(e + 8, (UINT32)(phys & 0xFFFFFFFFu));
  }
  (*count)++;
  return 0;
}

/* Make logical block `lblk` a written extent inside an unwritten run. Returns
 * 0 on success, 1 when the tree has no room for the split (nothing changed)
 * and -1 on an I/O failure. */
static int ext_unwritten_split_block(ext4_fs_t *fs, UINT32 ino,
                                     ext4_inode_t *in, UINT32 lblk,
                                     int apply) {
  UINT8 *node = in->i_block;
  UINT32 depth, entries, i, node_max = EXT4_EXTENTS_PER_LEAF;
  UINT32 blk_max = (fs->block_size - 12u) / 12u;
  UINT64 node_blk = 0;
  int    in_root = 1;
  UINT32 idx = 0xFFFFFFFFu;
  UINT32 first = 0u, real = 0u, out = 0u;
  UINT64 phys = 0u;
  UINT8 *tmp;

  if (ext4_rd16(in->i_block) != EXT4_EXTENT_MAGIC) {
    return 1;
  }
  depth = ext4_rd16(in->i_block + 6);
  entries = ext4_rd16(in->i_block + 2);
  if (depth > EXT4_EXTENT_DEPTH_MAX || entries > EXT4_EXTENTS_PER_LEAF) {
    return 1;
  }
  if (depth > 0u) {
    UINT32 chosen = 0u;
    int    found = 0;
    UINT64 child;

    for (i = 0u; i < entries; i++) {
      if (ext4_rd32(in->i_block + 12u + i * 12u) <= lblk) {
        chosen = i;
        found = 1;
      }
    }
    if (found == 0) {
      return 1;
    }
    child = ((UINT64)ext4_rd16(in->i_block + 12u + chosen * 12u + 8) << 32) |
            ext4_rd32(in->i_block + 12u + chosen * 12u + 4);
    if (child == 0u) {
      return 1;
    }
    if (depth == 1u) {
      if (ext4_blk_read(fs, child, g_blk) != 0) {
        return -1;
      }
      node_blk = child;
      node = g_blk;
      in_root = 0;
      node_max = blk_max;
    } else {
      UINT32 me;
      UINT64 leaf_blk;

      if (ext4_blk_read(fs, child, g_blk3) != 0) {
        return -1;
      }
      if (ext4_rd16(g_blk3) != EXT4_EXTENT_MAGIC ||
          ext4_rd16(g_blk3 + 6) != 1u ||
          ext4_rd16(g_blk3 + 2) > blk_max) {
        return 1;
      }
      if (!ext4_csum_extent_block_ok(fs, ino, in->gen, g_blk3)) {
        return 1;
      }
      me = ext4_rd16(g_blk3 + 2);
      chosen = 0u;
      found = 0;
      for (i = 0u; i < me; i++) {
        if (ext4_rd32(g_blk3 + 12u + i * 12u) <= lblk) {
          chosen = i;
          found = 1;
        }
      }
      if (found == 0) {
        return 1;
      }
      leaf_blk = ((UINT64)ext4_rd16(g_blk3 + 12u + chosen * 12u + 8) << 32) |
                 ext4_rd32(g_blk3 + 12u + chosen * 12u + 4);
      if (leaf_blk == 0u || ext4_blk_read(fs, leaf_blk, g_blk) != 0) {
        return -1;
      }
      node_blk = leaf_blk;
      node = g_blk;
      in_root = 0;
      node_max = blk_max;
    }
  }
  if (ext4_rd16(node) != EXT4_EXTENT_MAGIC || ext4_rd16(node + 6) != 0u) {
    return 1;
  }
  entries = ext4_rd16(node + 2);
  if (entries > node_max) {
    return 1;
  }
  if (!in_root && !ext4_csum_extent_block_ok(fs, ino, in->gen, node)) {
    return 1;
  }
  for (i = 0u; i < entries; i++) {
    const UINT8 *e = node + 12u + i * 12u;
    UINT32 f = ext4_rd32(e);
    UINT32 r = ext4_rd16(e + 4);
    UINT32 l;

    if (r <= 32768u) {
      continue;
    }
    l = r & 0x7FFFu;
    if (l == 0u || lblk < f || (UINT64)lblk >= (UINT64)f + l) {
      continue;
    }
    idx = i;
    first = f;
    real = l;
    phys = ((UINT64)ext4_rd16(e + 6) << 32) | (UINT64)ext4_rd32(e + 8);
    break;
  }
  if (idx == 0xFFFFFFFFu) {
    return 1;
  }
  tmp = g_blk3;
  memset(tmp, 0, in_root ? (12u + node_max * 12u) : fs->block_size);
  memcpy(tmp, node, 12u);
  for (i = 0u; i < entries; i++) {
    const UINT8 *e = node + 12u + i * 12u;
    UINT32 f = ext4_rd32(e);
    UINT32 r = ext4_rd16(e + 4);
    UINT64 p = ((UINT64)ext4_rd16(e + 6) << 32) | (UINT64)ext4_rd32(e + 8);

    if (i != idx) {
      if (r != 0u && ext_split_append(tmp, &out, node_max, f, r, p) != 0) {
        return 1;
      }
      continue;
    }
    if (lblk > first) {
      if (ext_split_append(tmp, &out, node_max, first,
                           (lblk - first) | 0x8000u, phys) != 0) {
        return 1;
      }
    }
    if (ext_split_append(tmp, &out, node_max, lblk, 1u,
                         phys + (UINT64)(lblk - first)) != 0) {
      return 1;
    }
    if ((UINT64)lblk + 1u < (UINT64)first + real) {
      UINT32 sfirst = lblk + 1u;
      UINT32 slen = (UINT32)((UINT64)first + real - sfirst);

      if (ext_split_append(tmp, &out, node_max, sfirst, slen | 0x8000u,
                           phys + (UINT64)(sfirst - first)) != 0) {
        return 1;
      }
    }
  }
  if (out > node_max) {
    return 1;
  }
  ext4_wr16(tmp + 2, (UINT16)out);
  if (!apply) {
    return 0;
  }
  if (in_root != 0) {
    memcpy(in->i_block, tmp, sizeof(in->i_block));
    return 0;
  }
  ext4_csum_extent_block(fs, ino, in->gen, tmp);
  if (ext4_blk_write(fs, node_blk, tmp) != 0) {
    (void)ext4_blk_write(fs, node_blk, node);
    return -1;
  }
  return 0;
}

INT64 ext4_write(ext4_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                 UINT32 len) {
  ext4_inode_t    in;
  ext4_inode_t    orig;
  const UINT8    *src = (const UINT8 *)buf;
  UINT32          done = 0;
  UINT32          fresh_blocks = 0;
  int             blockmap;
  int             changed = 0;
  int             mapped_any = 0;
  /* A run released by this call: its blocks hold no file data yet, so the part
   * of each block this write does not cover has to read as zeros, and a failure
   * later in the call has to put the unwritten bit back. */
  UINT32          zero_run_end = 0;
  UINT32          flip_first = 0;
  UINT32          flip_len = 0;
  UINT64          flip_off = 0;
  int             flipped = 0;

  if (fs == NULL || buf == NULL) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  orig = in;
  wr_snap_reset();
  /* A block map has no room for an extent header, so an extent may never be
   * hung off it: ext4_add_extent() would overwrite the direct pointers with an
   * extent tree and turn the inode into something no driver understands. It
   * does have room for more pointers, and blockmap_link() below grows the map
   * through them. What it cannot name is anything past the triple indirect
   * tree, and a write that starts there must fail whole - a partial write that
   * stopped at the first unnameable block would leave the file half updated.
   *
   * Neither layout can name a block number past 2^32-1: lblk is a UINT32 all
   * the way down (ext4_map_block, blockmap_link, ext4_add_extent) and so are
   * ee_block and the extent index entries on disk. Without the shared cap an
   * extents inode accepted an offset of ((UINT64)1 << 32) * block_size: the
   * block number wrapped to 0, the payload overwrote the file's first block
   * and i_size grew to 16 TiB (and the matching read handed block 0 back).
   * Refuse the whole write when its last block does not fit, so a write that
   * crosses the cap rejects instead of landing half of itself. */
  blockmap = (ext4_rd16(in.i_block) != EXT4_EXTENT_MAGIC &&
              (ext4_extents_on(fs) == 0 || inode_has_block_map(&in))) ? 1 : 0;
  if (len != 0u) {
    UINT64 ptrs = fs->block_size / 4u;
    UINT64 limit = 12u + ptrs + ptrs * ptrs + ptrs * ptrs * ptrs;
    UINT64 last;

    if (off > ~(UINT64)0u - (UINT64)len) {
      return -1; /* off + len would wrap the 64-bit size */
    }
    if (limit > 0x100000000ull) {
      limit = 0x100000000ull;
    }
    last = (off + (UINT64)len - 1u) / fs->block_size;
    if (last >= limit) {
      return -1;
    }
  }
  while (done < len) {
    UINT64 pos = off + done;
    UINT32 lblk = (UINT32)(pos / fs->block_size);
    UINT32 within = (UINT32)(pos % fs->block_size);
    UINT32 n = fs->block_size - within;
    UINT64 phys = 0;
    int    rc;
    int    fresh_here = 0;
    int    unwritten = 0;
    int    partial_unwritten = 0;

    if (n > len - done) {
      n = len - done;
    }
    rc = map_walk(fs, ino, &in, lblk, &phys, &unwritten);
    if (rc < 0) {
      goto partial;
    }
    if (unwritten != 0) {
      /* The block exists but the extent still says its contents are undefined.
       * Writing it means converting the run: a write that owns the run whole
       * only has to clear the bit (ext_flag_run() above), while a write that
       * covers part of it would need a split and the zero-filled neighbours
       * this driver does not build. Refusing the second case is the honest
       * answer: before this check the bytes went to the medium and the extent
       * stayed unwritten, so every other ext4 reader (this one included) kept
       * reading zeros while the file looked updated here. */
      UINT32 run_first = 0;
      UINT32 run_len = 0;
      UINT32 last = (UINT32)((off + (UINT64)len - 1u) / fs->block_size);
      int    fr;

      /* A leaf this call rewrites in place is snapshotted first, the same way
       * an extent insert is, so a failed inode write puts the old tree back. */
      wr_snap_extent_leaf(fs, &in, lblk);
      fr = ext_flag_run(fs, ino, &in, lblk, last, 0, &run_first, &run_len);
      if (fr < 0) {
        kputs("[EXT4] write: unwritten run flag update failed\n");
        goto partial;
      }
      if (fr == 0) {
        flipped = 1;
        flip_first = run_first;
        flip_len = run_len;
        flip_off = (UINT64)run_first * fs->block_size;
        zero_run_end = run_first + run_len;
        changed = 1;
      } else {
        /* A write into part of the run splits one block out of it after the
         * data is stored. Check the tree has room before writing anything so
         * a full inode root or leaf refuses with the medium untouched. */
        if (ext_unwritten_split_block(fs, ino, &in, lblk, 0) != 0) {
          kputs("[EXT4] unwritten extent leaf full; write refused\n");
          goto partial;
        }
        partial_unwritten = 1;
      }
    }
    if (rc == 0) {
      /* The block has no space yet: give it one. Whichever layout the inode
       * uses, the number is taken first and the payload is written straight
       * into that block, but the block must not enter the file's map until
       * its data is on the medium. A mapping published ahead of its data
       * names a block that still holds whatever its previous owner left
       * there, and a read of the file hands those bytes back as if the
       * caller had written them. */
      if (ext4_alloc_block(fs, &phys) != 0) {
        goto partial;
      }
      fresh_here = 1;
      memset(g_blk, 0, fs->block_size);
    } else if (lblk < zero_run_end || unwritten != 0) {
      /* A run released by this call, or a block about to be split out of an
       * unwritten one: whatever the medium still holds in these blocks was
       * never the file's data, so the part of the block this write does not
       * cover has to read as zeros - exactly what it read as before. */
      memset(g_blk, 0, fs->block_size);
    } else if (ext4_blk_read(fs, phys, g_blk) != 0) {
      goto partial;
    }
    memcpy(g_blk + within, src + done, n);
    if (ext4_blk_write(fs, phys, g_blk) != 0) {
      if (fresh_here != 0) {
        (void)ext4_free_block(fs, phys);
      }
      goto partial;
    }
    if (partial_unwritten != 0) {
      if (ext_unwritten_split_block(fs, ino, &in, lblk, 1) != 0) {
        kputs("[EXT4] write: unwritten extent split failed; refused\n");
        goto partial;
      }
      changed = 1;
    }
    if (fresh_here != 0) {
      if (blockmap != 0) {
        /* A classic map names the block through a direct slot or an indirect
         * tree, and the tree parts are allocated here. A failure leaves the
         * pointers this call wrote cleared and the block itself still ours,
         * so it goes back to the bitmap with the write that failed. The one
         * exception is -2: a pointer slot could not be cleared and still
         * names this block, so releasing it would hand out a block the map
         * on the medium refers to - it stays allocated (leaked) instead. */
        wr_snap_blockmap_path(fs, &in, lblk);
        rc = blockmap_link(fs, &in, lblk, phys);
        if (rc != 0) {
          if (rc == -2) {
            kputs("[EXT4] write: pointer slot rollback incomplete; block kept\n");
          } else {
            (void)ext4_free_block(fs, phys);
          }
          goto partial;
        }
        mapped_any = 1;
      } else {
        /* Snapshot every leaf this write may rewrite in place before the
         * first change, so an inode write that never lands can put the old
         * tree back (see wr_rollback()). */
        wr_snap_extent_leaf(fs, &in, lblk);
        if (ext4_add_extent(fs, ino, &in, lblk, 1, phys) != 0) {
          (void)ext4_free_block(fs, phys);
          goto partial;
        }
        fresh_blocks++;
      }
    }
    done += n;
    changed = 1;
  }
  if (off + len > in.size) {
    in.size = off + len;
    changed = 1;
  }
  if (fresh_blocks != 0u) {
    in.blocks += fresh_blocks * (fs->block_size / 512u);
  }
  if (changed) {
    /* i_ctime/i_mtime on every write that changed the file, the size-only
     * growth included: a reader of the volume has no other way to tell when
     * the bytes it sees went in. */
    ext4_stamp_modify(&in);
    if (ext4_inode_write(fs, ino, &in) != 0) {
      /* The inode on the medium still describes the old map and size: put
       * every leaf this call rewrote back and return the blocks it allocated
       * (data, and any promoted/split leaf) to the bitmap. */
      (void)wr_rollback(fs, &orig, &in, blockmap);
      return -1;
    }
  }
  return (INT64)done;

partial:
  /* A run this call released but did not fill whole puts its bit back: the
   * blocks it does not count would otherwise become visible as whatever the
   * medium holds there. `done` drops to the run's first byte so the count and
   * the map agree. */
  if (flipped != 0) {
    if (ext_flag_run(fs, ino, &in, flip_first, 0u, 1, &flip_first,
                     &flip_len) != 0) {
      kputs("[EXT4] write: unwritten run flag not restored after a failed write\n");
    }
    if (flip_off >= off && flip_off - off < (UINT64)done) {
      done = (UINT32)(flip_off - off);
    }
    flipped = 0;
  }
  /* A write that stopped part way has three things to answer for, and this
   * path used to get all of them wrong. The blocks it had already given the
   * file were dropped with the in-memory inode (the extent branch returned
   * without storing it, unlike the blockmap branch above), so the bitmap kept
   * them allocated with nothing pointing at them - on an 8 MiB system volume a
   * few failed writes are the whole free space, and no later truncate or
   * unlink can get them back. The size was not moved over the blocks that did
   * land, so the file's map and its length disagreed. And the caller was told
   * -1, as if nothing had been written, when whole blocks of its data were
   * already on the medium.
   *
   * What is left to answer for is only the blocks that made it into the map:
   * both branches now write a fresh block first and publish it - as an extent
   * or through the classic map - only after the data is on the medium, and
   * free the block when either step fails, so a failure on the very first
   * block leaves the volume exactly as it was and -1 is literally true. What
   * it cannot take back is a block published earlier in this same call; those
   * are recorded below. */
  if (done != 0u && off + done > in.size) {
    in.size = off + done;
  }
  if (fresh_blocks != 0u) {
    in.blocks += fresh_blocks * (fs->block_size / 512u);
  }
  if (done != 0u || mapped_any != 0) {
    if (ext4_inode_write(fs, ino, &in) != 0) {
      /* Without the inode write not even the blocks that did land are named
       * on the medium: undo the whole call so -1 stays literally true. */
      (void)wr_rollback(fs, &orig, &in, blockmap);
      return -1;
    }
  }
  return done > 0u ? (INT64)done : -1;
}

/* ---- releasing an extent tree ------------------------------------------
 * Every node of a tree carries the same magic, leaf or index, so a walk that
 * does not know how deep it is cannot "read as far as it goes": an index
 * entry would be taken for an extent, and its child pointer handed to the
 * allocator as a block number. That is how a large file made by Linux (whose
 * trees reach depth 2) used to have blocks of other files cleared out of the
 * bitmap when it was deleted. The walk below only accepts the depths it
 * understands, checks each node's own header against the depth its parent
 * promised, and validates the whole tree before releasing a single block.
 *
 * Depth 0 lives in the inode, depth 1 in leaf blocks, depth 2 in index blocks
 * whose children are leaves. */
static int extent_run_ok(const ext4_fs_t *fs, UINT64 start, UINT32 len) {
  if (len == 0u || start < fs->first_data_block ||
      start >= fs->blocks_count || len > fs->blocks_count - start) {
    return 0;
  }
  return 1;
}

/* One node header: the magic, the depth the parent promised, and an entry
 * count that fits the buffer the node was read into. */
static int extent_node_ok(const ext4_fs_t *fs, const UINT8 *node,
                          UINT32 want_depth, UINT32 max_entries) {
  (void)fs;
  return ext4_rd16(node) == EXT4_EXTENT_MAGIC &&
         ext4_rd16(node + 6) == want_depth &&
         ext4_rd16(node + 2) <= max_entries;
}

/* A refused release (a failed bitmap write, or a bit the allocator already
 * found clear) is remembered in *free_failed. The walk keeps going so the
 * remaining runs and tree blocks are still handed back, and the caller turns
 * the flag into a -1: the old code dropped ext4_free_block()'s answer on the
 * floor, so truncate reported success with a block nobody owned and nobody
 * could get back. */
static void extent_free_failed(int *free_failed) {
  if (free_failed != NULL) {
    *free_failed = 1;
  }
}

/* Free every data block a leaf node describes. With dry_run the runs are only
 * validated, which is what lets a refusal happen before anything is freed. */
static int extent_free_leaf(ext4_fs_t *fs, const UINT8 *leaf, int dry_run,
                            int *free_failed) {
  UINT32 entries = ext4_rd16(leaf + 2);
  UINT32 i;

  for (i = 0; i < entries; i++) {
    const UINT8 *e = leaf + 12u + i * 12u;
    UINT32 len = ext4_rd16(e + 4);
    UINT64 start = ((UINT64)ext4_rd16(e + 6) << 32) | ext4_rd32(e + 8);
    UINT32 j;

    if (len > 32768u) {
      len &= 0x7FFFu; /* the high bit marks an unwritten extent */
    }
    if (!extent_run_ok(fs, start, len)) {
      return -1;
    }
    if (dry_run) {
      continue;
    }
    for (j = 0; j < len; j++) {
      if (ext4_free_block(fs, start + j) != 0) {
        extent_free_failed(free_failed);
      }
    }
  }
  return 0;
}

static int extent_walk(ext4_fs_t *fs, const UINT8 *root, int dry_run,
                       int *free_failed) {
  UINT32 depth = ext4_rd16(root + 6);
  UINT32 entries = ext4_rd16(root + 2);
  UINT32 max_entries = (fs->block_size - 12u) / 12u;
  UINT32 i;

  if (depth > EXT4_EXTENT_DEPTH_MAX ||
      !extent_node_ok(fs, root, depth, EXT4_EXTENTS_PER_LEAF)) {
    return -1;
  }
  if (depth == 0u) {
    return extent_free_leaf(fs, root, dry_run, free_failed);
  }
  for (i = 0; i < entries; i++) {
    const UINT8 *e = root + 12u + i * 12u;
    UINT64 child = ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);

    if (ext4_blk_read(fs, child, g_blk) != 0) {
      return -1;
    }
    if (depth == 1u) {
      if (!extent_node_ok(fs, g_blk, 0u, max_entries) ||
          extent_free_leaf(fs, g_blk, dry_run, free_failed) != 0) {
        return -1;
      }
      if (!dry_run) {
        if (ext4_free_block(fs, child) != 0) {
          extent_free_failed(free_failed);
        }
      }
      continue;
    }
    {
      UINT32 kids = ext4_rd16(g_blk + 2);
      UINT32 k;

      if (!extent_node_ok(fs, g_blk, depth - 1u, max_entries)) {
        return -1;
      }
      for (k = 0; k < kids; k++) {
        const UINT8 *ie = g_blk + 12u + k * 12u;
        UINT64 leaf = ((UINT64)ext4_rd16(ie + 8) << 32) | ext4_rd32(ie + 4);

        if (ext4_blk_read(fs, leaf, g_blk2) != 0 ||
            !extent_node_ok(fs, g_blk2, 0u, max_entries) ||
            extent_free_leaf(fs, g_blk2, dry_run, free_failed) != 0) {
          return -1;
        }
        if (!dry_run) {
          if (ext4_free_block(fs, leaf) != 0) {
            extent_free_failed(free_failed);
          }
        }
      }
      if (!dry_run) {
        if (ext4_free_block(fs, child) != 0) {
          extent_free_failed(free_failed);
        }
      }
    }
  }
  return 0;
}

/* An inode that owns blocks but whose i_block holds no extent header is a
 * classic block map (direct pointers plus single/double/triple indirect), the
 * layout every ext2/ext3 volume uses and one this driver's read and truncate
 * paths do not walk. i_blocks is the authority on whether there is anything to
 * release: it counts 512-byte units, so a never-written file or a fast symlink
 * leaves it at zero while a block-mapped file does not. */
static int inode_has_block_map(const ext4_inode_t *in) {
  return ext4_rd16(in->i_block) != EXT4_EXTENT_MAGIC && in->blocks != 0u;
}

/* ---- releasing a classic block map ------------------------------------- */

/* The map's four levels of indirection need one block buffer each while a
 * parent's pointer list is still being walked, so a third buffer joins the
 * two the extent code uses (declared at the top with them). */

static UINT32 blockmap_ptrs(const ext4_fs_t *fs) {
  return fs->block_size / 4u;
}

/* Resolve one logical block through a classic block map: twelve direct
 * pointers, then single, double and triple indirect trees. The level is picked
 * from the block number first, so a hole above the last allocated block costs
 * one subtraction instead of three block reads; a zero pointer at any level is
 * the hole itself. `depth` counts the pointer levels still to follow, and each
 * level keeps its own buffer because the parent's list is still being walked
 * while the child is loaded. */
static int blockmap_lookup(ext4_fs_t *fs, const ext4_inode_t *in, UINT32 lblk,
                           UINT64 *phys) {
  UINT32 n = blockmap_ptrs(fs);
  UINT32 depth;
  UINT32 idx;
  UINT32 span;
  UINT64 blk;

  *phys = 0;
  if (lblk < 12u) {
    blk = ext4_rd32(in->i_block + lblk * 4u);
    if (blk == 0u) {
      return 0;
    }
    if (!extent_run_ok(fs, blk, 1)) {
      return -1;
    }
    *phys = blk;
    return 1;
  }
  idx = lblk - 12u;
  depth = 1u;
  span = n;
  while (depth < 3u && idx >= span) {
    idx -= span;
    span *= n;
    depth++;
  }
  if (idx >= span) {
    return -1; /* past the triple indirect tree: not addressable */
  }
  blk = ext4_rd32(in->i_block + (12u + depth - 1u) * 4u);
  if (blk == 0u) {
    return 0;
  }
  if (!extent_run_ok(fs, blk, 1)) {
    return -1;
  }
  for (; depth > 0u; depth--) {
    UINT8 *buf = (depth == 3u) ? g_blk : (depth == 2u ? g_blk2 : g_blk3);
    UINT32 stride = 1u;
    UINT32 k;

    for (k = 0; k + 1u < depth; k++) {
      stride *= n;
    }
    if (ext4_blk_read(fs, blk, buf) != 0) {
      return -1;
    }
    blk = ext4_rd32(buf + (idx / stride) * 4u);
    idx %= stride;
    if (blk == 0u) {
      return 0;
    }
    if (!extent_run_ok(fs, blk, 1)) {
      return -1;
    }
  }
  *phys = blk;
  return 1;
}

/* ---- growing a classic block map --------------------------------------- */

/* Give `lblk` a fresh block, hanging it off the direct slot or the indirect
 * tree that names it, and hand the block back in `phys`.
 *
 * A block map is grown, never converted: the twelve direct slots and the three
 * trees are all a classic inode has, and everything a write needs is reachable
 * through one of them. Growing used to be refused outright ("growing a
 * block-mapped file is not supported"), which froze every file on an ext2/ext3
 * volume at the size it had when Novus first wrote it - `cat >> file` and `cp`
 * of a bigger file both stopped at the first block past the map.
 *
 * The path is walked first, while no allocation is in flight: ext4_alloc_block
 * rewrites a group descriptor through g_blk, so a path parked in that buffer
 * would be overwritten under the walk. Missing levels are then allocated top
 * down and the data block last; the pointers are stored bottom up, because each
 * level names the one below it. Every block this call took off the bitmap is
 * released again, and every slot it wrote is cleared, if a later step fails, so
 * a failed write leaves the map exactly as it was. */
/* Why the feature bit and not the inode decides an inode's layout: an ext2 or
 * ext3 volume (and an ext4 volume made with -O ^extent) has no extents feature,
 * so every inode there is a classic block map. Writing an extent header into
 * such an inode produces something only this driver can read - ext2 drivers and
 * e2fsck see a corrupt inode - and growing a directory through
 * ext4_add_extent() overwrote the twelve direct slots it was pointing at, which
 * made every entry of that directory vanish. */
int ext4_extents_on(ext4_fs_t *fs) {
  if (fs == NULL) {
    return 0;
  }
  return (fs->feature_incompat & EXT4_INCOMPAT_EXTENTS) != 0u ? 1 : 0;
}

/* Hang `data` (or a freshly allocated block when `data` is 0) off `lblk`,
 * creating whatever pointer blocks the map is missing. On failure only the
 * blocks this call allocated are released; a block handed in by the caller
 * stays the caller's to free. */
static int blockmap_hook(ext4_fs_t *fs, ext4_inode_t *in, UINT32 lblk,
                         UINT64 data, UINT64 *phys) {
  UINT32 n = blockmap_ptrs(fs);
  UINT32 idx;
  UINT32 depth;
  UINT32 span;
  UINT32 k;
  UINT32 d;
  UINT64 path[3]; /* the pointer block at each level, 0 when it is missing */
  UINT32 slot[3]; /* the slot that level has to name */
  int    fresh[3];/* that pointer block was created by this call */
  UINT64 made[4]; /* every block this call took off the bitmap */
  UINT32 nmade = 0;
  UINT64 wblk[3]; /* pointer blocks already rewritten, and the slot in each */
  UINT32 wslot[3];
  UINT32 nw = 0;
  int    own = (data == 0u) ? 1 : 0;
  UINT64 top;
  UINT32 blocks_before = in->blocks;

  *phys = 0;
  if (lblk < 12u) {
    if (own != 0 && ext4_alloc_block(fs, &data) != 0) {
      return -1;
    }
    ext4_wr32(in->i_block + lblk * 4u, (UINT32)data);
    in->blocks += fs->block_size / 512u;
    *phys = data;
    return 0;
  }
  idx = lblk - 12u;
  depth = 1u;
  span = n;
  while (depth < 3u && idx >= span) {
    idx -= span;
    span *= n;
    depth++;
  }
  if (idx >= span) {
    return -1; /* past the triple indirect tree: not addressable */
  }
  top = ext4_rd32(in->i_block + (12u + depth - 1u) * 4u);
  if (top != 0u && !extent_run_ok(fs, top, 1)) {
    return -1;
  }
  {
    UINT64 cur = top;
    UINT32 rem = idx;

    for (d = depth; d >= 1u; d--) {
      UINT32 stride = 1u;

      for (k = 0; k + 1u < d; k++) {
        stride *= n;
      }
      slot[d - 1u] = rem / stride;
      rem %= stride;
      path[d - 1u] = cur;
      fresh[d - 1u] = 0;
      /* A zero pointer means the levels below are missing too: nothing can
       * reference them, so there is nothing to read. */
      if (d > 1u && cur != 0u) {
        if (ext4_blk_read(fs, cur, g_blk2) != 0) {
          return -1;
        }
        cur = ext4_rd32(g_blk2 + slot[d - 1u] * 4u);
        if (cur != 0u && !extent_run_ok(fs, cur, 1)) {
          return -1;
        }
      } else if (d > 1u) {
        cur = 0;
      }
    }
  }
  for (d = depth; d >= 1u; d--) {
    if (path[d - 1u] == 0u) {
      UINT64 b = 0;

      if (ext4_alloc_block(fs, &b) != 0) {
        goto fail;
      }
      path[d - 1u] = b;
      fresh[d - 1u] = 1;
      made[nmade++] = b;
      in->blocks += fs->block_size / 512u;
    }
  }
  if (own != 0) {
    if (ext4_alloc_block(fs, &data) != 0) {
      goto fail;
    }
    made[nmade++] = data;
  }
  for (d = 1u; d <= depth; d++) {
    UINT64 child = (d == 1u) ? data : path[d - 2u];

    if (fresh[d - 1u] != 0) {
      memset(g_blk3, 0, fs->block_size);
    } else if (ext4_blk_read(fs, path[d - 1u], g_blk3) != 0) {
      goto fail;
    }
    ext4_wr32(g_blk3 + slot[d - 1u] * 4u, (UINT32)child);
    if (ext4_blk_write(fs, path[d - 1u], g_blk3) != 0) {
      goto fail;
    }
    wblk[nw] = path[d - 1u];
    wslot[nw] = slot[d - 1u];
    nw++;
  }
  if (top == 0u) {
    /* The tree hangs off a slot that was empty: the inode carries the root. */
    ext4_wr32(in->i_block + (12u + depth - 1u) * 4u, (UINT32)path[depth - 1u]);
  }
  in->blocks += fs->block_size / 512u;
  *phys = data;
  return 0;

fail:
  /* Clear the slots first: a pointer that survives would name a block the
   * bitmap is about to hand to someone else. A clear write that itself fails
   * must not be followed by freeing the child: the slot on the medium still
   * names it, so releasing it would leave a live pointer block pointing at a
   * free block (the next allocation reuses it and two files share a block).
   * Work out which blocks are still reachable from such a slot and keep them
   * out of the bitmap - a leak is the safe failure here. When the caller's
   * own block is one of them, -2 tells the caller not to release it either. */
  {
    int clear_ok[3];
    int referenced[3];
    int any_failed = 0;
    int data_kept = 0;

    for (k = 0; k < nw; k++) {
      clear_ok[k] = 0;
      referenced[k] = 0;
      if (ext4_blk_read(fs, wblk[k], g_blk3) == 0) {
        ext4_wr32(g_blk3 + wslot[k] * 4u, 0);
        if (ext4_blk_write(fs, wblk[k], g_blk3) == 0) {
          clear_ok[k] = 1;
        }
      }
      if (clear_ok[k] == 0) {
        any_failed = 1;
      }
    }
    if (any_failed != 0) {
      /* wblk[k] sits at pointer level k+1. The top one rewritten is on the
       * medium's live tree only when it existed before this call; anything
       * this call allocated hangs off a slot whose write failed or off the
       * inode slot, which is not updated until the end. */
      referenced[nw - 1u] = (fresh[nw - 1u] == 0) ? 1 : 0;
      for (k = nw; k > 1u; k--) {
        if (referenced[k - 1u] != 0 && clear_ok[k - 1u] == 0) {
          referenced[k - 2u] = 1;
        }
      }
      if (referenced[0] != 0 && clear_ok[0] == 0) {
        data_kept = 1;
      }
    }
    for (k = 0; k < nmade; k++) {
      int keep = 0;

      if (own != 0 && data_kept != 0 && made[k] == data) {
        keep = 1;
      }
      if (any_failed != 0) {
        UINT32 j;

        for (j = 0; j < nw; j++) {
          if (fresh[j] != 0 && path[j] == made[k] && referenced[j] != 0) {
            keep = 1;
          }
        }
      }
      if (keep == 0) {
        (void)ext4_free_block(fs, made[k]);
      }
    }
    in->blocks = blocks_before;
    if (own == 0 && data_kept != 0) {
      return -2;
    }
  }
  return -1;
}

/* Name a block the caller already allocated and filled, which is how a
 * directory block joins the map - and how a file write publishes a data block
 * only once its payload is on the medium. */
int blockmap_link(ext4_fs_t *fs, ext4_inode_t *in, UINT32 lblk, UINT64 blk) {
  UINT64 ignored = 0;

  return blockmap_hook(fs, in, lblk, blk, &ignored);
}

/* Release one indirect subtree. `depth` counts how many pointer levels sit
 * between this block and the data: a data block is depth 0, a block whose
 * entries are data pointers is depth 1, and so on. With dry_run nothing is
 * freed and only the shape is checked, which is what lets the caller refuse a
 * corrupt map before the first bit is cleared. */
static int blockmap_free_tree(ext4_fs_t *fs, UINT64 blk, UINT32 depth,
                              int dry_run, UINT32 *freed, int *free_failed) {
  UINT32 i;
  UINT32 n = blockmap_ptrs(fs);
  UINT8 *buf;

  if (!extent_run_ok(fs, blk, 1)) {
    return -1;
  }
  if (depth == 0u) {
    if (!dry_run && ext4_free_block(fs, blk) != 0) {
      /* The allocator refused this block (bitmap write failed, or the bit
       * was already clear). Keep walking the rest of the map: aborting here
       * stranded every block still named by the inode, and the caller got
       * only a generic failure. The refusal is recorded so truncate can
       * report the partial release instead of a flat success. */
      *free_failed = 1;
    }
    (*freed)++;
    return 0;
  }
  if (depth > 3u) {
    return -1;
  }
  buf = (depth == 3u) ? g_blk : (depth == 2u ? g_blk2 : g_blk3);
  if (ext4_blk_read(fs, blk, buf) != 0) {
    return -1;
  }
  for (i = 0; i < n; i++) {
    UINT64 child = ext4_rd32(buf + i * 4u);

    if (child == 0u) {
      continue;
    }
    if (blockmap_free_tree(fs, child, depth - 1u, dry_run, freed,
                           free_failed) != 0) {
      return -1;
    }
  }
  /* The indirect block itself is part of the file's allocation and only goes
   * away once every pointer in it has been released. */
  if (!dry_run && ext4_free_block(fs, blk) != 0) {
    *free_failed = 1;
  }
  (*freed)++;
  return 0;
}

/* ---- rolling back a block-map link --------------------------------------
 * A directory that grows through its classic block map writes the new pointer
 * (and any indirect block it needs) straight onto the medium; the inode that
 * publishes i_size and i_blocks follows. When that last write fails the map
 * already names the new block, so the caller gets -1 with a block - and on a
 * fresh indirect chain, several blocks - gone from the bitmap that the inode
 * still on the medium does not describe. The two helpers below take a
 * snapshot of the pointer blocks blockmap_link() is about to rewrite and put
 * the medium back afterwards. A chain blockmap_link() built from nothing hangs
 * only off the in-memory copy of the inode: restoring the snapshots leaves it
 * unreferenced on the medium, so it goes back to the bitmap whole. */
static UINT64 g_bms_blk[3];
static UINT8  g_bms_buf[3][EXT4_BLOCK_MAX];
static UINT32 g_bms_n;

/* Fill *depth_out and slot[0..depth-1] for `lblk`, or return 0 when the block
 * needs no indirect block (a direct slot) or is past the triple indirect
 * tree. Mirrors the index arithmetic in blockmap_hook(). */
static UINT32 blockmap_lblk_path(const ext4_fs_t *fs, UINT32 lblk,
                                 UINT32 *depth_out, UINT32 slot_out[3]) {
  UINT32 n = blockmap_ptrs(fs);
  UINT32 idx, depth, span, d, k, rem;

  if (lblk < 12u) {
    return 0u;
  }
  idx = lblk - 12u;
  depth = 1u;
  span = n;
  while (depth < 3u && idx >= span) {
    idx -= span;
    span *= n;
    depth++;
  }
  if (idx >= span) {
    return 0u;
  }
  rem = idx;
  for (d = depth; d >= 1u; d--) {
    UINT32 stride = 1u;

    for (k = 0u; k + 1u < d; k++) {
      stride *= n;
    }
    slot_out[d - 1u] = rem / stride;
    rem %= stride;
  }
  *depth_out = depth;
  return depth;
}

/* Snapshot the existing pointer blocks blockmap_link() will rewrite for
 * `lblk`. Returns the number of blocks kept (0 for a direct slot). */
int ext4_blockmap_link_snap(ext4_fs_t *fs, const ext4_inode_t *in,
                            UINT32 lblk) {
  UINT32 depth = 0u;
  UINT32 slots[3];
  UINT32 d;
  UINT64 cur;

  g_bms_n = 0u;
  if (blockmap_lblk_path(fs, lblk, &depth, slots) == 0u) {
    return 0;
  }
  cur = ext4_rd32(in->i_block + (12u + depth - 1u) * 4u);
  for (d = depth; d >= 1u; d--) {
    if (cur == 0u) {
      break;
    }
    if (g_bms_n >= 3u || !extent_run_ok(fs, cur, 1)) {
      g_bms_n = 0u;
      return -1;
    }
    if (ext4_blk_read(fs, cur, g_bms_buf[g_bms_n]) != 0) {
      g_bms_n = 0u;
      return -1;
    }
    g_bms_blk[g_bms_n] = cur;
    g_bms_n++;
    if (d > 1u) {
      cur = ext4_rd32(g_bms_buf[g_bms_n - 1u] + slots[d - 1u] * 4u);
    }
  }
  return (int)g_bms_n;
}

/* Put the medium back after blockmap_link() ran for `lblk` (resulting in the
 * in-memory map `now`) but the caller's inode write failed. Returns 1 when
 * `newblk` is back in the bitmap and the tree on the medium is what it was,
 * 0 when a restore write failed and nothing could safely be released. */
int ext4_blockmap_link_undo(ext4_fs_t *fs, const ext4_inode_t *now,
                            UINT32 lblk, UINT64 newblk) {
  UINT32 depth = 0u;
  UINT32 slots[3];
  UINT64 old_path[3];
  UINT64 now_path[3];
  UINT64 cur;
  UINT32 d, i, k;
  UINT32 freed = 0u;
  int    restored = 1;
  int    fresh_at = -1;

  if (lblk < 12u) {
    /* A direct slot lives in the inode, so nothing on the medium changed. */
    return ext4_free_block(fs, newblk) == 0 ? 1 : 0;
  }
  if (blockmap_lblk_path(fs, lblk, &depth, slots) == 0u) {
    return 0; /* blockmap_link() refuses this block, so it never ran */
  }
  for (d = 0u; d < 3u; d++) {
    old_path[d] = 0u;
    now_path[d] = 0u;
  }
  /* `now` is walked over the medium while it still holds the new pointer
   * blocks; restore happens only after the shape is known. */
  cur = ext4_rd32(now->i_block + (12u + depth - 1u) * 4u);
  for (d = depth; d >= 1u; d--) {
    now_path[d - 1u] = cur;
    if (cur == 0u) {
      break;
    }
    if (d > 1u) {
      if (ext4_blk_read(fs, cur, g_blk) != 0) {
        restored = 0;
        break;
      }
      cur = ext4_rd32(g_blk + slots[d - 1u] * 4u);
    }
  }
  for (i = 0u; i < g_bms_n && i < depth; i++) {
    old_path[depth - 1u - i] = g_bms_blk[i];
  }
  if (restored != 0) {
    /* The shallowest block that differs from the snapshot is the root of the
     * chain blockmap_link() created. */
    for (k = depth; k >= 1u; k--) {
      if (now_path[k - 1u] != 0u && now_path[k - 1u] != old_path[k - 1u]) {
        fresh_at = (int)(k - 1u);
        break;
      }
    }
    for (i = 0u; i < g_bms_n; i++) {
      if (ext4_blk_write(fs, g_bms_blk[i], g_bms_buf[i]) != 0) {
        restored = 0;
      }
    }
  }
  if (restored == 0) {
    g_bms_n = 0u;
    return 0;
  }
  if (fresh_at >= 0) {
    /* The fresh chain owns the new pointers all the way down to and including
     * the caller's data block. */
    int ignored_free = 0;

    (void)blockmap_free_tree(fs, now_path[fresh_at], (UINT32)fresh_at + 1u, 0,
                             &freed, &ignored_free);
  } else {
    (void)ext4_free_block(fs, newblk);
  }
  g_bms_n = 0u;
  return 1;
}

/* Walk the twelve direct pointers and the single/double/triple indirect trees
 * of a block-mapped inode. i_blocks (in 512-byte units) is the ceiling: a map
 * that names more blocks than the inode claims has duplicated or forged
 * pointers, so it is refused rather than freed twice. */
static int blockmap_walk(ext4_fs_t *fs, const ext4_inode_t *in, int dry_run,
                         UINT32 *freed, int *free_failed) {
  UINT32 i;
  UINT32 limit;
  UINT32 depth;

  *freed = 0;
  *free_failed = 0;
  if (in->blocks == 0u) {
    return 0;
  }
  /* Rounded up: the formatter gives tiny volumes a 1000-byte block, so a block
   * is not always a whole number of i_blocks units, and rounding down would
   * refuse a map that is in fact consistent. */
  limit = (UINT32)(((UINT64)in->blocks * 512u + fs->block_size - 1u) /
                   fs->block_size);
  for (i = 0; i < 12u; i++) {
    UINT64 p = ext4_rd32(in->i_block + i * 4u);

    if (p == 0u) {
      continue;
    }
    if (blockmap_free_tree(fs, p, 0u, dry_run, freed, free_failed) != 0) {
      return -1;
    }
  }
  for (depth = 1u; depth <= 3u; depth++) {
    UINT64 p = ext4_rd32(in->i_block + (12u + depth - 1u) * 4u);

    if (p == 0u) {
      continue;
    }
    if (blockmap_free_tree(fs, p, depth, dry_run, freed, free_failed) != 0) {
      return -1;
    }
  }
  /* The inode also pays for its xattr block, so i_blocks may exceed the map;
   * naming more blocks than that is the shape a duplicated pointer takes. */
  if (*freed > limit) {
    return -1;
  }
  return 0;
}

/* Can this inode's blocks be released one by one? A caller that is about to
 * delete the name asks first, so a tree the driver cannot walk leaves both the
 * name and the inode in place instead of half-freed. */
int ext4_inode_can_free(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;
  UINT8       root[60];

  if (fs == NULL || ext4_inode_read(fs, ino, &in) != 0) {
    return 0;
  }
  memcpy(root, in.i_block, sizeof(root));
  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    UINT32 freed;
    int    ignored = 0;

    if (!inode_has_block_map(&in)) {
      return 1; /* nothing allocated: a never-written file or a fast symlink */
    }
    /* A block map is walked level by level, so the same dry run the extent
     * code uses decides whether the whole thing is releasable. */
    return blockmap_walk(fs, &in, 1, &freed, &ignored) == 0;
  }
  {
    int ignored = 0;

    return extent_walk(fs, root, 1, &ignored) == 0;
  }
}

/* Free every data block of an inode and reset its extent tree. */
int ext4_inode_truncate(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;
  ext4_inode_t old;
  UINT8       node[60];

  if (fs == NULL || ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  /* Releasing the blocks changes the inode, so it carries a new ctime/mtime on
   * every branch that writes it back below. */
  ext4_stamp_modify(&in);
  memcpy(node, in.i_block, sizeof(node));
  if (ext4_rd16(node) != EXT4_EXTENT_MAGIC) {
    UINT32 freed;
    int    free_failed = 0;

    if (!inode_has_block_map(&in)) {
      in.size = 0;
      ext4_inode_blocks_reset(&in);
      return ext4_inode_write(fs, ino, &in);
    }
    /* A block map is walked level by level, so the same dry run the extent
     * code uses decides whether the whole thing is releasable. */
    if (blockmap_walk(fs, &in, 1, &freed, &free_failed) != 0) {
      kputs("[EXT4] inode ");
      kputs_dec(ino);
      kputs(" has a block map this driver cannot release\n");
      return -1;
    }
    /* Stop pointing at the blocks before putting them back in the bitmap. The
     * other order (free first, then clear the inode) left a failed inode-table
     * write - a lost sector or a medium that refused it - with the blocks free
     * for reuse while the on-disk inode still named them and kept its old
     * size: the next file allocated one of them and overwrote this file's
     * data, and a retry freed them a second time. Clearing the inode first
     * makes the commit point the inode write: if it fails nothing was freed
     * and the file is untouched; once it lands the blocks are unreferenced and
     * may be released. A failure during the release can then only leak a
     * block, never hand an in-use block to another file. */
    old = in;
    in.size = 0;
    in.blocks = 0;
    ext4_inode_blocks_reset(&in);
    if (ext4_inode_write(fs, ino, &in) != 0) {
      return -1;
    }
    if (blockmap_walk(fs, &old, 0, &freed, &free_failed) != 0) {
      kputs("[EXT4] inode ");
      kputs_dec(ino);
      kputs(" block map release failed after inode clear\n");
      return -1;
    }
    if (free_failed != 0) {
      /* Some block could not be returned to the bitmap (a failed bitmap
       * write or a bit already clear). The walk still released the rest of
       * the map, and -1 is the caller's only signal that the release was
       * incomplete. */
      kputs("[EXT4] inode ");
      kputs_dec(ino);
      kputs(" block map release: allocator refused a block\n");
      return -1;
    }
    return 0;
  }
  /* Validate the whole tree first: refusing halfway would leave the inode
   * pointing at blocks that are already back in the bitmap. */
  {
    int free_failed = 0;

    if (extent_walk(fs, node, 1, &free_failed) != 0) {
      return -1;
    }
    /* Commit the cleared inode before freeing anything; see the block-map
     * branch above for why the bitmap must not run ahead of the inode. */
    in.size = 0;
    in.blocks = 0;
    ext4_inode_blocks_reset(&in);
    if (ext4_inode_write(fs, ino, &in) != 0) {
      return -1;
    }
    free_failed = 0;
    if (extent_walk(fs, node, 0, &free_failed) != 0) {
      kputs("[EXT4] inode ");
      kputs_dec(ino);
      kputs(" extent tree release failed after inode clear\n");
      return -1;
    }
    if (free_failed != 0) {
      /* The inode no longer names these blocks, but the allocator refused at
       * least one of them (a failed bitmap write, or a bit already clear), so
       * those blocks are stranded until an fsck. Saying -1 is the only way the
       * caller learns the release was incomplete. */
      kputs("[EXT4] inode ");
      kputs_dec(ino);
      kputs(" extent release: allocator refused a block\n");
      return -1;
    }
    return 0;
  }
}
