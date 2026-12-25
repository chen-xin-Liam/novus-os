/**
 * Novus OS - ext4 extent-tree node geometry on the read/write walkers (host).
 *
 * ext4_map_block() and the depth-1 branch of ext4_add_extent() read a node's
 * entry count, depth and child pointer straight out of its header and trusted
 * them:
 *
 *   - ext4_map_block() scanned `entries` slots from the inode root (a 60-byte
 *     buffer) or from a block buffer with no upper bound. A torn leaf whose
 *     header claimed entries=600 walked 3 KiB past the block into the
 *     neighbouring static buffer (g_blk2) and reported the file's hole as a
 *     clean `0` instead of refusing the node;
 *   - the same loop followed a child pointer without checking that its depth
 *     is one less than the parent's, so a node pointing back up the tree (or a
 *     depth of 3+) kept the walk going instead of stopping at depth 2;
 *   - ext4_add_extent() walked its copied root by the on-disk entry count too,
 *     and at depth 1 fell from ext4_leaf_insert()'s "full" refusal into the
 *     split code using `n = entries` from the unvalidated header, copying and
 *     writing that many slots as extents and stamping the result.
 *
 * The contract checked here: a node whose entry count does not fit its buffer
 * (4 for the inode root, (block_size-12)/12 for a block), or whose depth
 * disagrees with its parent (or exceeds 2), is refused with -1 on read, map and
 * write; the medium and the free-block counter are untouched by the refusal;
 * restoring the original bytes makes the file read again.
 *
 * Usage: ext4-extent-geom-selftest [--nocsum]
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

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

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

static UINT64 idx_block(const UINT8 *e) {
  return ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
}

static int remount(ext4_fs_t *fs) {
  ext4_unmount(fs);
  memset(fs, 0, sizeof(*fs));
  return ext4_mount(fs, &g_dev);
}

/* Put every byte of inode table block that holds `ino` back, so the next case
 * starts from a healthy inode. */
