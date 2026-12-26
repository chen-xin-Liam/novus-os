/**
 * Novus OS - ext4: a 64-bit file offset past the 32-bit block number (host).
 *
 * ext4_write() turns an offset into a logical block with
 * `(UINT32)(pos / block_size)`. ext4_map_block(), blockmap_link(),
 * ext4_add_extent() and the on-disk extent format all name blocks with 32 bits,
 * but only the classic block-map branch checked how far an offset may go. On
 * an extents inode the cast silently wrapped: writing one byte at
 * ((UINT64)1 << 32) * block_size became logical block 0, overwrote the file's
 * first block, reported the byte as written and set i_size to 16 TiB - the
 * next read at offset 0 returned the "far" byte as if it had always been
 * there. A write whose last block crosses the cap was accepted whole (or half,
 * depending on how the loop wrapped) just the same.
 *
 * ext4_read() had the mirror image: once i_size is past block 2^32-1 (a
 * damaged inode, or one written by the old bug), reading at such an offset
 * cast the block number to 0 and handed back the file's first block.
 *
 * This test pins down, on a real volume formatted by ext4_format():
 *   - the far write is refused whole, size / blocks / block 0 / the free
 *     block count are untouched, and a read at the far offset is EOF;
 *   - a second file whose wrap would land in its *second* block keeps it;
 *   - a write that starts inside the last nameable block and crosses the cap
 *     is refused, not partially applied;
 *   - an offset whose off + len wraps 64 bits is refused;
 *   - a normal append after the refusals still lands;
 *   - a file whose i_size claims to reach past block 2^32-1 reads EOF at that
 *     offset instead of block 0's bytes, while the start of the file still
 *     reads correctly.
 *
 * Usage: ext4-hugeoff-selftest [--nocsum]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u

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

static UINT64 inode_size(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return (UINT64)-1;
  }
  return in.size;
}

static UINT32 inode_blocks(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0xFFFFFFFFu;
  }
  return in.blocks;
}

static long first_diff(const UINT8 *a, const UINT8 *b, UINT32 n) {
  UINT32 i;

  for (i = 0u; i < n; i++) {
    if (a[i] != b[i]) {
      return (long)i;
    }
  }
  return -1;
}

int main(int argc, char **argv) {
  static UINT8 pat1[4096];
  static UINT8 pat2[2 * 4096];
  static UINT8 back[2 * 4096];
  ext4_fs_t fs;
  UINT32    ino_w, ino_u;
  UINT32    bs;
  UINT32    free0;
  UINT64    span;
  INT64     rc;
  UINT32    i;
  int       detect = 1;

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
  CHECK(bs <= 4096u);
  span = (UINT64)0x100000000ull * bs; /* first byte past the last block */
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, span %llu\n",
          (unsigned)bs, (unsigned)fs.metadata_csum,
          (unsigned long long)span);

  for (i = 0u; i < bs; i++) {
    pat1[i] = (UINT8)(((i ^ (i >> 8) ^ (i >> 16)) * 31u + 11u) & 0xFFu);
  }
  for (i = 0u; i < 2u * bs; i++) {
    pat2[i] = (UINT8)(((i ^ (i >> 8) ^ (i >> 16)) * 37u + 3u) & 0xFFu);
  }

  ino_w = ext4_creat(&fs, ROOT_INO, "w");
  CHECK(ino_w != 0u);
  CHECK(ext4_write(&fs, ino_w, 0u, pat1, bs) == (INT64)bs);
  ino_u = ext4_creat(&fs, ROOT_INO, "u");
  CHECK(ino_u != 0u);
  CHECK(ext4_write(&fs, ino_u, 0u, pat2, 2u * bs) == (INT64)(2u * bs));
  {
    ext4_inode_t in;

    CHECK(ext4_inode_read(&fs, ino_w, &in) == 0);
    CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) != 0u);
  }

  free0 = fs.free_blocks;

  /* ---- case 1: offset ((1 << 32) * bs) would wrap onto logical block 0 --- */
  {
    UINT8 one = 0x5Au;

    rc = ext4_write(&fs, ino_w, span, &one, 1u);
    fprintf(stderr,
            "case 1: far write returned %lld, size %llu, blocks %u, free %u "
            "(was %u)\n",
            (long long)rc, (unsigned long long)inode_size(&fs, ino_w),
            (unsigned)inode_blocks(&fs, ino_w), (unsigned)fs.free_blocks,
            (unsigned)free0);
    CHECK(rc == -1);
    CHECK(inode_size(&fs, ino_w) == (UINT64)bs);
    CHECK(inode_blocks(&fs, ino_w) == bs / 512u);
    CHECK(fs.free_blocks == free0);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_w, 0u, back, bs) == (INT64)bs);
    CHECK(first_diff(back, pat1, bs) < 0);
    /* The offset the old code wrapped is past EOF: a read there is empty. */
    CHECK(ext4_read(&fs, ino_w, span, back, 16u) == 0);
    CHECK(ext4_read(&fs, ino_w, span + 1u, back, 16u) == 0);
  }

  /* ---- case 2: ((1 << 32) + 1) * bs + 17 wraps into block 1 --------------- */
  {
    UINT8 four[4] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };

    rc = ext4_write(&fs, ino_u, (UINT64)0x100000001ull * bs + 17u, four, 4u);
    fprintf(stderr,
            "case 2: far write returned %lld, size %llu, blocks %u, free %u\n",
            (long long)rc, (unsigned long long)inode_size(&fs, ino_u),
            (unsigned)inode_blocks(&fs, ino_u), (unsigned)fs.free_blocks);
    CHECK(rc == -1);
    CHECK(inode_size(&fs, ino_u) == (UINT64)(2u * bs));
    CHECK(inode_blocks(&fs, ino_u) == (2u * bs) / 512u);
    CHECK(fs.free_blocks == free0);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_u, 0u, back, 2u * bs) == (INT64)(2u * bs));
    CHECK(first_diff(back, pat2, 2u * bs) < 0);
  }

  /* ---- case 3: a write straddling the last nameable block is refused whole */
  {
    UINT8 eight[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    UINT64 straddle = span - 4u;

    rc = ext4_write(&fs, ino_w, straddle, eight, 8u);
    fprintf(stderr, "case 3: straddle write returned %lld, size %llu\n",
            (long long)rc, (unsigned long long)inode_size(&fs, ino_w));
    CHECK(rc == -1);
    CHECK(inode_size(&fs, ino_w) == (UINT64)bs);
    CHECK(inode_blocks(&fs, ino_w) == bs / 512u);
    CHECK(fs.free_blocks == free0);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_w, 0u, back, bs) == (INT64)bs);
    CHECK(first_diff(back, pat1, bs) < 0);
  }

  /* ---- case 4: off + len wrapping 64 bits is refused --------------------- */
  {
    UINT8 eight[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    rc = ext4_write(&fs, ino_w, ~(UINT64)0u - 3u, eight, 8u);
    CHECK(rc == -1);
    CHECK(inode_size(&fs, ino_w) == (UINT64)bs);
    CHECK(fs.free_blocks == free0);
  }

  /* ---- case 5: the file still takes a normal append afterwards ----------- */
  rc = ext4_write(&fs, ino_w, bs, pat1, bs);
  CHECK(rc == (INT64)bs);
  CHECK(inode_size(&fs, ino_w) == (UINT64)(2u * bs));
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino_w, 0u, back, 2u * bs) == (INT64)(2u * bs));
  CHECK(memcmp(back, pat1, bs) == 0);
  CHECK(memcmp(back + bs, pat1, bs) == 0);
  free0 = fs.free_blocks; /* w now owns two blocks, u two */

  /* ---- case 6: a damaged i_size past block 2^32-1 reads EOF at the far off */
  {
    ext4_inode_t in;
    UINT64       big = span + 2u * bs;

    CHECK(ext4_inode_read(&fs, ino_w, &in) == 0);
    in.size = big;
    CHECK(ext4_inode_write(&fs, ino_w, &in) == 0);
    CHECK(inode_size(&fs, ino_w) == big);

    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_w, span, back, 16u) == 0);
    CHECK(ext4_read(&fs, ino_w, span + bs - 8u, back, 16u) == 0);

    /* The start of the file still reads its own bytes. */
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_w, 0u, back, 16u) == 16);
    CHECK(memcmp(back, pat1, 16u) == 0);
    /* And a read that starts inside the file but runs past the cap is cut at
     * the cap instead of wrapping into block 0. */
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_w, bs, back, bs) == (INT64)bs);
    CHECK(memcmp(back, pat1, bs) == 0);
    /* A read that straddles the cap is cut at the cap (8 bytes, a hole)
     * instead of wrapping the block number into block 0. */
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino_w, span - 8u, back, 16u) == 8);
    for (i = 0u; i < 8u; i++) {
      CHECK(back[i] == 0u);
    }

    /* Put the real size back and clean up. */
    CHECK(ext4_inode_read(&fs, ino_w, &in) == 0);
    in.size = (UINT64)(2u * bs);
    CHECK(ext4_inode_write(&fs, ino_w, &in) == 0);
    CHECK(inode_size(&fs, ino_w) == (UINT64)(2u * bs));
    CHECK(fs.free_blocks == free0);
  }

  /* ---- and the accounting is on the medium, not just in memory ----------- */
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  {
    /* fs.free_blocks counts blocks: w owns two, u owns two. */
    UINT32 base = free0 + 4u;

    CHECK(fs.free_blocks == free0);
    CHECK(ext4_unlink(&fs, ROOT_INO, "w") == 0);
    CHECK(ext4_unlink(&fs, ROOT_INO, "u") == 0);
    fprintf(stderr, "remount: free %u, after unlink %u (started at %u)\n",
            (unsigned)free0, (unsigned)fs.free_blocks, (unsigned)base);
    CHECK(fs.free_blocks == base);
  }

  fprintf(stderr, "[EXT4-HUGEOFF] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
