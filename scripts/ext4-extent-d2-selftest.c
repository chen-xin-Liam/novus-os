/**
 * Novus OS - ext4: inserting an extent into a depth-2 tree (host).
 *
 * ext4_map_block() walks extent trees of any depth, and ext4_inode_truncate()
 * releases depth 0/1/2 trees, but ext4_add_extent() only had a depth-0 branch
 * and an implicit "else means depth 1" branch. A real Linux volume with a
 * fragmented large file (or a big directory grown by another driver) carries
 * depth-2 trees: the inode root points at index nodes, whose entries point at
 * leaves. The write path read the *index* node into the leaf buffer and called
 * ext4_leaf_insert() on it, writing an extent record (ee_len / ee_start) over
 * the first child pointer and reporting success:
 *
 *   - the low 16 bits of the leaf block number were replaced by ee_len (=1)
 *     and the next 16 by ee_start_hi, so the tree's first child became block 1;
 *   - every existing extent of that leaf stopped being reachable through
 *     ext4_map_block(): the file's old data read as errors/holes;
 *   - the new extent was not attached at all.
 *
 * The repair descends through root -> index node -> leaf and updates a leaf
 * that has room in place, validating every node's header, depth and checksum
 * on the way. A full depth-2 leaf would need an index entry inserted into the
 * middle node (and a split of that node when it is full), which is refused
 * with nothing touched: the caller's fresh data block goes back to the bitmap.
 * Trees deeper than depth 2 are refused the same way.
 *
 * Usage: ext4-extent-d2-selftest [--nocsum]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u
#define BS_MAX    4096u

static UINT8   *g_medium;
static UINT64   g_sectors;
static blkdev_t g_dev;
static UINT32   checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }
void panic(const char *s) { fprintf(stderr, "panic: %s\n", s); exit(2); }

void *kmalloc(UINT64 size) {
  void *p = calloc(1, (size_t)size);

  if (p == NULL) {
    fprintf(stderr, "oom\n");
    exit(2);
  }
  return p;
}
void kfree(void *p) { free(p); }
blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }

static int med_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_medium + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int med_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(g_medium + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return med_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return med_write(dev->ctx, sector, count, buf);
}

/* ------------------------------------------------------------------ */

static UINT64 alloc_blk(ext4_fs_t *fs) {
  UINT64 b = 0u;

  if (ext4_alloc_block(fs, &b) != 0) {
    fprintf(stderr, "alloc_blk failed\n");
    return 0u;
  }
  return b;
}

static void put_extent(UINT8 *e, UINT32 lblk, UINT32 len, UINT64 phys) {
  ext4_wr32(e + 0u, lblk);
  ext4_wr16(e + 4u, (UINT16)len);
  ext4_wr16(e + 6u, (UINT16)(phys >> 32));
  ext4_wr32(e + 8u, (UINT32)(phys & 0xFFFFFFFFu));
}

static void put_index(UINT8 *e, UINT32 key, UINT64 child) {
  ext4_wr32(e + 0u, key);
  ext4_wr32(e + 4u, (UINT32)(child & 0xFFFFFFFFu));
  ext4_wr16(e + 8u, (UINT16)(child >> 32));
  ext4_wr16(e + 10u, 0u);
}

static void node_header(UINT8 *buf, UINT32 entries, UINT32 max, UINT32 depth,
                        const UINT32 *gen) {
  memset(buf, 0, BS_MAX);
  ext4_wr16(buf + 0u, EXT4_EXTENT_MAGIC);
  ext4_wr16(buf + 2u, (UINT16)entries);
  ext4_wr16(buf + 4u, (UINT16)max);
  ext4_wr16(buf + 6u, (UINT16)depth);
  if (gen != NULL) {
    memcpy(buf + 8u, gen, 4u);
  }
}

/* Build a depth-2 tree in file `ino`: inode root -> index node A -> leaf L
 * holding `nleaf` extents (all pointing at `dblk` with distinct logical
 * blocks). Returns the inode as read back from the medium. */
