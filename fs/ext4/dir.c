/**
 * Novus OS - ext4 directories (M12).
 *
 * A directory is a file whose data blocks hold a chain of variable length
 * records (ext4_dir_entry_2): inode, record length, name length, file
 * type and the name itself. Two shapes exist:
 *
 *   linear   every block is a plain record chain, scanned front to back.
 *   htree    block 0 carries a hashed index (the "dx root"); its entries
 *            point at leaf blocks that hold the plain record chains. The
 *            index hides itself behind the ".." entry's record length, so
 *            a naive linear scan of the leaves alone would miss nothing
 *            important - but the index blocks themselves are not chains, so
 *            we walk the tree instead.
 *
 * The inode flag EXT4_INDEX_FL (0x1000) marks an htree directory; a linear
 * one never has it. Both shapes are read. Writing goes through the linear
 * path, so a directory that Linux had indexed is converted back first
 * (dir_deindex): a depth-0 tree needs nothing more than clearing the flag,
 * because its block 0 is already shaped like an empty linear block and the
 * leaves are ordinary record chains. Building an index of our own is the
 * next milestone.
 */

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

/* Separate bounce buffer from inode.c's g_blk: the extent mapper there uses
 * g_blk while we hold a directory block in g_dirblk, and the two must not
 * clobber each other. */
static UINT8 g_dirblk[EXT4_BLOCK_MAX];

/* Snapshot of the leaf block an extent insertion into a depth-1/2 directory
 * tree is about to rewrite (see dir_grow_undo_extent()). */
static UINT8 g_dir_snap[EXT4_BLOCK_MAX];

/* Copy of the parent's directory block taken by ext4_unlink() before the
 * removed name is dropped (see the truncate-failure rollback there). */
static UINT8 g_unlink_snap[EXT4_BLOCK_MAX];

/* The inode flag that says a directory is indexed (htree). */
#define EXT4_INDEX_FL 0x1000u

/* Bytes of a directory block that can hold entries. A metadata_csum volume
 * spends the last 12 on the checksum tail; an entry that runs into it would
 * both hide the tail and break the checksum. */
static UINT32 dir_room(const ext4_fs_t *fs) {
  return fs->block_size - (fs->metadata_csum != 0u ? EXT4_DIR_TAIL_SIZE : 0u);
}

/* Round a record length up to the 4-byte boundary ext4 requires. */
static UINT32 dir_rec_len(UINT32 name_len) {
  return (8u + name_len + 3u) & ~(UINT32)3u;
}

/* Is one record a believable link in the chain?
 *
 * Every scan below walks a block by hopping rec_len bytes at a time and then
 * reads the name that sits behind the 8-byte header. Neither number was ever
 * checked against the other, and that is all a block that is not a record chain
 * needs in order to be walked as one:
 *
 *   - a record whose rec_len cannot hold its own name makes the name read run
 *     past the record into its neighbour, and at the end of the block past
 *     g_dirblk itself. A name_len of 255 asks for 255 bytes after the header;
 *     the last record of a 4 KiB block has twelve.
 *   - dir_add_entry() charges a record dir_rec_len(name_len) bytes and hands the
 *     remainder over as slack. When the name it read is longer than the record,
 *     that subtraction wraps around, the "slack" comes out huge, and the new
 *     entry is written at an offset past the end of the block - a write outside
 *     the buffer, not merely a wrong reading of it.
 *
 * metadata_csum is not the safety net for this: an ext2/ext3 volume, or a block
 * whose all-zero tail twelve mean "never stamped", has no checksum at all, and a
 * block that a crash or a foreign writer left half-rewritten is exactly the case
 * this catches. The rules are the format's own - a record is at least 8 bytes,
 * is 4-byte aligned, can hold dir_rec_len(name_len) bytes, and ends inside the
 * block. `limit` is the block size rather than dir_room(): a legal record may
 * run into the checksum tail (nothing forbids it), and only the buffer bound
 * matters for safety. */
static int dir_rec_ok(UINT32 off, UINT32 rec, UINT32 nlen, UINT32 limit) {
  if (rec < 8u || (rec & 3u) != 0u || dir_rec_len(nlen) > rec) {
    return 0;
  }
  return (off + rec <= limit) ? 1 : 0;
}

/* Write one directory block, refreshing its checksum tail first. Every write
 * of a directory block goes through here: a block whose tail is stale makes
 * fsck throw the whole directory away. */
static int dir_write(ext4_fs_t *fs, const ext4_inode_t *dir, UINT32 dir_ino,
                     UINT64 phys, UINT8 *buf) {
  if (fs->metadata_csum != 0u) {
    UINT32 room = dir_room(fs);
    UINT32 c;
    UINT8  io[4];
    UINT8  gen[4];
    UINT32 off = 0u;

    /* A chain that ends at block_size predates the feature (or came from a
     * foreign writer): the tail is about to be stamped over its last twelve
     * bytes. Clamp that last record to room when its own name still fits there,
     * which is the format's way of making room for the tail; when the name
     * itself would be cut, refuse the write instead - a directory that loses a
     * name silently is worse than a failed call. */
    while (off + 8u <= room) {
      UINT32 rec = ext4_rd16(buf + off + 4);
      UINT32 nlen = buf[off + 6];
      UINT32 used;

      if (rec < 8u || (rec & 3u) != 0u ||
          (UINT64)off + rec > (UINT64)fs->block_size) {
        return -1;
      }
      if ((UINT64)off + rec <= (UINT64)room) {
        off += rec;
        continue;
      }
      used = (ext4_rd32(buf + off) == 0u) ? 0u : dir_rec_len(nlen);
      if ((UINT64)off + used > (UINT64)room) {
        kputs("[EXT4] directory entry runs into the checksum tail; "
              "write refused\n");
        return -1;
      }
      ext4_wr16(buf + off + 4, (UINT16)(room - off));
      off = room;
      break;
    }

    memset(buf + room, 0, EXT4_DIR_TAIL_SIZE);
    ext4_wr16(buf + room + 4u, (UINT16)EXT4_DIR_TAIL_SIZE);
    buf[room + 7u] = 0xDEu; /* EXT4_FT_DIR_CSUM */
    ext4_wr32(io, dir_ino);
    ext4_wr32(gen, dir->gen);
    c = ext4_crc32c(fs->csum_seed, io, 4u);
    c = ext4_crc32c(c, gen, 4u);
    c = ext4_crc32c(c, buf, room);
    ext4_wr32(buf + room + 8u, c);
  }
  return ext4_blk_write(fs, phys, buf);
}

/* ---- metadata_csum: is this directory block whole? ---------------------
 *
 * dir_write() stamps every directory block with a 12-byte tail: the crc32c of
 * the inode number, the generation and the block's own bytes. The tail is
 * there for a failure a memory image can never show. A power cut in the middle
 * of a multi-sector write leaves the first sectors new and the last ones old,
 * and the record chain laid over that mixture is whatever the two halves
 * happen to say - a name whose bytes stop halfway into the previous name, a
 * rec_len that has nothing to do with its neighbours. The reader trusted all
 * of it, so the half name came back as a real file and a name that was really
 * there could fall out of the listing.
 *
 * A block whose tail does not verify is not read as an entry list. The caller
 * reports the directory as damaged: the names in that block are unknown, and
 * claiming they are absent is as wrong as inventing them.
 */
static int dir_block_whole(const ext4_fs_t *fs, UINT32 dir_ino, UINT32 gen,
                           const UINT8 *buf) {
  UINT32 room;
  UINT32 c;
  UINT32 i;
  UINT8  io[4];
  UINT8  g[4];

  if (fs->metadata_csum == 0u) {
    return 1; /* an ext2/ext3 volume carries no tails to check */
  }
  room = dir_room(fs);
  /* A tail of twelve zero bytes is not a tail: the block has never been
   * written since the feature was turned on (a volume formatted before the
   * bit was set, or a block mkfs left empty). There is nothing to verify, and
   * refusing would make such a volume unreadable; the next dir_write() stamps
   * it. What this check is for - a block whose front half is new and whose
   * tail is the previous version - always leaves the old tail's 0xDE type
   * byte in place. */
  for (i = 0u; i < EXT4_DIR_TAIL_SIZE; i++) {
    if (buf[room + i] != 0u) {
      break;
    }
  }
  if (i == EXT4_DIR_TAIL_SIZE) {
    return 1;
  }
  if (buf[room + 7u] != 0xDEu ||
      ext4_rd16(buf + room + 4u) != (UINT16)EXT4_DIR_TAIL_SIZE) {
    return 0;
  }
  ext4_wr32(io, dir_ino);
  ext4_wr32(g, gen);
  c = ext4_crc32c(fs->csum_seed, io, 4u);
  c = ext4_crc32c(c, g, 4u);
  c = ext4_crc32c(c, buf, room);
  return c == ext4_rd32(buf + room + 8u);
}

/* Per-entry callback. Returns 1 to stop the walk early. */
typedef int (*ext4_dirent_fn)(void *arg, UINT32 ino, const char *name,
                              UINT8 type);

/* ---- name helpers ------------------------------------------------------ */

static UINT32 dir_name_len(const char *s) {
  UINT32 n = 0;

  if (s == NULL) {
    return 0;
  }
  while (s[n] != '\0' && n < EXT4_NAME_MAX) {
    n++;
  }
  return n;
}

/* Length of a *caller's* name, or EXT4_NAME_MAX + 1 once it is too long to be
 * a directory entry.
 *
 * dir_name_len() stops counting at the limit, which is right for a name being
 * read off the medium (its length field is one byte) and wrong for one being
 * handed in: `namelen > EXT4_NAME_MAX` could never be true, so a 300-character
 * name was accepted, written with its length clamped to 255 and silently cut
 * short. The name on the volume was then not the name the caller asked for -
 * two long names sharing their first 255 bytes collided on one entry, and a
 * lookup by the real name could not find what the create had just reported as
 * created. */
static UINT32 dir_name_len_exact(const char *s) {
  UINT32 n = 0;

  if (s == NULL) {
    return 0;
  }
  while (s[n] != '\0' && n <= EXT4_NAME_MAX) {
    n++;
  }
  return n;
}