static int inode_raw_rw(ext4_fs_t *fs, UINT32 ino, UINT8 *blk, UINT32 bs,
                        UINT32 *within_out) {
  UINT64 ib = ext4_inode_block(fs, ino);
  UINT32 within = (UINT32)((((UINT64)(ino - 1u) % fs->inodes_per_group) *
                            fs->inode_size) % bs);

  if (ib == 0u || ext4_blk_read(fs, ib, blk) != 0) {
    return -1;
  }
  if (within_out != NULL) {
    *within_out = within;
  }
  return 0;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  ext4_inode_t din;
  UINT32 bs, leaf_max, leaf_blk, i;
  UINT32 detect = 1;
  UINT32 ino, ino2, free_before;
  UINT64 phys = 0;
  UINT8 *leaf_orig = NULL;
  UINT8 *leaf_mod = NULL;
  UINT8 *tmp = NULL;
  UINT8 *inode_blk = NULL;
  UINT8 *inode_orig = NULL;
  UINT8 *iptr;
  UINT32 within = 0;
  static const UINT32 lblks[5] = { 0u, 2u, 4u, 6u, 8u };
  INT64 r;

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
  leaf_max = (bs - 12u) / 12u;
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, leaf_max %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)leaf_max);

  leaf_orig = (UINT8 *)calloc(1, bs);
  leaf_mod = (UINT8 *)calloc(1, bs);
  tmp = (UINT8 *)calloc(1, bs);
  inode_blk = (UINT8 *)calloc(1, bs);
  inode_orig = (UINT8 *)calloc(1, bs);
  if (leaf_orig == NULL || leaf_mod == NULL || tmp == NULL ||
      inode_blk == NULL || inode_orig == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  /* ---- file f: five separate extents -> promoted depth-1 leaf ---------- */
  ino = ext4_creat(&fs, ROOT_INO, "f");
  CHECK(ino != 0u);
  for (i = 0u; i < 5u; i++) {
    UINT8 b = (UINT8)(0xA0u + i);

    CHECK(ext4_write(&fs, ino, (UINT64)lblks[i] * bs, &b, 1) == 1);
  }
  for (i = 0u; i < 5u; i++) {
    UINT8 b = 0u;

    CHECK(ext4_read(&fs, ino, (UINT64)lblks[i] * bs, &b, 1) == 1);
    CHECK(b == (UINT8)(0xA0u + i));
  }
  /* A hole inside the file reads as a zero byte while the tree is healthy. */
  memset(tmp, 0xCC, 16u);
  CHECK(ext4_read(&fs, ino, 1u * bs, tmp, 16u) == 16);
  for (i = 0u; i < 16u; i++) {
    CHECK(tmp[i] == 0u);
  }
  CHECK(ext4_inode_read(&fs, ino, &din) == 0);
  CHECK(ext4_rd16(din.i_block) == EXT4_EXTENT_MAGIC);
  CHECK(ext4_rd16(din.i_block + 6) == 1u);
  CHECK(ext4_rd16(din.i_block + 2) == 1u);
  leaf_blk = (UINT32)idx_block(din.i_block + 12u);
  CHECK(leaf_blk != 0u);
  CHECK(ext4_blk_read(&fs, leaf_blk, leaf_orig) == 0);
  CHECK(ext4_rd16(leaf_orig) == EXT4_EXTENT_MAGIC);
  CHECK(ext4_rd16(leaf_orig + 6) == 0u);
  CHECK(ext4_rd16(leaf_orig + 2) == 5u);

  /* ---- case A: leaf header claims more entries than fit in the block --- */
  memcpy(leaf_mod, leaf_orig, bs);
  ext4_wr16(leaf_mod + 2, (UINT16)(leaf_max + 260u));
  ext4_csum_extent_block(&fs, ino, din.gen, leaf_mod);
  CHECK(ext4_blk_write(&fs, leaf_blk, leaf_mod) == 0);
  CHECK(ext4_inode_read(&fs, ino, &din) == 0);
  CHECK(ext4_map_block(&fs, ino, &din, 1u, &phys) == -1);
  memset(tmp, 0xCC, 16u);
  r = ext4_read(&fs, ino, 1u * bs, tmp, 16u);
  fprintf(stderr, "case A: hole read on entries=%u leaf -> %lld\n",
          (unsigned)(leaf_max + 260u), (long long)r);
  CHECK(r == -1);
  free_before = fs.free_blocks;
  {
    UINT8 x = 0x5Au;

    r = ext4_write(&fs, ino, 10u * bs, &x, 1);
    fprintf(stderr, "case A: write on corrupt leaf -> %lld, free %u->%u\n",
            (long long)r, (unsigned)free_before, (unsigned)fs.free_blocks);
    CHECK(r == -1);
    CHECK(fs.free_blocks == free_before);
  }
  CHECK(ext4_blk_read(&fs, leaf_blk, tmp) == 0);
  CHECK(memcmp(tmp, leaf_mod, bs) == 0);
  /* Restore the leaf: the file reads again, and free space is unchanged. */
  CHECK(ext4_blk_write(&fs, leaf_blk, leaf_orig) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_before);
  CHECK(ext4_read(&fs, ino, 6u * bs, tmp, 1u) == 1);
  CHECK(tmp[0] == 0xA3u);
  CHECK(ext4_read(&fs, ino, 1u * bs, tmp, 16u) == 16);
  CHECK(tmp[0] == 0u);

  /* ---- case B: leaf claims depth 1 under a depth-1 root ---------------- */
  memcpy(leaf_mod, leaf_orig, bs);
  ext4_wr16(leaf_mod + 6, 1u);
  ext4_csum_extent_block(&fs, ino, din.gen, leaf_mod);
  CHECK(ext4_blk_write(&fs, leaf_blk, leaf_mod) == 0);
  CHECK(ext4_inode_read(&fs, ino, &din) == 0);
  CHECK(ext4_map_block(&fs, ino, &din, 1u, &phys) == -1);
  CHECK(ext4_read(&fs, ino, 1u * bs, tmp, 16u) == -1);
  CHECK(ext4_blk_write(&fs, leaf_blk, leaf_orig) == 0);
  CHECK(remount(&fs) == 0);

  /* ---- case C: inode's own root claims 5 entries (4 slots exist) ------- */
  ino2 = ext4_creat(&fs, ROOT_INO, "g");
  CHECK(ino2 != 0u);
  {
    UINT8 b = 0x11u;

    CHECK(ext4_write(&fs, ino2, 0u, &b, 1) == 1);
  }
  CHECK(ext4_inode_read(&fs, ino2, &din) == 0);
  CHECK(ext4_rd16(din.i_block) == EXT4_EXTENT_MAGIC);
  CHECK(ext4_rd16(din.i_block + 6) == 0u);
  CHECK(ext4_rd16(din.i_block + 2) == 1u);
  CHECK(inode_raw_rw(&fs, ino2, inode_blk, bs, &within) == 0);
  memcpy(inode_orig, inode_blk, bs);
  iptr = inode_blk + within;
  ext4_wr16(iptr + 0x28 + 2, 5u);
  ext4_csum_inode(&fs, ino2, iptr);
  CHECK(ext4_blk_write(&fs, ext4_inode_block(&fs, ino2), inode_blk) == 0);
  CHECK(ext4_inode_read(&fs, ino2, &din) == 0);
  CHECK(ext4_rd16(din.i_block + 2) == 5u);
  CHECK(ext4_map_block(&fs, ino2, &din, 0u, &phys) == -1);
  CHECK(ext4_read(&fs, ino2, 0u, tmp, 4u) == -1);
  free_before = fs.free_blocks;
  {
    UINT8 x = 0x22u;

    r = ext4_write(&fs, ino2, 1u * bs, &x, 1);
    fprintf(stderr, "case C: write on root entries=5 -> %lld, free %u->%u\n",
            (long long)r, (unsigned)free_before, (unsigned)fs.free_blocks);
    CHECK(r == -1);
    CHECK(fs.free_blocks == free_before);
  }
  /* Restore the inode record and the file works again. */
  CHECK(ext4_blk_write(&fs, ext4_inode_block(&fs, ino2), inode_orig) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(ext4_read(&fs, ino2, 0u, tmp, 1u) == 1);
  CHECK(tmp[0] == 0x11u);

  fprintf(stderr, "ext4-extent-geom: %u checks, %u failures\n",
          (unsigned)checks, (unsigned)failures);
  return failures == 0u ? 0 : 1;
}
