/**
 * Novus OS - ext4: a depth-1 extent leaf split that loses its fresh leaf.
 *
 * When a depth-1 file's leaf is full, ext4_add_extent() splits the runs
 * between the old leaf and a freshly allocated one: the old leaf is trimmed
 * in place and the moved runs plus the new extent go into the fresh leaf, and
 * the inode root gains a second index entry. It used to write the *trimmed*
 * old leaf to the medium first and the fresh leaf second.
 *
 * If the fresh leaf's write failed, the code freed the fresh block and
 * returned -1 - but the old leaf on disk had already been overwritten with
 * half its runs. The moved extents were gone from the tree (their data blocks
 * still marked allocated in the bitmap, no longer named by anything), the
 * file read as holes over half its size, and the inode root still pointed at
 * the single, now-short leaf.
 *
 * The repair publishes the fresh leaf before trimming the old one: a failed
 * fresh-leaf write leaves the old leaf byte-for-byte as it was and returns
 * the fresh block to the bitmap; a failed old-leaf write frees the fresh block
 * (the inode root has not been touched, so nothing names it) and leaves the old
 * leaf whole. Either way the tree still maps every original block, the file
 * size and i_blocks are unchanged, and a retry without the fault completes the
 * split.
 *
 * Usage: ext4-extent-split-fail-selftest [--nocsum]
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

/* Fault injection: fail the next whole-block write of a depth-0 extent leaf
 * whose entry count equals g_fail_entries. The split writes the fresh leaf
 * (move entries) and the trimmed old leaf (keep entries); arming on one count
 * picks either write regardless of which order the writer uses. */