static int dir_name_eq(const char *a, const char *b) {
  UINT32 i = 0;

  if (a == NULL || b == NULL) {
    return 0;
  }
  while (a[i] != '\0' && b[i] != '\0') {
    if (a[i] != b[i]) {
      return 0;
    }
    i++;
  }
  return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

/* ---- reading one directory block -------------------------------------- */

static void dir_block_entries(ext4_fs_t *fs, UINT32 dir_ino, UINT32 gen,
                              const UINT8 *buf, ext4_dirent_fn cb, void *arg,
                              int *stop, int *bad) {
  UINT32 off = 0;
  UINT32 bs = fs->block_size;

  if (!dir_block_whole(fs, dir_ino, gen, buf)) {
    *bad = 1;
    return;
  }
  while (off + 8u <= bs && !*stop) {
    UINT32 inode = ext4_rd32(buf + off + 0);
    UINT32 rec_len = ext4_rd16(buf + off + 4);
    UINT8  name_len = buf[off + 6];
    UINT8  type = buf[off + 7];
    char   name[EXT4_NAME_MAX + 1u];
    UINT32 i;

    if (!dir_rec_ok(off, rec_len, name_len, bs)) {
      /* The block is not a record chain: its rec_len and its name lengths
       * disagree. Every name after this point is unknown, and inventing the
       * ones the bytes happen to spell is exactly what the checksum check
       * refuses to do for a torn block. */
      *bad = 2;
      return;
    }
    if (inode != 0u) {
      for (i = 0; i < name_len && i < EXT4_NAME_MAX; i++) {
        name[i] = (char)buf[off + 8u + i];
      }
      name[name_len] = '\0';
      if (cb(arg, inode, name, type) != 0) {
        *stop = 1;
      }
    }
    off += rec_len;
  }
}

/* ---- the htree index --------------------------------------------------- */

/* Walk the dx index whose root is `lblk`, descending `levels` more index
 * levels. Leaf blocks are handed to dir_block_entries. */
static void dir_dx_walk(ext4_fs_t *fs, const ext4_inode_t *dir, UINT32 dir_ino,
                        UINT32 lblk, UINT8 levels, ext4_dirent_fn cb,
                        void *arg, int *stop, int *bad) {
  UINT64 phys = 0;
  UINT32 h;
  UINT32 count;
  UINT32 base;
  UINT32 i;

  if (*stop) {
    return;
  }
  if (ext4_map_block(fs, dir_ino, dir, lblk, &phys) != 1) {
    return; /* hole or error: skip */
  }
  if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
    return;
  }
  if (levels == 0u) {
    dir_block_entries(fs, dir_ino, dir->gen, g_dirblk, cb, arg, stop, bad);
    return;
  }
  /* An index node: the countlimit overlays the first dx_entry. The root
   * sits at offset 32 (after "." / ".." and the dx_root_info); every other
   * node is a single 8-byte fake dirent followed by the entries. */
  base = (lblk == 0u) ? 32u : 8u;
  h = ext4_rd32(g_dirblk + base);
  count = (h >> 16) & 0xFFFFu;
  if (count == 0u || count > fs->block_size / 8u) {
    return; /* implausible index: bail */
  }
  for (i = 1; i < count && !*stop; i++) {
    UINT32 child;

    /* Descending reuses g_dirblk for the child's block, which used to
     * destroy this node's remaining entries: every child after the first
     * was read out of whatever leaf the previous recursion had left behind,
     * so a directory with two or more leaves lost all but one of them. Read
     * the node back before each entry. */
    if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
      return;
    }
    child = ext4_rd32(g_dirblk + base + (UINT32)(8u * i) + 4u);
    if (child == 0u) {
      continue;
    }
    dir_dx_walk(fs, dir, dir_ino, child, (UINT8)(levels - 1u), cb, arg, stop,
                bad);
  }
}

/* Iterate every real entry of `dir_ino`, linear or htree. */
static int dir_each_entry(ext4_fs_t *fs, UINT32 dir_ino, ext4_dirent_fn cb,
                          void *arg) {
  ext4_inode_t dir;
  int          stop = 0;
  int          bad = 0;
  UINT64       size;
  UINT32       nblocks;
  UINT32       lblk;

  if (ext4_inode_read(fs, dir_ino, &dir) != 0) {
    return -1;
  }
  size = dir.size;
  nblocks = (UINT32)((size + fs->block_size - 1u) / fs->block_size);
  if (nblocks == 0u) {
    return 0;
  }
  if ((dir.flags & EXT4_INDEX_FL) != 0u) {
    UINT64 phys = 0;
    UINT8  levels;

    if (ext4_map_block(fs, dir_ino, &dir, 0, &phys) != 1) {
      return -1;
    }
    if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
      return -1;
    }
    levels = g_dirblk[30]; /* dx_root_info.indirect_levels at offset 30 */
    dir_dx_walk(fs, &dir, dir_ino, 0, (UINT8)(levels + 1u), cb, arg, &stop,
                &bad);
    if (bad != 0) {
      kputs(bad == 2
                ? "[EXT4] directory record chain is broken; listing refused\n"
                : "[EXT4] directory block checksum mismatch; listing refused\n");
      return -1;
    }
    return 0;
  }
  for (lblk = 0; lblk < nblocks && !stop; lblk++) {
    UINT64 phys = 0;

    if (ext4_map_block(fs, dir_ino, &dir, lblk, &phys) != 1) {
      continue;
    }
    if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
      return -1;
    }
    dir_block_entries(fs, dir_ino, dir.gen, g_dirblk, cb, arg, &stop, &bad);
  }
  if (bad != 0) {
    kputs(bad == 2
              ? "[EXT4] directory record chain is broken; listing refused\n"
              : "[EXT4] directory block checksum mismatch; listing refused\n");
    return -1;
  }
  return 0;
}

/* ---- lookup ------------------------------------------------------------ */

typedef struct {
  const char *name;
  UINT32      found;
} lookup_ctx_t;

static int dir_lookup_cb(void *arg, UINT32 ino, const char *name, UINT8 type) {
  lookup_ctx_t *c = (lookup_ctx_t *)arg;

  (void)type;
  if (dir_name_eq(name, c->name)) {
    c->found = ino;
    return 1;
  }
  return 0;
}

UINT32 ext4_lookup(ext4_fs_t *fs, UINT32 dir_ino, const char *name) {
  lookup_ctx_t ctx;

  ctx.name = name;
  ctx.found = 0;
  if (fs == NULL || name == NULL) {
    return 0;
  }
  if (dir_each_entry(fs, dir_ino, dir_lookup_cb, &ctx) != 0) {
    return 0;
  }
  return ctx.found;
}

/* ---- readdir ----------------------------------------------------------- */

typedef struct {
  void (*cb)(void *arg, UINT32 ino, const char *name);
  void *arg;
} readdir_ctx_t;

static int dir_readdir_cb(void *arg, UINT32 ino, const char *name,
                          UINT8 type) {
  readdir_ctx_t *c = (readdir_ctx_t *)arg;

  (void)type;
  c->cb(c->arg, ino, name);
  return 0;
}

int ext4_readdir(ext4_fs_t *fs, UINT32 dir_ino,
                 void (*cb)(void *arg, UINT32 ino, const char *name),
                 void *arg) {
  readdir_ctx_t ctx;

  if (fs == NULL || cb == NULL) {
    return -1;
  }
  ctx.cb = cb;
  ctx.arg = arg;
  return dir_each_entry(fs, dir_ino, dir_readdir_cb, &ctx);
}

/* ---- writing: add / remove a directory entry --------------------------- */

/* Convert an indexed (htree) directory back to a linear one.
 *
 * Both write paths scan blocks front to back, and an indexed directory has
 * its entries in leaf blocks that the linear scan only reaches by accident:
 * the leaves sit at logical blocks 1..n-1 in hash order, which is harmless,
 * but at depth 1 and deeper the dx_node blocks sit among them and are not
 * record chains at all. Before this, every insert into a directory Linux had
 * grown past one block just failed.
 *
 * Depth 0 needs no data movement. Block 0 already looks like an empty linear
 * first block - "." with rec_len 12, then ".." whose rec_len covers the rest
 * of the block - and the dx_root_info plus the index entries live inside
 * that ".." slack, which a linear scan skips over. So the conversion is
 * exactly "clear EXT4_INDEX_FL": the leaves are plain record chains, and a
 * linear scan returns the same entries the tree walk did, only in block
 * order instead of hash order, which lookup, readdir and unlink do not care
 * about. Linux or e2fsck will build a fresh index when it wants one.
 *
 * The guards below make sure the block really is the shape described above;
 * anything else (depth >= 1, a block that is not a dx_root) keeps failing
 * loudly instead of being half converted. */
static int dir_deindex(ext4_fs_t *fs, ext4_inode_t *dir, UINT32 dir_ino) {
  UINT64 phys = 0;
  UINT32 bs = fs->block_size;

  if (dir->size < (UINT64)bs * 2u) {
    return -1; /* only the root block: nothing to linearise */
  }
  if (ext4_map_block(fs, dir_ino, dir, 0, &phys) != 1) {
    return -1;
  }
  if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
    return -1;
  }
  /* dx_root_info at offset 24: reserved_zero, hash_version, info_length,
   * indirect_levels, unused_flags. Only a one-level tree is converted. */
  if (g_dirblk[30] != 0u) {
    return -1;
  }
  /* "." at 0, ".." at 12. The index hides behind the ".." record length,
   * which therefore already covers the rest of the block; a linear empty
   * directory looks exactly the same, which is why nothing has to move. */
  if (ext4_rd32(g_dirblk + 0) == 0u || ext4_rd16(g_dirblk + 4) != 12u ||
      g_dirblk[6] != 1u || g_dirblk[8] != '.' ||
      ext4_rd32(g_dirblk + 12) == 0u ||
      ext4_rd16(g_dirblk + 16) != (UINT16)(bs - 12u) ||
      g_dirblk[18] != 2u || g_dirblk[20] != '.' || g_dirblk[21] != '.') {
    return -1;
  }
  dir->flags &= ~EXT4_INDEX_FL;
  if (ext4_inode_write(fs, dir_ino, dir) != 0) {
    return -1;
  }
  kputs("[EXT4] dir ");
  kputs_dec(dir_ino);
  kputs(" index -> linear\n");
  return 0;
}

/* Clear the index flag of an indexed directory so the linear write path can
 * work on it, or fail when the directory is not convertible. */
static int dir_make_writable(ext4_fs_t *fs, ext4_inode_t *dir,
                             UINT32 dir_ino) {
  if ((dir->flags & EXT4_INDEX_FL) == 0u) {
    return 0;
  }
  return dir_deindex(fs, dir, dir_ino);
}

/* ---- rolling back a directory growth whose inode write fails ------------
 * dir_add_entry() appends a fresh block to a directory and only then writes
 * the inode that grows i_size and i_blocks over it. Along the way the block
 * is already named by the map on the medium: ext4_add_extent() inserts it
 * into a leaf block rewritten in place (or promotes/splits into a fresh leaf
 * block), and blockmap_link() fills in pointer blocks. When the inode write is
 * the one that fails the caller gets -1 while the bitmap still has the new
 * block (and any fresh leaf) charged and the tree on the medium names it - on
 * an 8 MiB system volume those blocks are gone for good. */
