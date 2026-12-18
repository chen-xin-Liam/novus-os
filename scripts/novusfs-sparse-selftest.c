/* Host-side check for "a write into a brand new block reads back its holes as
 * zeros".
 *
 * novusfs_inode_bmap(alloc=1) hands out a data block without clearing it -
 * only the indirect blocks are zeroed eagerly (inode.c). A partial write
 * therefore used to copy the request into the block and then zero just the
 * bytes *after* it, on the theory that everything past EOF is a hole. The
 * bytes *before* the request were left alone, and they are inside the new file
 * size, so they came back through the mapping instead of through the sparse
 * hole path:
 *
 *     /a> printf DATA > /a b           (open, write at offset 10, 4 bytes)
 *     /a> cat /a b                     -> 10 bytes of the previous owner of
 *                                         that block, then "DATA"
 *
 * The same held for novusfs_write_direct(), the path big assets take. The
 * medium below is filled with 0xA5 before the volume is formatted, so every
 * data block the allocator hands out starts out dirty and a prefix that is not
 * cleared is impossible to miss.
 *
 * Installed as its own host test because the existing NovusFS scripts all
 * write from offset 0, where "clear the tail" happens to be the whole job.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novusfs.h"
#include "errno.h"

#define BLOCKS 256u
#define FILE_MAX (3u * NOVUSFS_BLOCK_SIZE)

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 bad_device_calls;
static UINT8 want[FILE_MAX];
static UINT8 got[FILE_MAX];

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

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % NOVUSFS_SECTORS_PER_BLOCK != 0) {
    bad_device_calls++;
    return 0;
  }
  first = sector / NOVUSFS_SECTORS_PER_BLOCK;
  span = ((UINT64)count + NOVUSFS_SECTORS_PER_BLOCK - 1u) /
         NOVUSFS_SECTORS_PER_BLOCK;
  if (first + span > BLOCKS) {
    bad_device_calls++;
    return 0;
  }
  return 1;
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

VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  (void)data;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* Apply a write to the expected image the way the file is supposed to behave:
 * anything between the old end and the first written byte is a hole and reads
 * as zero. */
static void want_write(UINT64 off, const char *bytes, UINT64 *size) {
  UINT64 len = (UINT64)strlen(bytes);

  if (off > *size) {
    memset(want + *size, 0, off - *size);
  }
  memcpy(want + off, bytes, len);
  if (off + len > *size) {
    *size = off + len;
  }
}

/* Compare the whole file against `want`, byte for byte. */
static void expect_file(UINT32 ino, UINT64 size, const char *what) {
  UINT64 dirty = 0;
  UINT64 i;
  INT64 r;
  novusfs_inode_t in;

  memset(got, 0x5A, sizeof(got));
  r = novusfs_read(&fs, ino, 0u, got, size);
  checks++;
  if (r != (INT64)size) {
    fprintf(stderr, "FAIL %s: read %lld of %llu\n", what, (long long)r,
            (unsigned long long)size);
    failures++;
    return;
  }
  checks++;
  if (novusfs_inode_read(&fs, ino, &in) != 0 || (UINT64)in.size != size) {
    fprintf(stderr, "FAIL %s: size is %u, expected %llu\n", what, in.size,
            (unsigned long long)size);
    failures++;
    return;
  }
  for (i = 0; i < size; i++) {
    if (got[i] != want[i]) {
      dirty++;
    }
  }
  checks++;
  if (dirty != 0u) {
    UINT64 n;

    fprintf(stderr,
            "FAIL %s: %llu of %llu bytes are not what the file should hold\n",
            what, (unsigned long long)dirty, (unsigned long long)size);
    for (i = 0, n = 0; i < size && n < 32u; i++) {
      if (got[i] != want[i] && n < 32u) {
        fprintf(stderr, "  [%llu] want %02X got %02X\n",
                (unsigned long long)i, want[i], got[i]);
        n++;
      }
    }
    failures++;
  }
}

int main(void) {
  blkdev_t dev = {
    .name = "sparse", .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT32 sparse, direct;
  UINT64 free0;
  UINT64 size = 0;

  /* Every block the allocator can hand out is dirty before the volume exists,
   * which is exactly the state of a ramdisk after a previous tenant. */
  memset(medium, 0xA5, sizeof(medium));
  memset(want, 0, sizeof(want));

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 != 0u);

  /* 1. One write at offset 10 of an empty file: [0,10) is a hole. */
  sparse = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "sparse.bin");
  CHECK(sparse != 0u);
  CHECK(novusfs_write(&fs, sparse, 10u, "DATA", 4u) == 4);
  want_write(10u, "DATA", &size);
  expect_file(sparse, size, "write at offset 10");

  /* 2. Extending the same (already allocated) block: the gap between the old
   *    end and the new bytes is a hole too, and the old bytes stay put. */
  CHECK(novusfs_write(&fs, sparse, 100u, "END", 3u) == 3);
  want_write(100u, "END", &size);
  expect_file(sparse, size, "extend inside a live block");

  /* 3. Overwriting the head of that block keeps everything else. */
  CHECK(novusfs_write(&fs, sparse, 0u, "AB", 2u) == 2);
  want_write(0u, "AB", &size);
  expect_file(sparse, size, "rewrite the head");

  /* 4. The same in a second block, allocated by the sparse write itself. */
  CHECK(novusfs_write(&fs, sparse, NOVUSFS_BLOCK_SIZE + 20u, "XYZ", 3u) == 3);
  want_write(NOVUSFS_BLOCK_SIZE + 20u, "XYZ", &size);
  expect_file(sparse, size, "sparse write into a second block");

  /* 5. write_direct() - the no-WAL path used for multi-megabyte assets - has
   *    the same prefix rule. It reports the byte count, not 0. */
  memset(want, 0, sizeof(want));
  size = 0;
  direct = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "direct.bin");
  CHECK(direct != 0u);
  CHECK(novusfs_write_direct(&fs, direct, 5u, "XY", 2u) == 2);
  want_write(5u, "XY", &size);
  expect_file(direct, size, "write_direct at offset 5");

  /* 6. All of it survives a remount, so the WAL carried the cleared blocks. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  memset(want, 0, sizeof(want));
  size = 0;
  want_write(0u, "AB", &size);
  want_write(10u, "DATA", &size);
  want_write(100u, "END", &size);
  want_write(NOVUSFS_BLOCK_SIZE + 20u, "XYZ", &size);
  expect_file(sparse, size, "sparse.bin after remount");
  memset(want, 0, sizeof(want));
  size = 0;
  want_write(5u, "XY", &size);
  expect_file(direct, size, "direct.bin after remount");
  /* Two data blocks for sparse.bin, one for direct.bin, and nothing else. */
  CHECK(novusfs_balloc_free_count(&fs) == free0 - 3u);

  CHECK(bad_device_calls == 0u);
  printf("[SPARSE-TEST] %u checks, %u failures\n", checks, failures);
  novusfs_unmount(&fs);
  return failures != 0u ? 1 : 0;
}
