/* Host-side check for shrinking a file through novusfs_replace_tail.
 *
 * A shorter rewrite must hand the tail blocks back to the bitmap. If it does
 * not, the volume silently loses one block per shrunk block: nothing names
 * those blocks, and the allocator can never pick them again. The visible
 * symptom on an 8 MiB system partition is "the update staging banks ate the
 * disk after a few updates".
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 4096u
#define BIG_BYTES (640u * NOVUSFS_BLOCK_SIZE) /* past the single-indirect ceiling */
#define MID_BYTES (200u * 1024u)
#define SHRUNK_BYTES 65536u
#define SMALL_BYTES (10u * NOVUSFS_BLOCK_SIZE)
#define CHUNK NOVUSFS_BLOCK_SIZE /* what novu's replace_file hands the FS per call */

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 big[BIG_BYTES];
static novusfs_fs_t fs;
static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

/* `count` is a SECTOR count, `sector` a sector offset: the block span is
 * ceil(count / sectors_per_block). Adding `count` to a block index (the old
 * form) rejected every access to the last sectors_per_block-1 blocks, so no
 * host run could ever reach the end of the fake disk. */
static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % NOVUSFS_SECTORS_PER_BLOCK != 0) {
    return 0;
  }
  first = sector / NOVUSFS_SECTORS_PER_BLOCK;
  span = ((UINT64)count + NOVUSFS_SECTORS_PER_BLOCK - 1u) /
         NOVUSFS_SECTORS_PER_BLOCK;
  return first + span <= BLOCKS;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium[block], buf, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;
  while (len-- != 0) {
    UINT32 bit;
    crc ^= *buf++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

/* The bitmap primitives the allocator uses. */
VOID novus_rs_bitmap_set(UINT8 *bitmap, UINT64 idx) {
  bitmap[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}

INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *bitmap, UINT64 bits,
                                           UINT64 run_len) {
  for (UINT64 i = 0; i + run_len <= bits; i++) {
    UINT64 j = 0;
    while (j < run_len &&
           ((bitmap[(i + j) / 8u] >> ((i + j) % 8u)) & 1u) == 0u) {
      j++;
    }
    if (j == run_len) {
      return (INT64)i;
    }
  }
  return -1;
}

/* Merkle hashes are linked in but never needed by this test. */
VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  (void)data;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

static void fill(UINT8 *buf, UINT32 len, UINT32 seed) {
  for (UINT32 i = 0; i < len; i++) {
    buf[i] = (UINT8)((i * 7u + seed) & 0xFFu);
  }
}

static UINT64 blocks_of(UINT32 bytes) {
  return (bytes + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE;
}

/* Write like novu's replace_file: one small call at a time, because the WAL
 * ring cannot hold a megabyte-sized transaction. */
static int put_at(UINT32 ino, UINT32 at, const UINT8 *buf, UINT32 len) {
  UINT32 off = 0;

  while (off < len) {
    UINT32 n = len - off > CHUNK ? CHUNK : len - off;
    if (novusfs_write(&fs, ino, at + off, buf + off, n) != (INT64)n) {
      return -1;
    }
    off += n;
  }
  return 0;
}

/* Every block the files name has to be exactly what the bitmap holds:
 * that is the invariant a leak breaks. */
static void expect_free(UINT64 free0, const UINT32 *inos, UINT32 n, int line) {
  UINT64 used = 0;

  for (UINT32 i = 0; i < n; i++) {
    novusfs_inode_t in;

    if (inos[i] != 0u && novusfs_inode_read(&fs, inos[i], &in) == 0) {
      used += in.blocks;
    }
  }
  checks++;
  if (novusfs_balloc_free_count(&fs) != free0 - used) {
    fprintf(stderr, "FAIL line %d: free=%llu, free0-used=%llu (used=%llu)\n",
            line, (unsigned long long)novusfs_balloc_free_count(&fs),
            (unsigned long long)(free0 - used), (unsigned long long)used);
    failures++;
  }
}

/* Read the whole file back and compare it with `want`. */
static void expect_content(UINT32 ino, const UINT8 *want, UINT32 len,
                           int line) {
  UINT8 *got = malloc(len != 0u ? len : 1u);
  novusfs_inode_t in;

  checks++;
  if (got == NULL || novusfs_inode_read(&fs, ino, &in) != 0 || in.size != len ||
      novusfs_read(&fs, ino, 0, got, len) != (INT64)len ||
      memcmp(got, want, len) != 0) {
    fprintf(stderr, "FAIL line %d: content/size mismatch\n", line);
    failures++;
  }
  free(got);
}

int main(void) {
  blkdev_t dev = {
    .name = "trim-test", .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT8 one = 0xAB;
  UINT8 *round;
  UINT32 big_ino, mid_ino;
  UINT64 free0, free1, free2, shrink_freed = 0;

  fill(big, BIG_BYTES, 3u);
  memset(medium, 0, sizeof(medium));
  CHECK(novusfs_format(&fs, &dev) == 0);
  /* format() leaves the volume mounted; mount() refuses a live session so
   * the scratch buffers of the first one cannot be dropped on the floor. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);

  /* 512 KiB file: uses the double-indirect level on this geometry. */
  free0 = novusfs_balloc_free_count(&fs);
  big_ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "big.bin");
  CHECK(big_ino != 0u);
  CHECK(put_at(big_ino, 0u, big, BIG_BYTES) == 0);
  free1 = novusfs_balloc_free_count(&fs);
  {
    UINT32 live[1] = {big_ino};
    novusfs_inode_t in;

    CHECK(novusfs_inode_read(&fs, big_ino, &in) == 0);
    CHECK(in.size == BIG_BYTES);
    CHECK(in.blocks >= blocks_of(BIG_BYTES));
    CHECK(in.diblk != 0u);
    expect_free(free0, live, 1u, __LINE__);
  }
  expect_content(big_ino, big, BIG_BYTES, __LINE__);

  /* Shrink to 64 KiB: the tail blocks and both indirect levels go. */
  CHECK(novusfs_replace_tail(&fs, big_ino, SHRUNK_BYTES, &one, 0u) == 0);
  free2 = novusfs_balloc_free_count(&fs);
  shrink_freed = free2 - free1;
  CHECK(shrink_freed >= blocks_of(BIG_BYTES) - blocks_of(SHRUNK_BYTES));
  {
    UINT32 live[1] = {big_ino};

    expect_free(free0, live, 1u, __LINE__);
  }
  expect_content(big_ino, big, SHRUNK_BYTES, __LINE__);
  {
    novusfs_inode_t in;
    CHECK(novusfs_inode_read(&fs, big_ino, &in) == 0);
    CHECK(in.size == SHRUNK_BYTES);
    CHECK(in.blocks == blocks_of(SHRUNK_BYTES) + 1u);
    CHECK(in.iblk != 0u && in.diblk == 0u);
    CHECK(novusfs_read(&fs, big_ino, SHRUNK_BYTES, &one, 1u) == 0);
  }

  /* The freed space is really free: a second file of that size fits. */
  {
    UINT32 fill_ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "fill.bin");

    CHECK(fill_ino != 0u);
    round = malloc(BIG_BYTES - SHRUNK_BYTES);
    CHECK(round != NULL);
    fill(round, BIG_BYTES - SHRUNK_BYTES, 9u);
    CHECK(put_at(fill_ino, 0u, round, BIG_BYTES - SHRUNK_BYTES) == 0);
    expect_content(fill_ino, round, BIG_BYTES - SHRUNK_BYTES, __LINE__);
    free(round);
    CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "fill.bin") == 0);
    CHECK(novusfs_balloc_free_count(&fs) == free2);
    {
      UINT32 live[1] = {big_ino};

      expect_free(free0, live, 1u, __LINE__);
    }
  }

  /* Growing past the old end again must allocate cleanly, not reuse a
   * stale pointer the trim left behind. */
  {
    UINT32 again = MID_BYTES;

    CHECK(put_at(big_ino, SHRUNK_BYTES, big + SHRUNK_BYTES,
                     again - SHRUNK_BYTES) == 0);
    expect_content(big_ino, big, again, __LINE__);
    {
      UINT32 live[1] = {big_ino};

      expect_free(free0, live, 1u, __LINE__);
    }
  }

  /* Single-indirect case: 200 KiB shrunk to 10 blocks keeps iblk alive. */
  free1 = novusfs_balloc_free_count(&fs);
  mid_ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "mid.bin");
  CHECK(mid_ino != 0u);
  CHECK(put_at(mid_ino, 0u, big, MID_BYTES) == 0);
  CHECK(novusfs_replace_tail(&fs, mid_ino, SMALL_BYTES, &one, 0u) == 0);
  free2 = novusfs_balloc_free_count(&fs);
  CHECK(free2 < free1);
  {
    UINT32 live[2] = {big_ino, mid_ino};

    expect_free(free0, live, 2u, __LINE__);
  }
  expect_content(mid_ino, big, SMALL_BYTES, __LINE__);
  {
    novusfs_inode_t in;
    CHECK(novusfs_inode_read(&fs, mid_ino, &in) == 0);
    CHECK(in.iblk != 0u);
    CHECK(in.blocks >= blocks_of(SMALL_BYTES));
    CHECK(in.blocks <= blocks_of(SMALL_BYTES) + 1u);
  }

  /* Empty file: every block goes, size becomes 0. */
  CHECK(novusfs_replace_tail(&fs, mid_ino, 0u, &one, 0u) == 0);
  {
    UINT32 live[2] = {big_ino, mid_ino};

    expect_free(free0, live, 2u, __LINE__);
  }
  {
    novusfs_inode_t in;
    CHECK(novusfs_inode_read(&fs, mid_ino, &in) == 0);
    CHECK(in.size == 0u && in.blocks == 0u);
    CHECK(in.iblk == 0u && in.diblk == 0u);
  }

  /* Everything above has to survive a remount: the bitmap and the inode
   * table are what the next boot reads. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  {
    UINT32 live[2] = {big_ino, mid_ino};

    expect_free(free0, live, 2u, __LINE__);
  }
  expect_content(big_ino, big, MID_BYTES, __LINE__);
  {
    novusfs_inode_t in;
    CHECK(novusfs_inode_read(&fs, mid_ino, &in) == 0);
    CHECK(in.size == 0u);
  }
  novusfs_unmount(&fs);

  printf("[TRIM-TEST] %u checks, %u failures, shrink %u -> %u bytes freed "
         "%llu blocks, free=%llu of %u blocks\n",
         checks, failures, (unsigned)BIG_BYTES, (unsigned)SHRUNK_BYTES,
         (unsigned long long)shrink_freed, (unsigned long long)free0,
         (unsigned)BLOCKS);
  return failures != 0;
}