static UINT64 dir_idx_block(const UINT8 *e) {
  return ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
}

/* The leaf block ext4_add_extent() will rewrite in place for `lblk`, when the
 * inode's tree is depth 1 or 2. Uses g_dirblk as scratch for the middle index
 * node, so call only once its contents are no longer needed. Returns 0 and
 * fills *leaf, or -1 when no leaf block is touched (depth 0 in the inode, a
 * block map, a depth ext4_add_extent() refuses). */
static int dir_extent_leaf_block(ext4_fs_t *fs, const ext4_inode_t *in,
                                 UINT32 lblk, UINT64 *leaf) {
  const UINT8 *node = in->i_block;
  UINT32 depth, entries, i, chosen = 0u;
  int    found = 0;
  UINT64 child;

  if (ext4_rd16(node) != EXT4_EXTENT_MAGIC) {
    return -1;
  }
  depth = ext4_rd16(node + 6);
  if (depth == 0u || depth > 2u) {
    return -1;
  }
  entries = ext4_rd16(node + 2);
  for (i = 0u; i < entries; i++) {
    if (ext4_rd32(node + 12u + i * 12u) <= lblk) {
      chosen = i;
      found = 1;
    }
  }
  if (found == 0) {
    return -1;
  }
  child = dir_idx_block(node + 12u + chosen * 12u);
  if (depth == 1u) {
    *leaf = child;
    return 0;
  }
  if (ext4_blk_read(fs, child, g_dirblk) != 0) {
    return -1;
  }
  if (ext4_rd16(g_dirblk) != EXT4_EXTENT_MAGIC ||
      ext4_rd16(g_dirblk + 6) != 1u) {
    return -1;
  }
  entries = ext4_rd16(g_dirblk + 2);
  found = 0;
  for (i = 0u; i < entries; i++) {
    if (ext4_rd32(g_dirblk + 12u + i * 12u) <= lblk) {
      chosen = i;
      found = 1;
    }
  }
  if (found == 0 || chosen >= entries) {
    return -1;
  }
  *leaf = dir_idx_block(g_dirblk + 12u + chosen * 12u);
  return 0;
}

/* Undo the extent-tree half of a directory growth whose inode write failed.
 * `old` is the inode as the medium still holds it, `now` the in-memory copy
 * ext4_add_extent() filled in. A leaf rewritten in place goes back to the
 * snapshot; a fresh leaf (depth-0 promotion, or a split) hangs only off the
 * unwritten inode root and goes back to the bitmap, followed by `newblk` once
 * the medium no longer names it. */
static void dir_grow_undo_extent(ext4_fs_t *fs, const ext4_inode_t *old,
                                 const ext4_inode_t *now, UINT64 newblk,
                                 int snap_ok, UINT64 snap_leaf) {
  UINT32 old_depth = ext4_rd16(old->i_block + 6);
  UINT32 now_depth = ext4_rd16(now->i_block + 6);
  int    restored = 1;
  int    have_extra = 0;
  UINT64 extra = 0;

  if (old_depth >= 1u) {
    if (snap_ok == 0 || ext4_blk_write(fs, snap_leaf, g_dir_snap) != 0) {
      kputs("[EXT4] dir grow rollback: extent leaf restore failed\n");
      restored = 0;
    }
    if (old_depth == 1u && now_depth == 1u) {
      UINT32 oe = ext4_rd16(old->i_block + 2);
      UINT32 ne = ext4_rd16(now->i_block + 2);
      UINT32 i, j;

      for (i = 0u; i < ne && have_extra == 0; i++) {
        UINT64 c = dir_idx_block(now->i_block + 12u + i * 12u);
        int    seen = 0;

        if (c == 0u || c == newblk) {
          continue;
        }
        for (j = 0u; j < oe; j++) {
          if (c == dir_idx_block(old->i_block + 12u + j * 12u)) {
            seen = 1;
            break;
          }
        }
        if (seen == 0) {
          extra = c;
          have_extra = 1;
        }
      }
    }
  } else if (now_depth == 1u) {
    extra = dir_idx_block(now->i_block + 12u);
    have_extra = 1;
  }
  if (have_extra != 0 && extra != 0u && extra != newblk) {
    (void)ext4_free_block(fs, extra);
  }
  if (restored != 0) {
    (void)ext4_free_block(fs, newblk);
  }
}

/* Add name->ino (file type `type`) to directory `dir_ino`. Allocates a new
 * directory block when the existing ones are full. */
static int dir_add_entry(ext4_fs_t *fs, UINT32 dir_ino, const char *name,
                         UINT32 ino, UINT8 type) {
  ext4_inode_t dir;
  UINT64       size;
  UINT32       nblocks;
  UINT32       lblk;
  UINT32       namelen;
  UINT32       needed;

  if (ext4_inode_read(fs, dir_ino, &dir) != 0) {
    return -1;
  }
  if (dir_make_writable(fs, &dir, dir_ino) != 0) {
    return -1;
  }
  namelen = dir_name_len_exact(name);
  if (namelen == 0u || namelen > EXT4_NAME_MAX) {
    kputs("[EXT4] name is empty or longer than EXT4_NAME_MAX; refused\n");
    return -1;
  }
  needed = dir_rec_len(namelen);
  size = dir.size;
  nblocks = (UINT32)((size + fs->block_size - 1u) / fs->block_size);
  if (nblocks == 0u) {
    nblocks = 1u;
  }

  /* Look for slack inside an existing block. */
  for (lblk = 0; lblk < nblocks; lblk++) {
    UINT64 phys = 0;
    UINT32 off = 0;

    if (ext4_map_block(fs, dir_ino, &dir, lblk, &phys) != 1) {
      continue;
    }
    if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
      return -1;
    }
    /* The block is about to be edited and re-stamped. Doing that on top of a
     * torn block would make its garbage entries permanent by giving them a
     * checksum that says they are fine. */
    if (!dir_block_whole(fs, dir_ino, dir.gen, g_dirblk)) {
      kputs("[EXT4] directory block checksum mismatch; create refused\n");
      return -1;
    }
    while (off + 8u <= dir_room(fs)) {
      UINT32 rec = ext4_rd16(g_dirblk + off + 4);
      UINT32 inode_hdr = ext4_rd32(g_dirblk + off);
      UINT8  nlen = g_dirblk[off + 6];
      UINT32 used;
      UINT32 slack;

      /* Geometry before arithmetic: `used` is derived from nlen and then
       * subtracted from rec, so a name longer than the record it sits in turns
       * the slack into a huge number and the insert lands outside g_dirblk.
       * See dir_rec_ok(). A chain that does not add up is refused whole: the
       * entry the new name would be written next to is unknown. */
      if (!dir_rec_ok(off, rec, nlen, fs->block_size)) {
        kputs("[EXT4] directory record chain is broken; create refused\n");
        return -1;
      }
      /* A deleted record (inode 0) owns its whole rec_len: the name length it
       * still carries is stale, and charging the record for the old name left
       * the slot unusable. Directories therefore grew a block every time a
       * deleted name was re-created under a longer one. */
      used = (inode_hdr == 0u) ? 0u : dir_rec_len((UINT32)nlen);
      slack = rec - used;
      if (slack >= needed) {
        UINT32 noff = off + used;
        UINT32 end = off + rec;
        UINT32 room = dir_room(fs);

        /* The checksum tail owns the last twelve bytes, so an entry may not
         * reach into them. A record chain written before metadata_csum was
         * turned on (what `tune2fs -O metadata_csum` leaves behind) still ends
         * at block_size, and its last record's slack then covers the tail
         * region. Handing that slack to the new entry is how a create used to
         * succeed and still lose the file: the entry's rec_len said the block's
         * end, dir_write() stamped the tail over the bytes, and a name laid out
         * across block_size - 12 came back cut in half - not listed, no error.
         * The split therefore stops at room, and when the new entry does not fit
         * in what is left the loop falls through to a fresh block. */
        if (end > room) {
          end = room;
        }
        if (end >= noff + needed) {
          UINT32 span = end - noff;

          ext4_wr16(g_dirblk + off + 4, (UINT16)used);
          ext4_wr32(g_dirblk + noff + 0, ino);
          ext4_wr16(g_dirblk + noff + 4, (UINT16)span);
          g_dirblk[noff + 6] = (UINT8)namelen;
          g_dirblk[noff + 7] = type;
          memcpy(g_dirblk + noff + 8u, name, namelen);
          /* The record's own slack may hold bytes of whatever was there
           * before; clearing it keeps stale names out of the listing. */
          if (span > needed) {
            memset(g_dirblk + noff + needed, 0, span - needed);
          }
          if (dir_write(fs, &dir, dir_ino, phys, g_dirblk) != 0) {
            return -1;
          }
          return 0;
        }
      }
      off += rec;
    }
  }

  /* No room: append a fresh block holding one empty record, then the new
   * entry. */
  {
    UINT64 newblk = 0;
    UINT32 rec = dir_room(fs);
    UINT32 used = needed;
    UINT32 noff = 0;
    ext4_inode_t old_dir;
    int    is_extent;
    int    snap_ok = 0;
    UINT64 snap_leaf = 0;

    if (ext4_alloc_block(fs, &newblk) != 0) {
      return -1;
    }
    memset(g_dirblk, 0, fs->block_size);
    ext4_wr32(g_dirblk + used + 0, 0);                 /* empty tail */
    ext4_wr16(g_dirblk + used + 4, (UINT16)(rec - used));
    ext4_wr32(g_dirblk + noff + 0, ino);              /* new entry */
    ext4_wr16(g_dirblk + noff + 4, (UINT16)used);
    g_dirblk[noff + 6] = (UINT8)namelen;
    g_dirblk[noff + 7] = type;
    memcpy(g_dirblk + noff + 8u, name, namelen);
    if (dir_write(fs, &dir, dir_ino, newblk, g_dirblk) != 0) {
      (void)ext4_free_block(fs, newblk);
      return -1;
    }
    old_dir = dir;
    is_extent = (ext4_rd16(dir.i_block) == EXT4_EXTENT_MAGIC) ? 1 : 0;
    if (is_extent != 0) {
      /* Snapshot the leaf block ext4_add_extent() is about to rewrite, so a
       * failed inode write below can put the tree back the way the inode on
       * the medium still describes it. */
      if (dir_extent_leaf_block(fs, &dir, nblocks, &snap_leaf) == 0 &&
          ext4_blk_read(fs, snap_leaf, g_dir_snap) == 0) {
        snap_ok = 1;
      }
      if (ext4_add_extent(fs, dir_ino, &dir, nblocks, 1, newblk) != 0) {
        (void)ext4_free_block(fs, newblk);
        return -1;
      }
      /* The new block belongs to the directory inode, and i_blocks is what says
       * so: growing only i_size left every multi-block directory reporting one
       * block less than it owned, which e2fsck corrects as "i_blocks is N,
       * should be M". */
      dir.blocks += fs->block_size / 512u;
    } else {
      /* A classic block map (an ext2/ext3 volume, or a directory moved here
       * from one) grows through its direct slots and indirect trees. Calling
       * ext4_add_extent() on it wrote an extent header over those slots, and
       * every entry the directory already held - "." and ".." included - went
       * with them. blockmap_link() counts the block itself. */
      (void)ext4_blockmap_link_snap(fs, &dir, nblocks);
      {
        int lrc = blockmap_link(fs, &dir, nblocks, newblk);

        if (lrc != 0) {
          /* -2: a pointer slot still names newblk (its clear write failed),
           * so releasing the block would leave the live map pointing at a
           * free block; keep it allocated and report the failure. */
          if (lrc == -2) {
            kputs("[EXT4] dir grow: pointer slot rollback incomplete; block kept\n");
          } else {
            (void)ext4_free_block(fs, newblk);
          }
          return -1;
        }
      }
    }
    dir.size = (UINT64)(nblocks + 1u) * fs->block_size;
    if (ext4_inode_write(fs, dir_ino, &dir) != 0) {
      /* The map on the medium already names newblk (a leaf rewritten in place,
       * a promoted/split leaf, or pointer blocks blockmap_link() filled in),
       * while the inode that publishes i_size and i_blocks never landed.
       * Put the map back and hand the block(s) back; returning -1 with the
       * bitmap charges left in place leaked a block per failed growth. */
      if (is_extent != 0) {
        dir_grow_undo_extent(fs, &old_dir, &dir, newblk, snap_ok, snap_leaf);
      } else {
        (void)ext4_blockmap_link_undo(fs, &dir, nblocks, newblk);
      }
      return -1;
    }
    return 0;
  }
}