static UINT32 g_arm;
static UINT32 g_fail_entries;
static UINT32 g_fail_bs;
static UINT32 g_injected;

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
  if (g_arm != 0u && (UINT64)count * 512u == (UINT64)g_fail_bs &&
      g_fail_bs >= 20u) {
    const UINT8 *b = (const UINT8 *)buf;

    if (ext4_rd16(b) == EXT4_EXTENT_MAGIC && ext4_rd16(b + 6u) == 0u &&
        ext4_rd16(b + 2u) == (UINT16)g_fail_entries) {
      /* Device reports the write lost and leaves the sector untouched. */
      g_arm = 0u;
      g_injected++;
      return -1;
    }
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

static UINT64 index_child(const UINT8 *e) {
  return ((UINT64)ext4_rd16(e + 8u) << 32) | ext4_rd32(e + 4u);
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

/* Build a depth-1 tree in file `ino`: inode root -> leaf L holding `nleaf`
 * extents, every one of them mapping logical block i to physical block D.
 * Returns the inode as read back from the medium. */
static void build_d1_file(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in,
                          UINT32 bs, UINT64 L, UINT64 D, UINT32 nleaf) {
  static UINT8 buf[BS_MAX];
  UINT32 leaf_max = (bs - 12u) / 12u;
  UINT32 i;

  node_header(buf, nleaf, leaf_max, 0u, &in->gen);
  for (i = 0u; i < nleaf; i++) {
    put_extent(buf + 12u + i * 12u, i, 1u, D);
  }
  ext4_csum_extent_block(fs, ino, in->gen, buf);
  CHECK(ext4_blk_write(fs, L, buf) == 0);

  in->flags |= EXT4_INODE_FLAG_EXTENTS;
  memset(in->i_block, 0, sizeof(in->i_block));
  ext4_wr16(in->i_block + 0u, EXT4_EXTENT_MAGIC);
  ext4_wr16(in->i_block + 2u, 1u);
  ext4_wr16(in->i_block + 4u, 4u);
  ext4_wr16(in->i_block + 6u, 1u);
  put_index(in->i_block + 12u, 0u, L);
  in->size = (UINT64)nleaf * bs;
  in->blocks = 2u * (bs / 512u); /* the leaf L and the data block D */
  CHECK(ext4_inode_write(fs, ino, in) == 0);
  memset(in, 0, sizeof(*in));
  CHECK(ext4_inode_read(fs, ino, in) == 0);
}

int main(int argc, char **argv) {
  static UINT8 buf[BS_MAX], snapL[BS_MAX], back[BS_MAX];
  static UINT8 payload[BS_MAX];
  ext4_fs_t fs;
  ext4_inode_t in, in2, after;
  UINT32 bs, leaf_max, keep, move;
  UINT32 ino, ino2;
  UINT64 D, L, D2, L2, free0, free1, phys;
  UINT8  root0[60], root2[60];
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
  leaf_max = (bs - 12u) / 12u;
  keep = (leaf_max + 1u) / 2u;
  move = (leaf_max + 1u) - keep;
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, leaf_max %u "
          "keep %u move %u\n", (unsigned)bs, (unsigned)fs.metadata_csum,
          (unsigned)leaf_max, (unsigned)keep, (unsigned)move);

  /* ---- case 1: the fresh leaf's write is lost ------------------------- */
  ino = ext4_creat(&fs, ROOT_INO, "split");
  CHECK(ino != 0u);
  memset(&in, 0, sizeof(in));
  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  D = alloc_blk(&fs);
  L = alloc_blk(&fs);
  CHECK(D != 0u && L != 0u);
  memset(buf, 'A', bs);
  CHECK(ext4_blk_write(&fs, D, buf) == 0);
  build_d1_file(&fs, ino, &in, bs, L, D, leaf_max);
  CHECK(ext4_blk_read(&fs, L, snapL) == 0);
  memcpy(root0, in.i_block, sizeof(root0));
  memset(payload, 'B', bs);

  free0 = fs.free_blocks;
  g_fail_bs = bs;
  g_fail_entries = move; /* the fresh leaf carries move entries */
  g_arm = 1u;
  g_injected = 0u;
  rc = ext4_write(&fs, ino, (UINT64)leaf_max * bs, payload, bs);
  CHECK(rc == -1);
  CHECK(g_injected == 1u); /* the fresh leaf was the write that failed */
  CHECK(fs.free_blocks == free0);
  {
    UINT64 before_free = free0;

    memset(&after, 0, sizeof(after));
    CHECK(ext4_inode_read(&fs, ino, &after) == 0);
    CHECK(after.size == (UINT64)leaf_max * bs);
    CHECK(after.blocks == 2u * (bs / 512u));
    CHECK(memcmp(after.i_block, root0, sizeof(root0)) == 0);
    /* The old leaf on disk was not trimmed: every original extent remains. */
    CHECK(ext4_blk_read(&fs, L, buf) == 0);
    CHECK(memcmp(buf, snapL, bs) == 0);
    CHECK(ext4_rd16(buf + 2u) == (UINT16)leaf_max);
    phys = 0u;
    CHECK(ext4_map_block(&fs, ino, &after, 0u, &phys) == 1 && phys == D);
    phys = 0u;
    CHECK(ext4_map_block(&fs, ino, &after, leaf_max - 1u, &phys) == 1 &&
          phys == D);
    phys = 0u;
    CHECK(ext4_map_block(&fs, ino, &after, leaf_max, &phys) == 0);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino, (UINT64)(leaf_max - 1u) * bs, back, bs) ==
          (INT64)bs);
    CHECK(back[0] == 'A' && back[bs - 1u] == 'A');
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino, (UINT64)(keep - 1u) * bs, back, bs) ==
          (INT64)bs);
    CHECK(back[0] == 'A');
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino, (UINT64)keep * bs, back, bs) == (INT64)bs);
    CHECK(back[0] == 'A');
    /* A real block leaked check: nothing else changed in the bitmap. */
    CHECK(fs.free_blocks == before_free);

    /* The retry, with the device behaving, completes the split. */
    g_arm = 0u;
    rc = ext4_write(&fs, ino, (UINT64)leaf_max * bs, payload, bs);
    CHECK(rc == (INT64)bs);
    CHECK(fs.free_blocks == free0 - 2u); /* fresh data block + fresh leaf */
    memset(&after, 0, sizeof(after));
    CHECK(ext4_inode_read(&fs, ino, &after) == 0);
    CHECK(after.size == (UINT64)(leaf_max + 1u) * bs);
    CHECK(after.blocks == 4u * (bs / 512u));
    CHECK(ext4_rd16(after.i_block + 2u) == 2u);
    CHECK(ext4_rd32(after.i_block + 12u) == 0u);
    CHECK(index_child(after.i_block + 12u) == L);
    CHECK(ext4_rd32(after.i_block + 24u) == keep);
    {
      UINT64 F = index_child(after.i_block + 24u);

      CHECK(F != 0u && F != L && F != D);
      CHECK(ext4_blk_read(&fs, L, buf) == 0);
      CHECK(ext4_rd16(buf + 2u) == (UINT16)keep);
      CHECK(ext4_rd16(buf + 4u) == (UINT16)leaf_max);
      CHECK(ext4_rd16(buf + 6u) == 0u);
      CHECK(ext4_rd32(buf + 12u) == 0u);
      CHECK(ext4_rd32(buf + 12u + (keep - 1u) * 12u) == keep - 1u);
      CHECK(ext4_csum_extent_block_ok(&fs, ino, after.gen, buf) == 1);
      CHECK(ext4_blk_read(&fs, F, buf) == 0);
      CHECK(ext4_rd16(buf + 2u) == (UINT16)move);
      CHECK(ext4_rd16(buf + 6u) == 0u);
      CHECK(ext4_rd32(buf + 12u) == keep);
      CHECK(ext4_rd32(buf + 12u + (move - 1u) * 12u) == leaf_max);
      CHECK(ext4_rd16(buf + 12u + (move - 1u) * 12u + 4u) == 1u);
      CHECK(ext4_csum_extent_block_ok(&fs, ino, after.gen, buf) == 1);
      phys = 0u;
      CHECK(ext4_map_block(&fs, ino, &after, keep, &phys) == 1 && phys == D);
      phys = 0u;
      CHECK(ext4_map_block(&fs, ino, &after, leaf_max - 1u, &phys) == 1 &&
            phys == D);
      phys = 0u;
      CHECK(ext4_map_block(&fs, ino, &after, leaf_max, &phys) == 1 &&
            phys != D && phys != F && phys != L);
      memset(back, 0, sizeof(back));
      CHECK(ext4_read(&fs, ino, (UINT64)leaf_max * bs, back, bs) == (INT64)bs);
      CHECK(back[0] == 'B' && back[bs - 1u] == 'B');
      memset(back, 0, sizeof(back));
      CHECK(ext4_read(&fs, ino, (UINT64)keep * bs, back, bs) == (INT64)bs);
      CHECK(back[0] == 'A' && back[bs - 1u] == 'A');
    }
  }

  /* ---- case 2: the fresh leaf lands, the trimmed old leaf's write fails */
  ino2 = ext4_creat(&fs, ROOT_INO, "split2");
  CHECK(ino2 != 0u);
  memset(&in2, 0, sizeof(in2));
  CHECK(ext4_inode_read(&fs, ino2, &in2) == 0);
  D2 = alloc_blk(&fs);
  L2 = alloc_blk(&fs);
  CHECK(D2 != 0u && L2 != 0u);
  memset(buf, 'C', bs);
  CHECK(ext4_blk_write(&fs, D2, buf) == 0);
  build_d1_file(&fs, ino2, &in2, bs, L2, D2, leaf_max);
  CHECK(ext4_blk_read(&fs, L2, snapL) == 0);
  memcpy(root2, in2.i_block, sizeof(root2));
  memset(payload, 'D', bs);
  free1 = fs.free_blocks;
  g_fail_bs = bs;
  g_fail_entries = keep; /* the trimmed old leaf carries keep entries */
  g_arm = 1u;
  g_injected = 0u;
  rc = ext4_write(&fs, ino2, (UINT64)leaf_max * bs, payload, bs);
  CHECK(rc == -1);
  CHECK(g_injected == 1u);
  CHECK(fs.free_blocks == free1);
  memset(&after, 0, sizeof(after));
  CHECK(ext4_inode_read(&fs, ino2, &after) == 0);
  CHECK(after.size == (UINT64)leaf_max * bs);
  CHECK(after.blocks == 2u * (bs / 512u));
  CHECK(memcmp(after.i_block, root2, sizeof(root2)) == 0);
  CHECK(ext4_blk_read(&fs, L2, buf) == 0);
  CHECK(memcmp(buf, snapL, bs) == 0);
  phys = 0u;
  CHECK(ext4_map_block(&fs, ino2, &after, leaf_max - 1u, &phys) == 1 &&
        phys == D2);
  phys = 0u;
  CHECK(ext4_map_block(&fs, ino2, &after, leaf_max, &phys) == 0);
  g_arm = 0u;
  rc = ext4_write(&fs, ino2, (UINT64)leaf_max * bs, payload, bs);
  CHECK(rc == (INT64)bs);
  CHECK(fs.free_blocks == free1 - 2u);
  memset(&after, 0, sizeof(after));
  CHECK(ext4_inode_read(&fs, ino2, &after) == 0);
  CHECK(ext4_rd16(after.i_block + 2u) == 2u);
  CHECK(after.size == (UINT64)(leaf_max + 1u) * bs);
  phys = 0u;
  CHECK(ext4_map_block(&fs, ino2, &after, leaf_max, &phys) == 1 &&
        phys != D2);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino2, (UINT64)leaf_max * bs, back, bs) == (INT64)bs);
  CHECK(back[0] == 'D' && back[bs - 1u] == 'D');
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino2, (UINT64)(keep - 1u) * bs, back, bs) == (INT64)bs);
  CHECK(back[0] == 'C' && back[bs - 1u] == 'C');

  /* ---- both split files still read after a remount -------------------- */
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  memset(&after, 0, sizeof(after));
  CHECK(ext4_inode_read(&fs, ino, &after) == 0);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, (UINT64)leaf_max * bs, back, bs) == (INT64)bs);
  CHECK(back[0] == 'B' && back[bs - 1u] == 'B');
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, (UINT64)(leaf_max - 1u) * bs, back, bs) ==
        (INT64)bs);
  CHECK(back[0] == 'A' && back[bs - 1u] == 'A');
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, (UINT64)keep * bs, back, bs) == (INT64)bs);
  CHECK(back[0] == 'A' && back[bs - 1u] == 'A');
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino2, (UINT64)leaf_max * bs, back, bs) == (INT64)bs);
  CHECK(back[0] == 'D' && back[bs - 1u] == 'D');
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino2, (UINT64)keep * bs, back, bs) == (INT64)bs);
  CHECK(back[0] == 'C' && back[bs - 1u] == 'C');

  fprintf(stderr, "[EXT4-SPLITFAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