static void build_d2_file(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in,
                          UINT32 bs, UINT64 A, UINT64 L, UINT64 dblk,
                          UINT32 nleaf) {
  static UINT8 buf[BS_MAX];
  UINT32 leaf_max = (bs - 12u) / 12u;
  UINT32 i;

  node_header(buf, nleaf, leaf_max, 0u, &in->gen);
  for (i = 0u; i < nleaf; i++) {
    put_extent(buf + 12u + i * 12u, i, 1u, dblk);
  }
  ext4_csum_extent_block(fs, ino, in->gen, buf);
  CHECK(ext4_blk_write(fs, L, buf) == 0);

  node_header(buf, 1u, leaf_max, 1u, &in->gen);
  put_index(buf + 12u, 0u, L);
  ext4_csum_extent_block(fs, ino, in->gen, buf);
  CHECK(ext4_blk_write(fs, A, buf) == 0);

  in->flags |= EXT4_INODE_FLAG_EXTENTS;
  memset(in->i_block, 0, sizeof(in->i_block));
  ext4_wr16(in->i_block + 0u, EXT4_EXTENT_MAGIC);
  ext4_wr16(in->i_block + 2u, 1u);
  ext4_wr16(in->i_block + 4u, 4u);
  ext4_wr16(in->i_block + 6u, 2u);
  put_index(in->i_block + 12u, 0u, A);
  in->size = (UINT64)nleaf * bs;
  in->blocks = 3u * (bs / 512u);
  CHECK(ext4_inode_write(fs, ino, in) == 0);
  memset(in, 0, sizeof(*in));
  CHECK(ext4_inode_read(fs, ino, in) == 0);
}

