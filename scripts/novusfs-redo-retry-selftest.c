/* Host-side check: a commit whose redo cannot be written must not retire the
 * ring that holds the only copy of those bytes.
 *
 * novusfs_wal_commit() appends the commit marker, publishes the ring, and only
 * then writes the records onto their home blocks. The marker is already on the
 * medium at that point, so the transaction IS committed: whatever the redo
 * could not write has to stay in the ring for the next mount to finish.
 *
 * The redo walk used to break on the first failed record and the commit then
 * retired the tail in the same call. That dropped the one copy of the bytes
 * that had not made it, the caller had already been told "committed", and a
 * later mount had nothing left to replay - the home block simply kept its old
 * contents. Half of a rewrite could be lost with no error anywhere.
 *
 * This check drives three cases against a medium that fails writes to one
 * chosen block:
 *   A. the failure is transient (the retry inside the commit answers): the
 *      new bytes must be readable immediately, and the ring must be retired;
 *   B. the block keeps failing: the commit still reports success (it is
 *      committed), the ring must still hold the group, and a remount after the
 *      device recovers must finish the redo so the file reads back correctly;
 *   C. the same for truncate(), whose commit depends on the home inode: it
 *      must report success, keep the group, and a remount must leave a
 *      zero-length file whose blocks are back in the bitmap.
 *
 * Build/run: scripts/novusfs-redo-retry-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"

#define BLOCKS 1024u /* 4 MiB */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define NFILE_BLOCKS 3u
#define FILE_LEN (NFILE_BLOCKS * NOVUSFS_BLOCK_SIZE)

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 base[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 data[FILE_LEN];
static UINT8 back[FILE_LEN];
static novusfs_fs_t fs;
static UINT32 checks, failures;

static UINT64 fail_block; /* the block whose writes fail, 0 == none */
static UINT32 fail_left;  /* how many of those writes still fail */
static UINT32 fail_fired;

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

  if (count == 0u || sector % SEC != 0) {
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  return first + span <= BLOCKS;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *bufout) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(bufout, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *bufin) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  if (fail_block != 0u && block == fail_block && fail_left != 0u) {
    fail_left--;
    fail_fired++;
    return -1;
  }
  memcpy(medium[block], bufin, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *d, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *d++;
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
  UINT64 i;

  for (i = 0; i + run_len <= bits; i++) {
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

VOID novus_rs_sha256(const UINT8 *d, UINT64 len, UINT8 *out) {
  (void)d;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* ------------------------------------------------------------------ */

static void pattern(UINT8 *dst, UINT64 len, UINT32 salt) {
  UINT64 i;

  for (i = 0; i < len; i++) {
    dst[i] = (UINT8)((i * 29u + (i >> 5) + salt * 7u) & 0xFFu);
  }
}

static int file_is(UINT32 ino, UINT32 salt) {
  UINT8 want[FILE_LEN];

  pattern(want, FILE_LEN, salt);
  memset(back, 0, sizeof(back));
  if (novusfs_read(&fs, ino, 0, back, FILE_LEN) != (INT64)FILE_LEN) {
    return 0;
  }
  return memcmp(back, want, (size_t)FILE_LEN) == 0;
}

static void restore_base(void) {
  memcpy(medium, base, sizeof(medium));
}

int main(void) {
  blkdev_t dev = {
    .name = "redoretry", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT32 ino;
  UINT64 inode_blk;
  UINT64 free_before;
  INT64 rc;
  UINT32 i;

  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, &dev) != 0) {
    printf("[REDO-RETRY-TEST] format failed\n");
    return 1;
  }
  novusfs_unmount(&fs);
  memcpy(base, medium, sizeof(base));

  /* ---- A: a single failed write is healed by the retry in the commit ---- */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[REDO-RETRY-TEST] mount failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  pattern(data, FILE_LEN, 1u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);

  {
    novusfs_inode_t in;

    CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
    fail_block = in.dblock[1]; /* the middle block of the rewrite */
  }
  CHECK(fail_block != 0u);
  fail_left = 1u;
  fail_fired = 0u;
  pattern(data, FILE_LEN, 2u);
  rc = novusfs_write(&fs, ino, 0, data, FILE_LEN);
  fail_block = 0u;
  fail_left = 0u;
  CHECK(rc == (INT64)FILE_LEN);
  CHECK(fail_fired == 1u);
  /* The retry inside the commit put the block home, so the session already
   * reads the new image and the ring is free again. */
  CHECK(file_is(ino, 2u));
  CHECK(novusfs_wal_used_bytes(&fs) == 0u);
  novusfs_unmount(&fs);

  /* ---- B: a block that keeps failing leaves the group for the remount ---- */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[REDO-RETRY-TEST] mount failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  pattern(data, FILE_LEN, 1u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
  {
    novusfs_inode_t in;

    CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
    fail_block = in.dblock[1];
  }
  CHECK(fail_block != 0u);
  fail_left = 10u; /* more than the commit tries, so every attempt fails */
  fail_fired = 0u;
  pattern(data, FILE_LEN, 2u);
  rc = novusfs_write(&fs, ino, 0, data, FILE_LEN);
  CHECK(rc == -1);              /* the home blocks are not the new image yet */
  CHECK(fail_fired >= 2u);      /* the commit retried instead of giving up */
  /* The marker is durable but the block is not, so the ring has to hold the
   * group: dropping it here was the bug. */
  CHECK(novusfs_wal_used_bytes(&fs) != 0u);
  CHECK(fs.wal_redo_pending != 0u);
  /* In-session the middle block is still the old image - that is exactly the
   * state the ring is being kept for. */
  CHECK(!file_is(ino, 2u));
  fail_block = 0u;
  fail_left = 0u;
  novusfs_unmount(&fs);

  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[REDO-RETRY-TEST] remount failed\n");
    return 1;
  }
  /* Recovery replayed the kept group: the whole rewrite is home now. */
  CHECK(file_is(ino, 2u));
  novusfs_unmount(&fs);

  /* ---- C: truncate's commit depends on the home inode the same way ---- */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[REDO-RETRY-TEST] mount failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  pattern(data, FILE_LEN, 3u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
  free_before = novusfs_balloc_free_count(&fs);
  /* The home address of this inode: the truncate's records stage a new image
   * of it, and only the redo writes that block. */
  inode_blk = fs.sb.inode_tbl_start +
              ((UINT64)ino * sizeof(novusfs_inode_t)) / NOVUSFS_BLOCK_SIZE;
  fail_block = inode_blk;
  fail_left = 10u;
  fail_fired = 0u;
  rc = novusfs_truncate(&fs, ino);
  CHECK(rc == -1); /* the home inode still names the blocks */
  CHECK(fail_fired >= 2u);
  CHECK(novusfs_wal_used_bytes(&fs) != 0u);
  CHECK(fs.wal_redo_pending != 0u);
  fail_block = 0u;
  fail_left = 0u;
  novusfs_unmount(&fs);

  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[REDO-RETRY-TEST] remount failed\n");
    return 1;
  }
  {
    UINT64 size = 1u;

    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == 0u);
    CHECK(novusfs_balloc_free_count(&fs) == free_before + NFILE_BLOCKS);
  }
  /* A normal commit drains what is left and retires the ring. */
  CHECK(novusfs_creat(&fs, fs.sb.root_inode, "g") != 0u);
  CHECK(novusfs_wal_used_bytes(&fs) == 0u);
  for (i = 0; i < 4u; i++) { /* the freed blocks are allocatable again */
    UINT64 b = novusfs_balloc_alloc(&fs);

    CHECK(b != 0u);
    if (b != 0u) {
      novusfs_balloc_free(&fs, b);
    }
  }
  novusfs_unmount(&fs);

  printf("[REDO-RETRY-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