UINT32 ext4_creat(ext4_fs_t *fs, UINT32 dir_ino, const char *name) {
  UINT32       ino = 0;
  ext4_inode_t in;

  if (fs == NULL || name == NULL) {
    return 0;
  }
  if (fs->read_only != 0u) {
    return 0; /* journal needs replay: see ext4_mount() */
  }
  /* Refuse an impossible name before an inode is taken: dir_add_entry() would
   * refuse it too, but by then a fresh inode has been allocated and freed and
   * a 300-character name looks like a disk fault instead of a bad argument. */
  if (dir_name_len_exact(name) == 0u ||
      dir_name_len_exact(name) > EXT4_NAME_MAX) {
    kputs("[EXT4] name is empty or longer than EXT4_NAME_MAX; create refused\n");
    return 0;
  }
  if (ext4_alloc_inode(fs, &ino) != 0) {
    return 0;
  }
  memset(&in, 0, sizeof(in));
  in.mode = 0x81A4u; /* S_IFREG | 0644 */
  in.links = 1;
  in.size = 0;
  in.extra_isize = 32;
  /* A new inode starts with all three times at "now". Without this every file
   * this driver created carried i_atime/i_ctime/i_mtime = 0 on the medium, so
   * any other OS that mounted the volume dated it 1970-01-01 - and a tar, make
   * or rsync run against that volume saw every file as older than everything. */
  in.atime = ext4_now();
  in.ctime = in.atime;
  in.mtime = in.atime;
  /* i_crtime is the birth time: set once here, and no later path (write,
   * truncate, rename, link) touches it, so another OS reading the volume sees
   * when the file was made instead of "birth time unavailable". */
  in.crtime = in.atime;
  in.dtime = 0;
  /* Only a volume that has the extents feature may hold an extent tree: on an
   * ext2/ext3 volume the inode is a classic block map and starts with no
   * pointers at all, and an extent header written there is an inode the rest of
   * the world calls corrupt. */
  if (ext4_extents_on(fs) != 0) {
    in.flags = EXT4_INODE_FLAG_EXTENTS;
    /* Start with an empty extent tree so a hole maps cleanly on the first
     * write instead of being treated as a corrupt inode. */
    ext4_wr16(in.i_block + 0, EXT4_EXTENT_MAGIC);
    ext4_wr16(in.i_block + 2, 0); /* zero extents */
    ext4_wr16(in.i_block + 4, 4); /* room for four */
    ext4_wr16(in.i_block + 6, 0); /* depth: a leaf */
  }
  if (ext4_inode_write(fs, ino, &in) != 0) {
    (void)ext4_free_inode(fs, ino);
    return 0;
  }
  if (dir_add_entry(fs, dir_ino, name, ino, EXT4_FT_REG_FILE) != 0) {
    (void)ext4_free_inode(fs, ino);
    return 0;
  }
  return ino;
}

int ext4_symlink(ext4_fs_t *fs, UINT32 dir_ino, const char *name,
                 const char *target) {
  UINT32       ino = 0;
  UINT64       blk = 0;
  UINTN        tlen = 0;
  ext4_inode_t in;
  UINT8        eb[60];

  if (fs == NULL || name == NULL || target == NULL || target[0] == '\0') {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1;
  }
  if (dir_name_len_exact(name) == 0u ||
      dir_name_len_exact(name) > EXT4_NAME_MAX) {
    return -1;
  }
  /* One live record per name: refusing before allocating an inode keeps a
   * duplicate symlink from leaving an orphan record or a second name. */
  if (ext4_lookup(fs, dir_ino, name) != 0u) {
    return -1;
  }
  while (target[tlen] != '\0') {
    if (tlen >= 255u) {
      return -1;
    }
    tlen++;
  }
  if (ext4_alloc_inode(fs, &ino) != 0) {
    return -1;
  }
  memset(&in, 0, sizeof(in));
  in.mode = 0xA1FFu; /* S_IFLNK | 0777 */
  in.links = 1;
  in.size = 0;
  in.extra_isize = 32;
  in.atime = ext4_now();
  in.ctime = in.atime;
  in.mtime = in.atime;
  in.crtime = in.atime;
  in.dtime = 0;

  if (tlen <= 60u) {
    /* ext4 fast symlink: the target is stored inline in i_block and the
     * inode uses zero data blocks. */
    in.size = tlen;
    in.blocks = 0;
    memcpy(in.i_block, target, tlen);
    if (ext4_inode_write(fs, ino, &in) != 0) {
      (void)ext4_free_inode(fs, ino);
      return -1;
    }
  } else {
    /* Slow symlink: the target lives in one allocated data block. Build the
     * mapping inline (one extent, or the classic first direct pointer) and
     * write it through the block layer, so dir.c does not depend on
     * ext4_write() and the small standalone directory test harnesses still
     * link against this file alone. */
    if (ext4_alloc_block(fs, &blk) != 0) {
      (void)ext4_free_inode(fs, ino);
      return -1;
    }
    if ((blk >> 32) != 0u && ext4_extents_on(fs) == 0) {
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return -1;
    }
    memset(g_dirblk, 0, fs->block_size);
    memcpy(g_dirblk, target, tlen);
    if (ext4_blk_write(fs, blk, g_dirblk) != 0) {
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return -1;
    }
    in.size = (UINT64)tlen;
    in.blocks = fs->block_size / 512u;
    if (ext4_extents_on(fs) != 0) {
      in.flags = EXT4_INODE_FLAG_EXTENTS;
      memset(eb, 0, sizeof(eb));
      ext4_wr16(eb + 0, EXT4_EXTENT_MAGIC);
      ext4_wr16(eb + 2, 1);   /* one extent */
      ext4_wr16(eb + 4, 4);   /* room for four */
      ext4_wr16(eb + 6, 0);   /* depth: a leaf */
      ext4_wr32(eb + 12, 0);  /* first logical block */
      ext4_wr16(eb + 16, 1);  /* length 1 */
      ext4_wr16(eb + 18, (UINT16)(blk >> 32));
      ext4_wr32(eb + 20, (UINT32)(blk & 0xFFFFFFFFu));
      memcpy(in.i_block, eb, sizeof(in.i_block));
    } else {
      in.flags = 0u;
      ext4_wr32(in.i_block, (UINT32)blk);
    }
    if (ext4_inode_write(fs, ino, &in) != 0) {
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return -1;
    }
  }
  if (dir_add_entry(fs, dir_ino, name, ino, EXT4_FT_SYMLINK) != 0) {
    (void)ext4_inode_truncate(fs, ino);
    (void)ext4_free_inode(fs, ino);
    return -1;
  }
  return 0;
}