int main(int argc, char **argv) {
  static UINT8 buf[BS_MAX], snapA[BS_MAX], snapL[BS_MAX];
  static UINT8 back[2u * BS_MAX];
  static const UINT8 one = 0x5Au;
  ext4_fs_t fs;
  ext4_inode_t in, in2;
  UINT32 bs, ino, ino2;
  UINT64 d0, A, L, d1, D, A2, L2, phys, free0;
  int rc;
  int detect = 1;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  if (g_medium == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "med";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = med_read;
  g_dev.write = med_write;

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_format(&fs, &g_dev, VOL_BYTES) == 0);
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  if (detect != 0) {
    ext4_unmount(&fs);
    CHECK(fixture_stamp_volume(g_medium) == 0);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
  }
  CHECK((fs.metadata_csum != 0u) == (UINT8)detect);
  bs = (UINT32)fs.block_size;
  CHECK(bs == 4096u);
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum);

  /* ---- file "deep": depth-2 tree, one extent in its leaf -------------- */
  ino = ext4_creat(&fs, ROOT_INO, "deep");
  CHECK(ino != 0u);
  memset(&in, 0, sizeof(in));
  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  d0 = alloc_blk(&fs);
  A = alloc_blk(&fs);
  L = alloc_blk(&fs);
  CHECK(d0 != 0u && A != 0u && L != 0u);
  memset(buf, 'D', bs);
  CHECK(ext4_blk_write(&fs, d0, buf) == 0);
  build_d2_file(&fs, ino, &in, bs, A, L, d0, 1u);

  phys = 0u;
  CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1);
  CHECK(phys == d0);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, 0u, back, bs) == (INT64)bs);
  CHECK(back[0] == 'D' && back[bs - 1u] == 'D');

  CHECK(ext4_blk_read(&fs, A, snapA) == 0);
  CHECK(ext4_blk_read(&fs, L, snapL) == 0);

  /* ---- case 1: leaf has room -> inserted in place --------------------- */
  d1 = alloc_blk(&fs);
  CHECK(d1 != 0u);
  memset(buf, 'E', bs);
  CHECK(ext4_blk_write(&fs, d1, buf) == 0);
  free0 = fs.free_blocks;
  {
    UINT8 root_before[60];

    memcpy(root_before, in.i_block, sizeof(root_before));
    rc = ext4_add_extent(&fs, ino, &in, 1u, 1u, d1);
    CHECK(rc == 0);
    /* The root in the inode is unchanged: only a leaf entry was added. */
    CHECK(memcmp(in.i_block, root_before, sizeof(root_before)) == 0);
  }
  CHECK(fs.free_blocks == free0);
  phys = 0u;
  CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1 && phys == d0);
  phys = 0u;
  CHECK(ext4_map_block(&fs, ino, &in, 1u, &phys) == 1 && phys == d1);
  /* The index node is untouched - the old code wrote an extent record over
   * its child pointer here. */
  CHECK(ext4_blk_read(&fs, A, buf) == 0);
  CHECK(memcmp(buf, snapA, bs) == 0);
  CHECK(ext4_blk_read(&fs, L, buf) == 0);
  CHECK(ext4_rd16(buf + 2u) == 2u);
  CHECK(ext4_rd32(buf + 24u) == 1u);
  CHECK(ext4_rd16(buf + 28u) == 1u);
  CHECK(ext4_rd16(buf + 30u) == (UINT16)(d1 >> 32));
  CHECK(ext4_rd32(buf + 32u) == (UINT32)(d1 & 0xFFFFFFFFu));
  CHECK(ext4_csum_extent_block_ok(&fs, ino, in.gen, buf) == 1);
  in.size = 2u * bs;
  in.blocks = 4u * (bs / 512u);
  CHECK(ext4_inode_write(&fs, ino, &in) == 0);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, 0u, back, 2u * bs) == (INT64)(2u * bs));
  CHECK(back[0] == 'D' && back[bs - 1u] == 'D');
  CHECK(back[bs] == 'E' && back[2u * bs - 1u] == 'E');

  /* ---- case 2: full depth-2 leaf -> refused, nothing modified ---------- */
  ino2 = ext4_creat(&fs, ROOT_INO, "full");
  CHECK(ino2 != 0u);
  memset(&in2, 0, sizeof(in2));
  CHECK(ext4_inode_read(&fs, ino2, &in2) == 0);
  D = alloc_blk(&fs);
  A2 = alloc_blk(&fs);
  L2 = alloc_blk(&fs);
  CHECK(D != 0u && A2 != 0u && L2 != 0u);
  memset(buf, 'F', bs);
  CHECK(ext4_blk_write(&fs, D, buf) == 0);
  build_d2_file(&fs, ino2, &in2, bs, A2, L2, D, (bs - 12u) / 12u);

  phys = 0u;
  CHECK(ext4_map_block(&fs, ino2, &in2, 0u, &phys) == 1 && phys == D);
  CHECK(ext4_blk_read(&fs, A2, snapA) == 0);
  CHECK(ext4_blk_read(&fs, L2, snapL) == 0);
  free0 = fs.free_blocks;
  {
    UINT64 want = in2.size;

    rc = ext4_write(&fs, ino2, (UINT64)((bs - 12u) / 12u) * bs, &one, 1u);
    CHECK(rc == -1);
    CHECK(fs.free_blocks == free0); /* the fresh block went back */
    {
      ext4_inode_t after;

      memset(&after, 0, sizeof(after));
      CHECK(ext4_inode_read(&fs, ino2, &after) == 0);
      CHECK(after.size == want);
    }
  }
  CHECK(ext4_blk_read(&fs, A2, buf) == 0);
  CHECK(memcmp(buf, snapA, bs) == 0);
  CHECK(ext4_blk_read(&fs, L2, buf) == 0);
  CHECK(memcmp(buf, snapL, bs) == 0);
  phys = 0u;
  CHECK(ext4_map_block(&fs, ino2, &in2, 0u, &phys) == 1 && phys == D);

  /* ---- case 3: tree deeper than depth 2 -> refused untouched ---------- */
  {
    UINT8 root_before[60];
    UINT64 freeb = fs.free_blocks;

    ext4_wr16(in2.i_block + 6u, 3u);
    memcpy(root_before, in2.i_block, sizeof(root_before));
    rc = ext4_add_extent(&fs, ino2, &in2, 1u, 1u, D);
    CHECK(rc == -1);
    CHECK(memcmp(in2.i_block, root_before, sizeof(root_before)) == 0);
    CHECK(fs.free_blocks == freeb);
    CHECK(ext4_blk_read(&fs, A2, buf) == 0);
    CHECK(memcmp(buf, snapA, bs) == 0);
    ext4_wr16(in2.i_block + 6u, 2u);
  }

  /* ---- the depth-2 file still reads after a remount -------------------- */
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  memset(&in, 0, sizeof(in));
  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, 0u, back, 2u * bs) == (INT64)(2u * bs));
  CHECK(back[0] == 'D' && back[bs - 1u] == 'D');
  CHECK(back[bs] == 'E' && back[2u * bs - 1u] == 'E');

  fprintf(stderr, "[EXT4-EXTD2] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
