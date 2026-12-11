/* Host-side check for "a completely full volume still mounts again".
 *
 * Filling a 4 MiB system volume one block at a time runs the WAL ring round
 * roughly a hundred times, so the tail has to be reclaimed continuously and
 * every redo record is written across the ring wrap at least once.  What the
 * image looks like afterwards is what a machine that just installed its last
 * app and was switched off sees on the next boot.
 *
 * The check was added after the earlier host scripts modelled the block
 * device with
 *
 *     block + count > BLOCKS      // count is in SECTORS, block is a BLOCK
 *
 * which rejected every access to the last eight blocks of the fake disk: the
 * highest data blocks could never be written, so "does the FS survive a full
 * volume" was never actually tested, and the failing writes looked like WAL
 * corruption on the following mount.  The stub below converts the request to
 * a block span first, and this run asserts that the last block of the device
 * is readable and writable through it.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u /* 4 MiB */
#define MIN_EXPECT_BLOCKS 700u

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 bad_device_calls; /* requests the stub refused as out of range */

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

/* `count` is a sector count, `sector` a sector offset: the span in blocks is
 * ceil(count / sectors_per_block), not `count`. */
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

/* Content of block `i` of the big file: unique per block so a mapping bug
 * cannot hide behind repeated data. */
static void fill_block(UINT8 *buf, UINT64 i) {
  for (UINT32 q = 0; q < NOVUSFS_BLOCK_SIZE; q++) {
    buf[q] = (UINT8)((q * 7u + i * 13u) & 0xFFu);
  }
}

/* Returns the number of blocks that did not read back correctly. */
static UINT64 verify_all(UINT32 ino, UINT64 nblocks) {
  UINT8 got[NOVUSFS_BLOCK_SIZE];
  UINT8 want[NOVUSFS_BLOCK_SIZE];
  UINT64 bad = 0;

  for (UINT64 i = 0; i < nblocks; i++) {
    fill_block(want, i);
    if (novusfs_read(&fs, ino, (UINT32)(i * NOVUSFS_BLOCK_SIZE), got,
                     NOVUSFS_BLOCK_SIZE) != (INT64)NOVUSFS_BLOCK_SIZE ||
        memcmp(got, want, NOVUSFS_BLOCK_SIZE) != 0) {
      if (bad == 0u) {
        fprintf(stderr, "  first bad block: %llu\n", (unsigned long long)i);
      }
      bad++;
    }
  }
  return bad;
}

int main(void) {
  blkdev_t dev = {
    .name = "fullvol", .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT8 blk[NOVUSFS_BLOCK_SIZE];
  UINT32 ino, probe;
  UINT64 free0, wrote = 0, free_after_unlink;
  novusfs_inode_t in;

  CHECK(novusfs_format(&fs, &dev) == 0);
  /* format() leaves the volume mounted; mount() refuses a live session so
   * the scratch buffers of the first one cannot be dropped on the floor. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 != 0u);

  /* The stub has to be able to reach the very last block; the old
   * `block + count` test could not. */
  memset(blk, 0xA5, sizeof(blk));
  CHECK(novusfs_write_block(&fs, BLOCKS - 1u, blk) == 0);
  memset(blk, 0, sizeof(blk));
  CHECK(novusfs_read_block(&fs, BLOCKS - 1u, blk) == 0);
  CHECK(blk[0] == 0xA5u && blk[NOVUSFS_BLOCK_SIZE - 1u] == 0xA5u);
  /* A request that really is past the end still has to fail. */
  memset(blk, 0, sizeof(blk));
  CHECK(novusfs_write_block(&fs, BLOCKS, blk) != 0);

  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "fill.bin");
  CHECK(ino != 0u);
  for (;;) {
    INT64 w;

    fill_block(blk, wrote);
    w = novusfs_write(&fs, ino, (UINT32)(wrote * NOVUSFS_BLOCK_SIZE), blk,
                      NOVUSFS_BLOCK_SIZE);
    if (w != (INT64)NOVUSFS_BLOCK_SIZE) {
      break;
    }
    wrote++;
  }
  CHECK(wrote >= MIN_EXPECT_BLOCKS);
  CHECK(novusfs_balloc_free_count(&fs) == 0u);
  printf("[FULLVOL] filled %llu blocks, free=%llu\n", (unsigned long long)wrote,
         (unsigned long long)novusfs_balloc_free_count(&fs));

  /* Nothing above was lost on the way out of the WAL. */
  CHECK(verify_all(ino, wrote) == 0u);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == wrote * NOVUSFS_BLOCK_SIZE);
  CHECK(bad_device_calls == 0u);

  /* The headline: a full volume comes back up. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == 0u);
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "fill.bin") == ino);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == wrote * NOVUSFS_BLOCK_SIZE);
  CHECK(verify_all(ino, wrote) == 0u);
  CHECK(bad_device_calls == 0u);

  /* And a full volume is still usable: deleting the file returns its blocks
   * and the next create/write works again. */
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "fill.bin") == 0);
  free_after_unlink = novusfs_balloc_free_count(&fs);
  CHECK(free_after_unlink + 4u >= free0);
  probe = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "after.bin");
  CHECK(probe != 0u);
  fill_block(blk, 999u);
  CHECK(novusfs_write(&fs, probe, 0u, blk, NOVUSFS_BLOCK_SIZE) ==
        (INT64)NOVUSFS_BLOCK_SIZE);
  CHECK(novusfs_read(&fs, probe, 0u, blk, NOVUSFS_BLOCK_SIZE) ==
        (INT64)NOVUSFS_BLOCK_SIZE);
  {
    UINT8 want[NOVUSFS_BLOCK_SIZE];

    fill_block(want, 999u);
    CHECK(memcmp(blk, want, NOVUSFS_BLOCK_SIZE) == 0);
  }
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "after.bin") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_after_unlink);
  CHECK(bad_device_calls == 0u);

  printf("[FULLVOL-TEST] %u checks, %u failures\n", checks, failures);
  novusfs_unmount(&fs);
  return failures != 0u ? 1 : 0;
}