UINT32 ext4_mkdir(ext4_fs_t *fs, UINT32 dir_ino, const char *name) {  UINT32       ino = 0;
  UINT64       blk = 0;
  ext4_inode_t in;
  UINT8        eb[60];

  if (fs == NULL || name == NULL) {
    return 0;
  }
  if (fs->read_only != 0u) {
    return 0; /* journal needs replay: see ext4_mount() */
  }
  if (dir_name_len_exact(name) == 0u ||
      dir_name_len_exact(name) > EXT4_NAME_MAX) {
    kputs("[EXT4] name is empty or longer than EXT4_NAME_MAX; mkdir refused\n");
    return 0;
  }
  if (ext4_alloc_inode(fs, &ino) != 0) {
    return 0;
  }
  if (ext4_alloc_block(fs, &blk) != 0) {
    (void)ext4_free_inode(fs, ino);
    return 0;
  }
  memset(g_dirblk, 0, fs->block_size);
  ext4_wr32(g_dirblk + 0, ino);                       /* "." -> self */
  ext4_wr16(g_dirblk + 4, 12);
  g_dirblk[6] = 1;
  g_dirblk[7] = EXT4_FT_DIR;
  g_dirblk[8] = '.';
  ext4_wr32(g_dirblk + 12, dir_ino);                 /* ".." -> parent */
  ext4_wr16(g_dirblk + 16, (UINT16)(dir_room(fs) - 12u));
  g_dirblk[18] = 2;
  g_dirblk[19] = EXT4_FT_DIR;
  g_dirblk[20] = '.';
  g_dirblk[21] = '.';
  {
    ext4_inode_t self;
    memset(&self, 0, sizeof(self));
    self.gen = 0u;
    if (dir_write(fs, &self, ino, blk, g_dirblk) != 0) {
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return 0;
    }
  }
  memset(&in, 0, sizeof(in));
  in.mode = 0x41EDu; /* S_IFDIR | 0755 */
  in.links = 2;
  in.size = fs->block_size;
  in.blocks = fs->block_size / 512u;
  /* A directory gets the same extra-field budget as a file: without
   * i_extra_isize the record says it has no extra fields, so i_crtime below
   * would be a value written into an area the record itself declares unused. */
  in.extra_isize = 32;
  in.atime = ext4_now();
  in.ctime = in.atime;
  in.mtime = in.atime;
  in.crtime = in.atime;
  in.dtime = 0;
  if (ext4_extents_on(fs) != 0) {
    in.flags = EXT4_INODE_FLAG_EXTENTS;
    memset(eb, 0, sizeof(eb));
    ext4_wr16(eb + 0, EXT4_EXTENT_MAGIC);
    ext4_wr16(eb + 2, 1);   /* one extent */
    ext4_wr16(eb + 4, 4);   /* room for four */
    ext4_wr16(eb + 6, 0);   /* depth: a leaf */
    ext4_wr32(eb + 12, 0);  /* first logical block */
    ext4_wr16(eb + 16, 1);  /* length 1 */
    ext4_wr16(eb + 18, (UINT16)(blk >> 32));
    ext4_wr32(eb + 20, (UINT32)(blk & 0xFFFFFFFFu));
    memcpy(in.i_block, eb, sizeof(in.i_block));
  } else {
    /* No extents feature: the first block is the first direct pointer. A block
     * number the 32-bit slot cannot hold is not addressable in a classic map. */
    if ((blk >> 32) != 0u) {
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return 0;
    }
    in.flags = 0u;
    ext4_wr32(in.i_block, (UINT32)blk);
  }
  if (ext4_inode_write(fs, ino, &in) != 0) {
    (void)ext4_free_block(fs, blk);
    (void)ext4_free_inode(fs, ino);
    return 0;
  }
  /* A subdirectory is one more name for the parent: the link count on the
   * parent inode and the group's directory counter both have to follow, or
   * every fsck reports the parent as over-linked. Claim both *before* the name
   * is published, and undo them when a later step fails: the write results
   * used to be cast to void and mkdir still returned a live directory whose
   * parent claimed two links, so e2fsck saw a ".." that no link count paid for.
   * Putting the name last also means a failed write leaves no name in the
   * parent pointing at an inode that is about to be freed. */
  {
    ext4_inode_t parent;
    UINT32       g = (ino - 1u) / fs->inodes_per_group;
    int          bumped_link = 0;
    int          bumped_group = 0;

    if (ext4_inode_read(fs, dir_ino, &parent) != 0 ||
        parent.links == 0xFFFFu) {
      kputs("[EXT4] mkdir: cannot claim the parent link count\n");
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return 0;
    }
    parent.links++;
    /* A subdirectory is a new name in the parent, so the parent's mtime and
     * ctime move with it. The inode is being rewritten for the link count
     * anyway, which is why this costs nothing extra. */
    ext4_stamp_modify(&parent);
    if (ext4_inode_write(fs, dir_ino, &parent) != 0) {
      kputs("[EXT4] mkdir: parent link count update failed\n");
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return 0;
    }
    bumped_link = 1;
    if (g < fs->group_count) {
      fs->groups[g].used_dirs++;
      if (ext4_group_update(fs, g) != 0) {
        fs->groups[g].used_dirs--;
        kputs("[EXT4] mkdir: group directory count update failed\n");
        parent.links--;
        (void)ext4_inode_write(fs, dir_ino, &parent);
        (void)ext4_free_block(fs, blk);
        (void)ext4_free_inode(fs, ino);
        return 0;
      }
      bumped_group = 1;
    }
    if (dir_add_entry(fs, dir_ino, name, ino, EXT4_FT_DIR) != 0) {
      if (bumped_group != 0) {
        fs->groups[g].used_dirs--;
        (void)ext4_group_update(fs, g);
      }
      if (bumped_link != 0) {
        parent.links--;
        (void)ext4_inode_write(fs, dir_ino, &parent);
      }
      (void)ext4_free_block(fs, blk);
      (void)ext4_free_inode(fs, ino);
      return 0;
    }
  }
  return ino;
}

/* A directory is empty when nothing but "." and ".." is in it. The VFS layer
 * checks this before it calls, but a back end that removes the name anyway
 * orphans the child and every block under it, so it checks for itself. */
typedef struct {
  UINT32 count;
} dir_empt_ctx_t;

static int dir_empt_cb(void *arg, UINT32 ino, const char *name, UINT8 type) {
  dir_empt_ctx_t *c = (dir_empt_ctx_t *)arg;

  (void)ino;
  (void)type;
  if (name == NULL) {
    return 0;
  }
  if (name[0] == '.' &&
      (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
    return 0;
  }
  c->count++;
  return 1;
}

static int dir_is_empty(ext4_fs_t *fs, UINT32 dir_ino, UINT32 *count) {
  dir_empt_ctx_t c;

  c.count = 0u;
  if (dir_each_entry(fs, dir_ino, dir_empt_cb, &c) != 0) {
    return -1;
  }
  *count = c.count;
  return 0;
}

/* Find one name inside `dir` and report where its record lives: the physical
 * block, the offset inside that block, and the inode it names. Returns 0 when
 * the name is there. Rename needs the location twice (before and after the new
 * name is inserted, because the insert may split the very record it sits in),
 * and unlink needs it once, so it lives here rather than in either caller. */
static int dir_find_entry(ext4_fs_t *fs, UINT32 dir_ino,
                          const ext4_inode_t *dir, const char *name,
                          UINT32 *ino_out, UINT64 *phys_out, UINT32 *off_out) {
  UINT32 size = (UINT32)dir->size;
  UINT32 nblocks = (size + fs->block_size - 1u) / fs->block_size;
  UINT32 lblk;

  for (lblk = 0; lblk < nblocks; lblk++) {
    UINT64 phys = 0;
    UINT32 off = 0;

    if (ext4_map_block(fs, dir_ino, dir, lblk, &phys) != 1) {
      continue;
    }
    if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
      return -1;
    }
    /* A record found in a torn block names an entry the medium does not
     * really hold, and unlinking it would free an inode number read out of
     * the mixture. Refuse the block the same way the listing does. */
    if (!dir_block_whole(fs, dir_ino, dir->gen, g_dirblk)) {
      kputs("[EXT4] directory block checksum mismatch; lookup refused\n");
      return -1;
    }
    while (off + 8u <= dir_room(fs)) {
      UINT32 inode = ext4_rd32(g_dirblk + off);
      UINT32 rec = ext4_rd16(g_dirblk + off + 4);
      UINT8  nlen = g_dirblk[off + 6];
      char   ename[EXT4_NAME_MAX + 1u];
      UINT32 i;

      if (!dir_rec_ok(off, rec, nlen, fs->block_size)) {
        kputs("[EXT4] directory record chain is broken; lookup refused\n");
        return -1;
      }
      if (inode != 0u) {
        for (i = 0; i < nlen && i < EXT4_NAME_MAX; i++) {
          ename[i] = (char)g_dirblk[off + 8u + i];
        }
        ename[nlen] = '\0';
        if (dir_name_eq(ename, name)) {
          *ino_out = inode;
          *phys_out = phys;
          *off_out = off;
          return 0;
        }
      }
      off += rec;
    }
  }
  return -1;
}

/* Mark one record dead and hand its space to the record in front of it. ext4
 * does the same thing on delete (ext4_generic_delete_entry() folds the dead
 * record into its predecessor). A deleted name keeps its own rec_len, so the
 * hole it leaves only takes a name that fits in exactly that much room: after
 * one create/delete round of 40-byte records, a name that needs 100 bytes found
 * nothing in six adjacent 40-byte holes and appended a fresh block, and every
 * later rewrite of the directory did the same. Folding one record into the
 * previous one is what lets a run of deleted names coalesce into a slot the new
 * name can use, and it is the difference between a directory that reuses its
 * blocks and one that only grows.
 *
 * The fold stops at dir_room(): the twelve bytes of the checksum tail are not
 * entry space, and a chain written before metadata_csum was enabled still ends
 * at block_size, so the sum of two rec_len values can reach past room.
 * dir_write() stamps the tail after this call, which would then cut the record
 * it just wrote and leave a chain the next read refuses. */
static int dir_drop_entry(ext4_fs_t *fs, const ext4_inode_t *dir,
                          UINT32 dir_ino, UINT64 phys, UINT32 off) {
  UINT32 room = dir_room(fs);
  UINT32 cur = 0u;
  UINT32 prev = 0u;
  int    have_prev = 0;

  if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
    return -1;
  }
  /* Refuse a torn block the same way lookup and create do: folding a name read
   * out of a mixture into a record that is then stamped would make the damage
   * permanent. */
  if (!dir_block_whole(fs, dir_ino, dir->gen, g_dirblk)) {
    kputs("[EXT4] directory block checksum mismatch; unlink refused\n");
    return -1;
  }
  while (cur + 8u <= room) {
    UINT32 rec = ext4_rd16(g_dirblk + cur + 4);

    if (rec < 8u || (rec & 3u) != 0u || cur + rec > fs->block_size) {
      kputs("[EXT4] directory record chain is broken; unlink refused\n");
      return -1;
    }
    if (cur + rec == off) {
      prev = cur;
      have_prev = 1;
      break;
    }
    cur += rec;
  }
  ext4_wr32(g_dirblk + off, 0u); /* mark deleted */
  if (have_prev != 0 && off > prev) {
    UINT32 recl = ext4_rd16(g_dirblk + off + 4);
    UINT32 end = off + recl;

    if (end > room) {
      end = room;
    }
    if (end >= prev + 12u) {
      ext4_wr16(g_dirblk + prev + 4, (UINT16)(end - prev));
    }
  }
  return dir_write(fs, dir, dir_ino, phys, g_dirblk);
}

/* The state ext4_inode_truncate() leaves on the medium once its inode clear
 * has landed: size, 512-byte block count and the whole i_block map zeroed. */
static int inode_cleared_after_truncate(const ext4_inode_t *in) {
  UINT32 i;

  if (in->size != 0u || in->blocks != 0u) {
    return 0;
  }
  /* An inode with the extents flag keeps a zero-entry header where the block
   * map would be; that header is "no blocks", not a leftover pointer. */
  if (ext4_rd16(in->i_block) == EXT4_EXTENT_MAGIC) {
    return ext4_rd16(in->i_block + 2) == 0u && ext4_rd16(in->i_block + 6) == 0u;
  }
  for (i = 0u; i < (UINT32)sizeof(in->i_block); i++) {
    if (in->i_block[i] != 0u) {
      return 0;
    }
  }
  return 1;
}

