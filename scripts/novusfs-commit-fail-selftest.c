/* Host-side check: a transaction that fails must not leave its bitmap edits
 * behind in the cache.
 *
 * The allocation bitmap is staged: a transaction's frees and allocations only
 * touch a cached image, which is folded into the log and written home as part
 * of the commit. That is what makes "inode stops naming the blocks" and "the
 * bitmap offers them again" one step.
 *
 * The failure paths were the hole. When the commit could not append its marker
 * (or could not publish the ring), the transaction was dropped - but the cache
 * kept the staged image and, worse, the bookkeeping had already marked it
 * clean. The next direct bitmap write (the very next allocation outside a
 * transaction) then carried those edits to the medium: a block freed by a
 * transaction that never committed became free on disk while the inode that
 * still names it stayed exactly as it was. Two owners, one block.
 *
 * This check fails the device at every write of a truncate, one at a time, and
 * requires each failure to leave one of two consistent states:
 *   - the call reported success: size 0, and exactly the file's blocks back in
 *     the bitmap;
 *   - the call reported failure: the file still has its bytes, every block it
 *     names is still marked used, nothing was released, and a following
 *     allocation does not hand out any of those blocks.
 *
 * Build/run: scripts/novusfs-commit-fail-selftest.sh */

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

static UINT64 write_no;      /* writes since the failpoint was armed */
static UINT64 fail_at;       /* which of them fails, 0 = none */
static UINT32 fail_fired;

static UINT64 flush_no;      /* flush calls since the failpoint was armed */
static UINT64 fail_flush_at; /* which of them fails, 0 = none */
static UINT32 flush_fired;

static UINT32 fail_sb_backup_once; /* fail the next write to the backup SB */
/* A one-shot backup failure is no longer a reliable way to make a flush fail:
 * novusfs_super_flush() is now called in a retry loop (WAL_REDO_ATTEMPTS), so
 * a write that fails once and answers on the retry is the ordinary transient
 * case the kernel heals. The rollback path is only exercised by a failure
 * that survives every attempt. */
static UINT32 fail_sb_backup_always;
static UINT32 backup_fired;

/* Model a drive that acknowledges a primary-superblock write with an error
 * after the whole block has already reached the medium (a write-back cache
 * that reported failure on completion, or a controller that raised the error
 * one command late).  The bytes are on the disk even though the caller was
 * told the write did not happen. */
static UINT32 fail_sb_primary_land;
static UINT32 primary_land_fired;

static int flush_stub(void *ctx) {
  (void)ctx;
  flush_no++;
  if (fail_flush_at != 0u && flush_no == fail_flush_at) {
    fail_flush_at = 0u;
    flush_fired++;
    return -1;
  }
  return 0;
}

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
  write_no++;
  if (fail_at != 0u && write_no == fail_at) {
    fail_at = 0u;      /* exactly one write fails, the disk answers after */
    fail_fired++;
    return -1;
  }
  if (block == NOVUSFS_SB_BACKUP && fail_sb_backup_once != 0u) {
    fail_sb_backup_once = 0u;
    backup_fired++;
    return -1;
  }
  if (block == NOVUSFS_SB_BACKUP && fail_sb_backup_always != 0u) {
    backup_fired++;
    return -1;
  }
  if (block == NOVUSFS_SB_PRIMARY && fail_sb_primary_land != 0u) {
    memcpy(medium[block], bufin, NOVUSFS_BLOCK_SIZE);
    primary_land_fired++;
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
    dst[i] = (UINT8)((i * 17u + (i >> 7) + salt) & 0xFFu);
  }
}

/* Every block the inode names has to be one the bitmap says is used. */
static int pointers_all_allocated(const novusfs_inode_t *in) {
  UINT32 i;

  for (i = 0; i < NOVUSFS_NDIR; i++) {
    if (in->dblock[i] != 0u &&
        novusfs_balloc_is_used(&fs, in->dblock[i]) != 1) {
      return 0;
    }
  }
  if (in->iblk != 0u && novusfs_balloc_is_used(&fs, in->iblk) != 1) {
    return 0;
  }
  if (in->diblk != 0u && novusfs_balloc_is_used(&fs, in->diblk) != 1) {
    return 0;
  }
  return 1;
}