/* Is `name` a live entry in `dir_ino`? 1 yes, 0 no, -1 the directory could not
 * be read whole.
 *
 * dir_find_entry() answers -1 for both "not here" and "this block is torn",
 * which is all a lookup needs. A create path cannot work with that answer: it
 * appends a record, and appending over a name that is already there makes the
 * second name unreachable - the first record still owns the bytes, so the new
 * one is written into the block's slack and every later walk finds the old
 * inode. Hard links are the case that hits it: `ln a b` twice, or `ln a b`
 * after a read error, used to leave `b` pointing at nothing while a whole new
 * operand was consumed. */
static int dir_name_state(ext4_fs_t *fs, UINT32 dir_ino, const char *name) {
  ext4_inode_t dir;
  UINT32       size;
  UINT32       nblocks;
  UINT32       lblk;

  if (ext4_inode_read(fs, dir_ino, &dir) != 0) {
    return -1;
  }
  if ((dir.mode & 0xF000u) != 0x4000u) {
    return -1;
  }
  size = (UINT32)dir.size;
  nblocks = (size + fs->block_size - 1u) / fs->block_size;
  for (lblk = 0; lblk < nblocks; lblk++) {
    UINT64 phys = 0;
    UINT32 off = 0;

    if (ext4_map_block(fs, dir_ino, &dir, lblk, &phys) != 1) {
      continue; /* a hole holds no records */
    }
    if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
      return -1;
    }
    if (!dir_block_whole(fs, dir_ino, dir.gen, g_dirblk)) {
      kputs("[EXT4] directory block checksum mismatch; create refused\n");
      return -1;
    }
    while (off + 8u <= dir_room(fs)) {
      UINT32 inode = ext4_rd32(g_dirblk + off);
      UINT32 rec = ext4_rd16(g_dirblk + off + 4);
      UINT8  nlen = g_dirblk[off + 6];

      if (!dir_rec_ok(off, rec, nlen, fs->block_size)) {
        kputs("[EXT4] directory record chain is broken; create refused\n");
        return -1;
      }
      if (inode != 0u && (UINT32)nlen == dir_name_len(name)) {
        UINT32 i;
        int    same = 1;

        for (i = 0u; i < nlen; i++) {
          if ((char)g_dirblk[off + 8u + i] != name[i]) {
            same = 0;
            break;
          }
        }
        if (same != 0) {
          return 1;
        }
      }
      off += rec;
    }
  }
  return 0;
}

/* Give `ino` a second name, `name`, inside `dir_ino`. Returns 0 or -1.
 *
 * The volume could not do this at all before: the dispatch layer's link hook
 * was NULL for ext4, so VFS_RENAME_NOSYS went back to the shell and `ln`,
 * `cp -l` and every deduplicating updater failed on an ext4 volume while they
 * worked on NovusFS. The rules are the format's, not ours: a directory may
 * never be hard linked (that is how a tree becomes a cycle), a link count that
 * would leave 0xFFFF is refused (e2fsck reads it as an unlinked inode), and a
 * name that already exists is refused instead of being appended next to
 * itself.
 *
 * Order: the count is raised and written *before* the name is added. A failure
 * in between then costs an over-counted inode, which fsck repairs and which
 * can never free data early; the other order leaves a name pointing at an
 * inode whose count says "last link", so the next delete would truncate a file
 * another name still reaches. */
int ext4_link(ext4_fs_t *fs, UINT32 ino, UINT32 dir_ino, const char *name) {
  ext4_inode_t src;
  ext4_inode_t dir;
  UINT8        ftype;
  UINT32       state;

  if (fs == NULL || name == NULL) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  if (dir_name_len_exact(name) == 0u ||
      dir_name_len_exact(name) > EXT4_NAME_MAX) {
    return -1;
  }
  if (dir_name_eq(name, ".") || dir_name_eq(name, "..")) {
    kputs("[EXT4] link: refusing to create . or ..\n");
    return -1;
  }
  if (ext4_inode_read(fs, dir_ino, &dir) != 0 ||
      (dir.mode & 0xF000u) != 0x4000u) {
    return -1;
  }
  if (ext4_inode_read(fs, ino, &src) != 0) {
    return -1;
  }
  if ((src.mode & 0xF000u) == 0x4000u) {
    kputs("[EXT4] link: hard linking a directory is not allowed\n");
    return -1;
  }
  if (src.links == 0u || src.links == 0xFFFFu) {
    kputs("[EXT4] link: link count cannot be raised any further\n");
    return -1;
  }
  state = (UINT32)dir_name_state(fs, dir_ino, name);
  if (state == 1u) {
    kputs("[EXT4] link: that name already exists\n");
    return -1;
  }
  if (state != 0u) {
    return -1; /* the directory could not be read, so "the name is free" is unknown */
  }
  ftype = ((src.mode & 0xF000u) == 0xA000u) ? EXT4_FT_SYMLINK : EXT4_FT_REG_FILE;
  /* The new name is a change to the directory, so the directory's own mtime and
   * ctime move with it - `stat` on the directory is how a watcher notices that
   * an entry appeared. The record is rewritten here, before the entry, so a
   * failed write leaves neither a name nor a count behind; dir_add_entry() then
   * rewrites the same record (size/blocks/extent tree) as it always does. */
  {
    ext4_inode_t fresh;

    if (ext4_inode_read(fs, dir_ino, &fresh) != 0) {
      return -1;
    }
    ext4_stamp_modify(&fresh);
    if (ext4_inode_write(fs, dir_ino, &fresh) != 0) {
      kputs("[EXT4] link: directory timestamp write failed\n");
      return -1;
    }
  }
  src.links++;
  ext4_stamp_modify(&src);
  if (ext4_inode_write(fs, ino, &src) != 0) {
    return -1;
  }
  if (dir_add_entry(fs, dir_ino, name, ino, ftype) != 0) {
    /* Put the count back: the name never landed, so nothing points at the
     * extra link and the inode must not claim one. */
    src.links--;
    (void)ext4_inode_write(fs, ino, &src);
    kputs("[EXT4] link: the directory entry could not be added\n");
    return -1;
  }
  return 0;
}

int ext4_unlink(ext4_fs_t *fs, UINT32 dir_ino, const char *name) {
  ext4_inode_t dir;
  ext4_inode_t parent;
  ext4_inode_t target;
  UINT32       found_ino = 0;
  UINT64       found_phys = 0;
  UINT32       found_off = 0;
  UINT32       g = 0;
  int          dec_link = 0;
  int          dec_group = 0;
  int          is_dir = 0;

  memset(&parent, 0, sizeof(parent));
  if (fs == NULL || name == NULL) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  if (ext4_inode_read(fs, dir_ino, &dir) != 0) {
    return -1;
  }
  if (dir_make_writable(fs, &dir, dir_ino) != 0) {
    return -1;
  }
  if (dir_find_entry(fs, dir_ino, &dir, name, &found_ino, &found_phys,
                     &found_off) != 0) {
    return -1;
  }
  {
    if (ext4_inode_read(fs, found_ino, &target) != 0) {
      return -1;
    }
    is_dir = ((target.mode & 0xF000u) == 0x4000u) ? 1 : 0;
    if (is_dir != 0) {
      UINT32 entries = 0u;

      /* A directory's link count is "itself plus one per subdirectory": two
       * means empty, anything else means the tree was never emptied through
       * this driver. Removing the name in either state used to fall into the
       * hard-link branch below (2 > 1), keep the inode and its block, and leave
       * both marked used for good. */
      if (target.links != 2u) {
        kputs("[EXT4] unlink: directory link count is ");
        kputs_dec(target.links);
        kputs("; expected 2\n");
        return -1;
      }
      if (dir_is_empty(fs, found_ino, &entries) != 0 || entries != 0u) {
        kputs("[EXT4] unlink: directory is not empty\n");
        return -1;
      }
    }
    /* dir_is_empty() walked the child and left its first block in g_dirblk, so
     * the record below would be marked deleted in a copy of the *child's*
     * block and that copy written over the parent's - every other name in the
     * parent's block went with it, which is how deleting a subdirectory made its
     * siblings disappear. dir_drop_entry() reads the parent's block back by its
     * own address before touching it. */
    /* Another name still points at this inode: drop one link and keep the
     * data. Truncating here made every other hard link a dangling name. That
     * is a file rule: a directory's count is not a count of its names.
     *
     * The link count is committed *before* the name is removed: the old order
     * removed the name first and returned whatever the inode write said, so a
     * failed write left the name gone while the on-disk count still paid for
     * it. If the count cannot be written nothing has changed; if the name
     * cannot be removed the count is put back. */
    if (target.links > 1u && is_dir == 0) {
      target.links--;
      if (ext4_inode_write(fs, found_ino, &target) != 0) {
        return -1;
      }
      if (dir_drop_entry(fs, &dir, dir_ino, found_phys, found_off) != 0) {
        target.links++;
        (void)ext4_inode_write(fs, found_ino, &target);
        return -1;
      }
      return 0;
    }
    /* The last name is about to go, so the blocks have to be freeable. Asking
     * first keeps a tree this driver cannot walk from being half-released
     * behind a name that no longer exists. */
    if (!ext4_inode_can_free(fs, found_ino)) {
      kputs("[EXT4] inode extent tree cannot be freed; unlink refused\n");
      return -1;
    }
    /* A directory takes one link away from its parent (the ".." entry), and
     * the group it lived in has one directory less. Claim both before the name
     * is dropped and roll them back if any step fails: these writes used to be
     * cast to void, so a failed inode-table write during rmdir still returned
     * 0 with the parent over-linked for good. */
    {
      g = (found_ino - 1u) / fs->inodes_per_group;
      if (is_dir != 0) {
        if (ext4_inode_read(fs, dir_ino, &parent) != 0) {
          return -1;
        }
        if (parent.links > 0u) {
          parent.links--;
          ext4_stamp_modify(&parent); /* a name left the directory */
          if (ext4_inode_write(fs, dir_ino, &parent) != 0) {
            kputs("[EXT4] unlink: parent link count update failed\n");
            return -1;
          }
          dec_link = 1;
        }
        if (g < fs->group_count && fs->groups[g].used_dirs > 0u) {
          fs->groups[g].used_dirs--;
          if (ext4_group_update(fs, g) != 0) {
            fs->groups[g].used_dirs++;
            kputs("[EXT4] unlink: group directory count update failed\n");
            if (dec_link != 0) {
              parent.links++;
              (void)ext4_inode_write(fs, dir_ino, &parent);
              dec_link = 0;
            }
            return -1;
          }
          dec_group = 1;
        }
      }
      /* Keep the parent's block before the name is dropped: if the truncate
       * below refuses, the name (and the parent accounting above) has to come
       * back, or the file survives on disk with no name pointing at it and its
       * blocks and inode bit stay charged for good. */
      if (ext4_blk_read(fs, found_phys, g_unlink_snap) != 0) {
        if (dec_group != 0) {
          fs->groups[g].used_dirs++;
          (void)ext4_group_update(fs, g);
          dec_group = 0;
        }
        if (dec_link != 0) {
          parent.links++;
          (void)ext4_inode_write(fs, dir_ino, &parent);
          dec_link = 0;
        }
        return -1;
      }
      if (dir_drop_entry(fs, &dir, dir_ino, found_phys, found_off) != 0) {
        if (dec_group != 0) {
          fs->groups[g].used_dirs++;
          (void)ext4_group_update(fs, g);
          dec_group = 0;
        }
        if (dec_link != 0) {
          parent.links++;
          (void)ext4_inode_write(fs, dir_ino, &parent);
          dec_link = 0;
        }
        return -1;
      }
    }
  }
  if (ext4_inode_truncate(fs, found_ino) != 0) {
    ext4_inode_t after;

    /* truncate() has two failure stages and only the first one leaves the
     * file whole: refusing the inode clear keeps every byte on the medium, so
     * restoring the parent block brings the name back onto the intact file.
     * Once the clear has landed the bytes are gone and a refused block
     * release can only leak a block: restoring the name then resurrects a
     * zero-length inode whose data was destroyed, reports -1 as if the file
     * had survived, and a retry frees the inode and strands the leaked blocks
     * for good. The cleared inode on the medium tells the two apart: finish
     * the delete (the name is already gone, release the inode bit) and keep
     * the -1 so the caller learns the block release was incomplete. */
    if (!inode_cleared_after_truncate(&target) &&
        ext4_inode_read(fs, found_ino, &after) == 0 &&
        inode_cleared_after_truncate(&after)) {
      kputs("[EXT4] unlink: truncate failed after inode clear; releasing inode\n");
      if (ext4_free_inode(fs, found_ino) != 0) {
        kputs("[EXT4] unlink: inode release failed\n");
      }
      return -1;
    }
    /* The inode clear was refused (typically its inode-table write) after the
     * name had already been removed. Put the parent block back byte for byte
     * from the snapshot - the name returns pointing at the inode, which the
     * refused truncate left intact - then give the parent its link and
     * directory count back. If the block write itself fails the name stays
     * gone, so the counters are left as they are to match that state. */
    kputs("[EXT4] unlink: truncate failed; restoring name\n");
    if (ext4_blk_write(fs, found_phys, g_unlink_snap) == 0) {
      if (dec_group != 0) {
        fs->groups[g].used_dirs++;
        if (ext4_group_update(fs, g) != 0) {
          kputs("[EXT4] unlink: rollback used_dirs failed\n");
        }
      }
      if (dec_link != 0) {
        parent.links++;
        if (ext4_inode_write(fs, dir_ino, &parent) != 0) {
          kputs("[EXT4] unlink: rollback parent link failed\n");
        }
      }
    } else {
      kputs("[EXT4] unlink: directory block rollback failed\n");
    }
    return -1;
  }
  /* The blocks are back and the inode record is cleared, but until its bit in
   * the inode bitmap is cleared the inode number stays owned by a name that no
   * longer exists: the old call cast the result to void and returned 0, so a
   * failed bitmap write (or a group/superblock update on the way out) leaked
   * the inode silently. Report the refusal like truncate does above; the name
   * is already gone, so there is nothing left to roll back. */
  /* i_dtime records when the record was released. Truncate zeroes size and the
   * map but leaves the record readable, which is exactly the window a recovery
   * tool looks at: a released inode with i_dtime = 0 is indistinguishable from
   * one the driver gave up on halfway. A failed write here costs the stamp, not
   * the delete, so it is reported and the inode is still handed back. */
  {
    ext4_inode_t gone;
    UINT32       now = ext4_now();

    if (ext4_inode_read(fs, found_ino, &gone) == 0) {
      if (now != 0u) {
        gone.dtime = now;
      }
      /* The last name is gone, so the record no longer owns links: a released
       * inode that still claims one reads to e2fsck (and to any recovery tool)
       * as "inode is in use, but has dtime set" and gets reconnected into
       * lost+found as a phantom file. Real ext4 decrements the count to zero on
       * the last unlink; do the same here, clock or no clock. */
      gone.links = 0;
      if (ext4_inode_write(fs, found_ino, &gone) != 0) {
        kputs("[EXT4] unlink: released inode not stamped\n");
      }
    }
  }
  if (ext4_free_inode(fs, found_ino) != 0) {
    kputs("[EXT4] unlink: inode release failed\n");
    return -1;
  }
  return 0;
}

/* Can the child's ".." record be rewritten? Checked before a rename changes
 * any name: on a metadata_csum volume a torn first block would be given a
 * fresh checksum by the rewrite below, making its broken chain look valid for
 * good. The check reads the same shape dir_repoint_dotdot() is about to edit. */
static int dir_dotdot_ok(ext4_fs_t *fs, UINT32 child_ino) {
  ext4_inode_t child;
  UINT64       phys = 0;
  UINT32       off = 0;

  if (ext4_inode_read(fs, child_ino, &child) != 0) {
    return 0;
  }
  if (ext4_map_block(fs, child_ino, &child, 0, &phys) != 1) {
    return 0;
  }
  if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
    return 0;
  }
  if (!dir_block_whole(fs, child_ino, child.gen, g_dirblk)) {
    kputs("[EXT4] rename: directory block checksum mismatch; rename refused\n");
    return 0;
  }
  while (off + 8u <= dir_room(fs)) {
    UINT32 rec = ext4_rd16(g_dirblk + off + 4);

    if (!dir_rec_ok(off, rec, g_dirblk[off + 6], fs->block_size)) {
      return 0;
    }
    if (ext4_rd32(g_dirblk + off) != 0u && g_dirblk[off + 6] == 2u &&
        g_dirblk[off + 8u] == '.' && g_dirblk[off + 9u] == '.') {
      return 1;
    }
    off += rec;
  }
  return 0;
}

/* Point a directory's own ".." record at `parent`. A directory that changed
 * parents without this kept pointing at the old one, so `cd ..` from it landed
 * in the wrong place and `..` disagreed with the link counts. */
static int dir_repoint_dotdot(ext4_fs_t *fs, UINT32 child_ino,
                              UINT32 parent) {
  ext4_inode_t child;
  UINT64       phys = 0;
  UINT32       off = 0;

  if (ext4_inode_read(fs, child_ino, &child) != 0) {
    return -1;
  }
  if (ext4_map_block(fs, child_ino, &child, 0, &phys) != 1) {
    return -1;
  }
  if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
    return -1;
  }
  /* Never re-stamp a block that two writes may have left half old and half
   * new: the caller checked this before moving any name, and the check is
   * repeated here so the write itself can never bless a torn chain. */
  if (!dir_block_whole(fs, child_ino, child.gen, g_dirblk)) {
    kputs("[EXT4] rename: directory block checksum mismatch; rename refused\n");
    return -1;
  }
  while (off + 8u <= dir_room(fs)) {
    UINT32 rec = ext4_rd16(g_dirblk + off + 4);

    if (!dir_rec_ok(off, rec, g_dirblk[off + 6], fs->block_size)) {
      return -1; /* not a record chain: the ".." record cannot be identified */
    }
    if (ext4_rd32(g_dirblk + off) != 0u && g_dirblk[off + 6] == 2u &&
        g_dirblk[off + 8u] == '.' && g_dirblk[off + 9u] == '.') {
      ext4_wr32(g_dirblk + off, parent);
      return dir_write(fs, &child, child_ino, phys, g_dirblk);
    }
    off += rec;
  }
  return -1; /* not a directory block: leave the name where it is */
}

/* Remove one name from a directory without touching the inode it points at.
 * Used to undo the new name a failed rename had already inserted. */
static int dir_drop_named(ext4_fs_t *fs, UINT32 dir_ino, const char *name) {
  ext4_inode_t d;
  UINT32       ino = 0;
  UINT64       phys = 0;
  UINT32       off = 0;

  if (ext4_inode_read(fs, dir_ino, &d) != 0) {
    return -1;
  }
  if (dir_find_entry(fs, dir_ino, &d, name, &ino, &phys, &off) != 0) {
    return -1;
  }
  (void)ino;
  return dir_drop_entry(fs, &d, dir_ino, phys, off);
}

/* Point an existing record at `new_ino` without moving it: the name, its
 * length and the record's rec_len stay exactly where they are, only the inode
 * number and the file-type byte change. Used when rename replaces an existing
 * destination name: the record already carries the right name, so handing it
 * to the source inode is one block write instead of a delete followed by an
 * insert - and a failed write leaves the destination entry exactly as it was.
 * `expect_ino` is the inode the record must currently name; the old type byte
 * is handed back through `old_type_out` so a later rollback can restore it. */
static int dir_repoint_entry(ext4_fs_t *fs, const ext4_inode_t *dir,
                             UINT32 dir_ino, UINT64 phys, UINT32 off,
                             UINT32 expect_ino, UINT32 new_ino, UINT8 new_type,
                             UINT8 *old_type_out) {
  UINT32 room = dir_room(fs);
  UINT32 cur = 0u;
  int    found = 0;

  if (ext4_blk_read(fs, phys, g_dirblk) != 0) {
    return -1;
  }
  if (!dir_block_whole(fs, dir_ino, dir->gen, g_dirblk)) {
    kputs("[EXT4] directory block checksum mismatch; rename refused\n");
    return -1;
  }
  while (cur + 8u <= room) {
    UINT32 rec = ext4_rd16(g_dirblk + cur + 4);

    if (!dir_rec_ok(cur, rec, g_dirblk[cur + 6], fs->block_size)) {
      kputs("[EXT4] directory record chain is broken; rename refused\n");
      return -1;
    }
    if (cur == off) {
      found = 1;
      break;
    }
    cur += rec;
  }
  if (found == 0 || ext4_rd32(g_dirblk + off) != expect_ino) {
    return -1;
  }
  if (old_type_out != NULL) {
    *old_type_out = g_dirblk[off + 7];
  }
  ext4_wr32(g_dirblk + off, new_ino);
  g_dirblk[off + 7] = new_type;
  return dir_write(fs, dir, dir_ino, phys, g_dirblk);
}

/* The destination inode of a rename-overwrite has lost its name: drop the
 * link count, or release the blocks and the inode itself when that was its
 * last name. Mirrors the tail of ext4_unlink(); the replacement record is
 * already published by the time this runs, so a failure here can only leave
 * the old inode (or its blocks) behind - never a name pointing at nothing. */