static int file_matches(UINT32 ino) {
  UINT8 want[FILE_LEN];

  pattern(want, FILE_LEN, 5u);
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
    .name = "commitfail", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
    .flush = flush_stub,
  };
  UINT64 writes_for_truncate = 0;
  UINT32 ino;
  UINT64 free_before;
  novusfs_inode_t in;
  UINT64 blocks_saved[NOVUSFS_NDIR];
  UINT32 i;
  UINT32 failed_calls = 0;
  UINT32 success_calls = 0;

  /* A clean, completely durable volume to replay every failpoint from. */
  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, &dev) != 0) {
    printf("[COMMIT-FAIL-TEST] format failed\n");
    return 1;
  }
  novusfs_unmount(&fs);
  memcpy(base, medium, sizeof(base));

  pattern(data, FILE_LEN, 5u);

  /* Pass 1: count the writes a successful truncate performs, so pass 2 can
   * fail every one of them in turn. */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[COMMIT-FAIL-TEST] mount failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
  write_no = 0;
  fail_at = 0;
  CHECK(novusfs_truncate(&fs, ino) == 0);
  writes_for_truncate = write_no;
  novusfs_unmount(&fs);
  CHECK(writes_for_truncate >= 4u);
  printf("[COMMIT-FAIL] a clean truncate issues %d writes\n",
         (int)writes_for_truncate);

  /* Pass 2: fail each of those writes, one per run. */
  for (UINT64 k = 1u; k <= writes_for_truncate; k++) {
    UINT32 rc;

    restore_base();
    memset(&fs, 0, sizeof(fs));
    if (novusfs_mount(&fs, &dev) != 0) {
      CHECK(0 && "mount");
      continue;
    }
    ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
    CHECK(ino != 0u);
    CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
    CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
    for (i = 0; i < NOVUSFS_NDIR; i++) {
      blocks_saved[i] = in.dblock[i];
    }
    CHECK(in.dblock[NFILE_BLOCKS - 1u] != 0u);
    free_before = novusfs_balloc_free_count(&fs);

    write_no = 0;
    fail_fired = 0u;
    fail_at = k;
    rc = novusfs_truncate(&fs, ino);
    fail_at = 0u;
    CHECK(fail_fired == 1u);
    fprintf(stderr, "[k=%d] rc=%d free=%llu before=%llu\n", (int)k, rc,
            (unsigned long long)novusfs_balloc_free_count(&fs),
            (unsigned long long)free_before);

    if (rc == 0) {
      UINT64 size = 1;

      success_calls++;
      CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
      CHECK(size == 0u);
      CHECK(novusfs_balloc_free_count(&fs) == free_before + NFILE_BLOCKS);
    } else {
      UINT64 size = 0;

      failed_calls++;
      /* The caller was told the truncate did not happen, so it must not have
       * happened: bytes, size and the block bookkeeping all still belong to
       * the file. */
      CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
      CHECK(size == FILE_LEN);
      CHECK(file_matches(ino));
      CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
      CHECK(pointers_all_allocated(&in));
      CHECK(novusfs_balloc_free_count(&fs) == free_before);
      /* And nothing that is still named may be handed out again. */
      for (i = 0; i < NFILE_BLOCKS; i++) {
        UINT64 b = novusfs_balloc_alloc(&fs);

        CHECK(b != 0u);
        CHECK(b != blocks_saved[i]);
        if (b != 0u) {
          novusfs_balloc_free(&fs, b);
        }
      }
    }
    novusfs_unmount(&fs);
  }

  /* Pass 3: a failed commit barrier must not become visible on the next
   * successful commit. The barrier flush after the WAL records and marker
   * fails, so truncate reports failure and the file stays whole. The old
   * code left the ring write pointer past the abandoned group; the next
   * transaction then published a superblock covering both groups, and a
   * remount replayed the failed truncate from its durable marker. */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[COMMIT-FAIL-TEST] mount for barrier case failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
  flush_no = 0;
  flush_fired = 0u;
  fail_flush_at = 1u;
  {
    UINT32 trc = (UINT32)novusfs_truncate(&fs, ino);
    UINT64 size = 1;
    UINT32 gino;

    fail_flush_at = 0u;
    CHECK(flush_fired == 1u);
    CHECK(trc != 0u);
    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == FILE_LEN);
    CHECK(file_matches(ino));
    /* Any later successful commit publishes a newer superblock. */
    gino = novusfs_creat(&fs, fs.sb.root_inode, "g");
    CHECK(gino != 0u);
    novusfs_unmount(&fs);

    memset(&fs, 0, sizeof(fs));
    CHECK(novusfs_mount(&fs, &dev) == 0);
    size = 1;
    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == FILE_LEN);
    CHECK(file_matches(ino));
    CHECK(novusfs_dir_lookup(&fs, fs.sb.root_inode, "g") == gino);
    printf("[COMMIT-FAIL] barrier flush failure: truncate rc=%d, remount size=%llu\n",
           (int)trc, (unsigned long long)size);
    novusfs_unmount(&fs);
  }
  /* Pass 4: the primary superblock write succeeds and only the backup copy
   * fails. Mount selects the newer valid copy, so the failed flush must put
   * the previous superblock back on both slots instead of leaving a new
   * pointer visible on the primary. Without that rollback a remount replays
   * the truncate this call reported as failed.
   *
   * The backup write has to fail on *every* attempt, not once: the commit
   * path retries novusfs_super_flush() up to WAL_REDO_ATTEMPTS times and a
   * single failed-then-recovered write is a transient the kernel absorbs on
   * purpose (in which case the truncate legitimately succeeds and the
   * remount sees size 0). */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[COMMIT-FAIL-TEST] mount for backup-sb case failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
  backup_fired = 0u;
  fail_sb_backup_always = 1u;
  {
    UINT32 trc = (UINT32)novusfs_truncate(&fs, ino);
    UINT64 size = 1;

    fail_sb_backup_always = 0u;
    /* Every flush attempt hits the failing backup block, plus the rollback
     * that puts the previous copy back: one or more, never zero. */
    CHECK(backup_fired >= 1u);
    CHECK(trc != 0u);
    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == FILE_LEN);
    CHECK(file_matches(ino));
    novusfs_unmount(&fs);

    memset(&fs, 0, sizeof(fs));
    CHECK(novusfs_mount(&fs, &dev) == 0);
    size = 1;
    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == FILE_LEN);
    CHECK(file_matches(ino));
    printf("[COMMIT-FAIL] backup superblock failure: truncate rc=%d, remount size=%llu\n",
           (int)trc, (unsigned long long)size);
    novusfs_unmount(&fs);
  }
  /* Pass 5: the primary superblock write reports failure even though the
   * new bytes reached the medium.  A failed flush must not leave that newer
   * valid copy visible: mount selects the newer of the two copies, so a new
   * primary with an old backup makes a truncate that returned failure replay
   * on the next mount.  Put the previous copy back over the primary. */
  restore_base();
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &dev) != 0) {
    printf("[COMMIT-FAIL-TEST] mount for primary-land case failed\n");
    return 1;
  }
  ino = novusfs_creat(&fs, fs.sb.root_inode, "f");
  CHECK(ino != 0u);
  CHECK(novusfs_write(&fs, ino, 0, data, FILE_LEN) == (INT64)FILE_LEN);
  primary_land_fired = 0u;
  fail_sb_primary_land = 1u;
  {
    UINT32 trc = (UINT32)novusfs_truncate(&fs, ino);
    UINT64 size = 1;

    fail_sb_primary_land = 0u;
    CHECK(primary_land_fired >= 1u);
    CHECK(trc != 0u);
    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == FILE_LEN);
    CHECK(file_matches(ino));
    novusfs_unmount(&fs);

    memset(&fs, 0, sizeof(fs));
    CHECK(novusfs_mount(&fs, &dev) == 0);
    size = 1;
    CHECK(novusfs_stat(&fs, ino, &size, NULL) == 0);
    CHECK(size == FILE_LEN);
    CHECK(file_matches(ino));
    printf("[COMMIT-FAIL] primary write error with bytes landed: truncate rc=%d, remount size=%llu\n",
           (int)trc, (unsigned long long)size);
    novusfs_unmount(&fs);
  }
  printf("[COMMIT-FAIL] %d failpoints: %u reported success, %u reported "
         "failure\n", (int)writes_for_truncate, success_calls, failed_calls);
  printf("[COMMIT-FAIL-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