static int dir_release_replaced(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t dst;

  if (ext4_inode_read(fs, ino, &dst) != 0) {
    kputs("[EXT4] rename: replaced inode read failed\n");
    return -1;
  }
  if (dst.links > 1u) {
    dst.links--;
    if (ext4_inode_write(fs, ino, &dst) != 0) {
      kputs("[EXT4] rename: replaced file link count update failed\n");
      return -1;
    }
    return 0;
  }
  if (ext4_inode_truncate(fs, ino) != 0) {
    kputs("[EXT4] rename: replaced file truncate failed\n");
    return -1;
  }
  if (ext4_free_inode(fs, ino) != 0) {
    kputs("[EXT4] rename: replaced inode release failed\n");
    return -1;
  }
  return 0;
}

/* Rename one entry: `oldname` in `olddir` becomes `newname` in `newdir`.
 *
 * The back end had no rename at all, so the dispatch layer's rename hook was
 * NULL and every `mv` inside an ext4 volume fell back to copy-and-delete: the
 * data crossed the bus twice, a file needed free space equal to its own size,
 * and a directory tree was torn down and rebuilt record by record.
 *
 * The steps follow what the format requires, in an order where a failure never
 * loses a name:
 *
 *   1. resolve the old entry; refuse "." and ".." - they are structure.
 *   2. refuse to move a directory into its own subtree, by walking ".." up
 *      from the new parent until the root or the victim.
 *   3. if the destination name exists (a file may replace a file; replacing a
 *      directory is refused), repoint that record at the source inode in one
 *      write; the destination inode itself is only released after the old
 *      name is gone. Dropping the old destination first, as the previous order
 *      did, lost the destination file whenever the insert that followed
 *      failed.
 *   4. otherwise insert the new name, pointing at the same inode, and re-find
 *      the old record and mark it deleted: the insert may have split the block
 *      the record sits in, or grown a same-parent directory.
 *   5. for a directory that changed parent, repoint its ".." and move one link
 *      count from the old parent to the new one.
 */
int ext4_rename(ext4_fs_t *fs, UINT32 olddir, const char *oldname,
                UINT32 newdir, const char *newname) {
  ext4_inode_t srcdir;
  ext4_inode_t dstdir;
  ext4_inode_t src;
  UINT32       src_ino = 0;
  UINT64       src_phys = 0;
  UINT32       src_off = 0;
  UINT32       seen = 0;
  UINT32       dst_ino;
  UINT8        ftype;
  int          is_dir;
  int          repointed = 0;
  int          old_dec = 0;
  int          new_inc = 0;
  int          added = 0;
  int          replaced = 0;
  UINT64       dst_phys = 0;
  UINT32       dst_off = 0;
  UINT8        dst_type = 0;

  if (fs == NULL || oldname == NULL || newname == NULL) {
    return -1;
  }
  if (fs->read_only != 0u) {
    return -1; /* journal needs replay: see ext4_mount() */
  }
  if (dir_name_len_exact(oldname) == 0u || dir_name_len_exact(newname) == 0u ||
      dir_name_len_exact(newname) > EXT4_NAME_MAX) {
    return -1;
  }
  if (dir_name_eq(oldname, ".") || dir_name_eq(oldname, "..") ||
      dir_name_eq(newname, ".") || dir_name_eq(newname, "..")) {
    kputs("[EXT4] rename: refusing to move . or ..\n");
    return -1;
  }
  if (ext4_inode_read(fs, olddir, &srcdir) != 0 ||
      ext4_inode_read(fs, newdir, &dstdir) != 0) {
    return -1;
  }
  if ((srcdir.mode & 0xF000u) != 0x4000u ||
      (dstdir.mode & 0xF000u) != 0x4000u) {
    return -1; /* the dispatch layer hands a rename two directories */
  }
  if (dir_make_writable(fs, &srcdir, olddir) != 0 ||
      dir_make_writable(fs, &dstdir, newdir) != 0) {
    return -1;
  }
  if (dir_find_entry(fs, olddir, &srcdir, oldname, &src_ino, &src_phys,
                     &src_off) != 0) {
    return -1;
  }
  if (olddir == newdir && dir_name_eq(oldname, newname)) {
    return 0; /* same name in the same parent: nothing to do */
  }
  if (ext4_inode_read(fs, src_ino, &src) != 0) {
    return -1;
  }
  is_dir = ((src.mode & 0xF000u) == 0x4000u) ? 1 : 0;

  /* A directory moved to another parent has its ".." record rewritten later.
   * Verify that block is whole now, before the destination is unlinked or the
   * new name inserted: otherwise the failure lands after both names moved and
   * a torn block could be stamped as valid. */
  if (is_dir != 0 && newdir != olddir && !dir_dotdot_ok(fs, src_ino)) {
    return -1;
  }

  /* Walking the parents is the only parent pointer ext4 has, and it is also
   * what catches "rename a into a/b": the walk from the new parent reaches
   * `a` itself. */
  if (is_dir != 0 && newdir != olddir) {
    UINT32 cur = newdir;
    UINT32 guard = 0;

    while (cur != 0u && guard++ < 1024u) {
      if (cur == src_ino) {
        kputs("[EXT4] rename: directory into its own subtree\n");
        return -1;
      }
      if (cur == fs->root_ino) {
        break;
      }
      {
        UINT32 up = ext4_lookup(fs, cur, "..");

        if (up == 0u || up == cur) {
          break;
        }
        cur = up;
      }
    }
  }

  ftype = (UINT8)((is_dir != 0) ? EXT4_FT_DIR : EXT4_FT_REG_FILE);
  dst_ino = ext4_lookup(fs, newdir, newname);
  if (dst_ino == src_ino) {
    return 0; /* a hard link renamed onto another of its own names */
  }
  if (dst_ino != 0u) {
    ext4_inode_t dst;

    if (ext4_inode_read(fs, dst_ino, &dst) != 0) {
      return -1;
    }
    if ((dst.mode & 0xF000u) == 0x4000u) {
      kputs("[EXT4] rename: destination is a directory\n");
      return -1;
    }
    if (is_dir != 0) {
      kputs("[EXT4] rename: a directory cannot replace a file\n");
      return -1;
    }
    /* The old destination's last name is about to disappear: make sure its
     * blocks can be released before the name is handed to the source, so the
     * swap never puts a name over an inode this driver would refuse to free. */
    if (dst.links <= 1u && !ext4_inode_can_free(fs, dst_ino)) {
      kputs("[EXT4] rename: destination inode cannot be freed; refused\n");
      return -1;
    }
    if (dir_find_entry(fs, newdir, &dstdir, newname, &seen, &dst_phys,
                       &dst_off) != 0) {
      return -1;
    }
    /* The destination record already carries the final name: hand it to the
     * source inode in place. The previous order unlinked the destination
     * first - freeing its blocks and inode - and only then inserted the new
     * name, so an insert that failed (a directory whose block write was lost,
     * a torn record) returned -1 with the destination file gone for good. */
    if (dir_repoint_entry(fs, &dstdir, newdir, dst_phys, dst_off, dst_ino,
                          src_ino, ftype, &dst_type) != 0) {
      return -1;
    }
    replaced = 1;
  }

  /* A directory moving to a new parent hands its ".." over first. The old
   * order moved both names before repointing ".." and adjusting the two
   * parents' link counts, so a failed write there returned -1 with the
   * directory already under its new name, ".." still pointing at the old
   * parent and neither count having followed. The block holding ".." was
   * checked whole up front (dir_dotdot_ok), so this write either succeeds or
   * nothing has moved yet; every later step is undone by the rollback below. */
  if (is_dir != 0 && newdir != olddir) {
    ext4_inode_t parent;

    if (dir_repoint_dotdot(fs, src_ino, newdir) != 0) {
      return -1;
    }
    repointed = 1;
    if (ext4_inode_read(fs, olddir, &parent) != 0) {
      goto rollback;
    }
    if (parent.links > 0u) {
      parent.links--;
      if (ext4_inode_write(fs, olddir, &parent) != 0) {
        goto rollback;
      }
      old_dec = 1;
    }
    if (ext4_inode_read(fs, newdir, &parent) != 0 ||
        parent.links == 0xFFFFu) {
      kputs("[EXT4] rename: cannot claim the new parent link count\n");
      goto rollback;
    }
    parent.links++;
    if (ext4_inode_write(fs, newdir, &parent) != 0) {
      goto rollback;
    }
    new_inc = 1;
  }

  if (replaced == 0) {
    /* New name first: if the entry cannot be inserted, the old name is still
     * there and nothing has been lost. */
    if (dir_add_entry(fs, newdir, newname, src_ino, ftype) != 0) {
      goto rollback;
    }
    added = 1;
  }

  /* Re-find instead of reusing the offsets from above: dir_add_entry() may
   * have split the record the old name sits in, and a same-parent insert can
   * have appended a block. */
  if (ext4_inode_read(fs, olddir, &srcdir) != 0 ||
      dir_find_entry(fs, olddir, &srcdir, oldname, &seen, &src_phys,
                     &src_off) != 0 ||
      dir_drop_entry(fs, &srcdir, olddir, src_phys, src_off) != 0) {
    goto rollback;
  }
  if (replaced != 0) {
    /* The name now belongs to the source; only now is it safe to let the old
     * destination inode go. A failure here leaves an orphaned inode (or its
     * blocks) behind an already-completed rename, never a missing name. */
    if (dir_release_replaced(fs, dst_ino) != 0) {
      return -1;
    }
  }
  return 0;

rollback:
  /* Undo in reverse: the new name, the destination repoint, then the two link
   * counts, then "..". These are best-effort writes, but a failure injected at
   * one block leaves the others healthy, and the volume comes back with the
   * old name still the only one and all accounting where it was. */
  if (added != 0) {
    (void)dir_drop_named(fs, newdir, newname);
  }
  if (replaced != 0) {
    UINT8 restored_type = 0;

    if (dir_repoint_entry(fs, &dstdir, newdir, dst_phys, dst_off, src_ino,
                          dst_ino, dst_type, &restored_type) != 0) {
      kputs("[EXT4] rename rollback: destination entry restore failed\n");
    }
  }
  if (new_inc != 0) {
    ext4_inode_t parent;

    if (ext4_inode_read(fs, newdir, &parent) == 0 && parent.links > 0u) {
      parent.links--;
      (void)ext4_inode_write(fs, newdir, &parent);
    }
  }
  if (old_dec != 0) {
    ext4_inode_t parent;

    if (ext4_inode_read(fs, olddir, &parent) == 0) {
      parent.links++;
      (void)ext4_inode_write(fs, olddir, &parent);
    }
  }
  if (repointed != 0) {
    (void)dir_repoint_dotdot(fs, src_ino, olddir);
  }
  return -1;
}
