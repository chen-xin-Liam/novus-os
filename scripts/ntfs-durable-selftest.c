/* Host-side durability check for NTFS: does sync() reach the medium?
 *
 * The NTFS driver keeps no log; every record, index and $Bitmap change is a
 * plain write. A drive acknowledges such a write once it is in the write-back
 * cache, so the only thing that makes a save durable is a cache flush before
 * sync() reports success. ntfs_sync() used to clear its dirty flag and return
 * 0 having written nothing and flushed nothing at all.
 *
 * The device model here is the same one scripts/ext4-durable-selftest.c uses:
 *
 *   write  -> `view` (what reads see), medium untouched
 *   flush  -> `view` copied into `medium`
 *   cut    -> `view` refilled from `medium`, so unflushed writes are gone
 *
 * Case 1 saves a file, syncs and cuts: the file has to come back byte-exact.
 * Case 2 writes without syncing and cuts: the file has to be gone, which is
 * the harness proving its cache is really volatile.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_int.h"

static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u
#define NAME          "durable.bin"
#define NAME2         "unsynced.bin"
#define LEN           3000u

static UINT8 *medium;
static UINT8 *view;
static UINT32 flushes;
static UINT32 cuts;

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

static int cache_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(buf, view + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

static int cache_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(view + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

static int cache_flush(void *ctx) {
  (void)ctx;
  memcpy(medium, view, TOTAL_SECTORS * SECTOR);
  flushes++;
  return 0;
}

static void power_cut(void) {
  memcpy(view, medium, TOTAL_SECTORS * SECTOR);
  cuts++;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  return cache_read(d->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  return cache_write(d->ctx, sector, count, buf);
}

static UINT8 want[LEN];
static UINT8 got[LEN + 64u];

int main(void) {
  blkdev_t  dev;
  ntfs_fs_t fs;
  UINT32    rec, u32;
  UINT64    size = 0u;
  UINT32    before_sync;
  char      name[32];
  UINT8     small[64];

  medium = (UINT8 *)calloc(1, TOTAL_SECTORS * SECTOR);
  view = (UINT8 *)calloc(1, TOTAL_SECTORS * SECTOR);
  if (medium == NULL || view == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  dev.sector_count = TOTAL_SECTORS;
  dev.block_size = SECTOR;
  dev.read = cache_read;
  dev.write = cache_write;
  dev.flush = cache_flush;

  for (u32 = 0u; u32 < LEN; u32++) {
    want[u32] = (UINT8)((u32 * 13u + 5u) & 0xFFu);
  }

  /* ---- a formatted volume, committed the way mkfs would ---------------- */
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(blkdev_flush(&dev) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);

  /* ---- 1. save a file and sync: the cut must not lose it -------------- */
  rec = ntfs_creat(&fs, fs.root_record, NAME);
  CHECK(rec != 0u);
  CHECK(ntfs_data_write(&fs, rec, 0u, want, LEN) == (int)LEN);

  before_sync = flushes;
  CHECK(ntfs_sync(&fs) == 0);
  /* The assertion the driver failed before this test existed. */
  CHECK(flushes > before_sync);

  power_cut();

  memset(&fs, 0, sizeof(fs));
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, NAME) == rec);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == (UINT64)LEN);
  memset(got, 0, sizeof(got));
  CHECK(ntfs_data_read(&fs, rec, 0u, got, LEN) == (int)LEN);
  CHECK(memcmp(got, want, LEN) == 0);

  /* ---- 2. harness self-check: an unsynced write must be gone ----------- */
  memset(small, 0x5A, sizeof(small));
  rec = ntfs_creat(&fs, fs.root_record, NAME2);
  CHECK(rec != 0u);
  CHECK(ntfs_data_write(&fs, rec, 0u, small, sizeof(small)) == (int)sizeof(small));

  power_cut();

  memset(&fs, 0, sizeof(fs));
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, NAME2) == 0u);

  /* ---- 3. the volume still takes and keeps a new file ------------------ */
  memcpy(name, "after.bin", 10u);
  CHECK(ntfs_creat(&fs, fs.root_record, name) != 0u);
  CHECK(ntfs_sync(&fs) == 0);
  power_cut();
  memset(&fs, 0, sizeof(fs));
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, name) != 0u);

  fprintf(stderr, "[NTFS-DURABLE] %u checks, %u failures (flushes=%u cuts=%u)\n",
          checks, failures, flushes, cuts);
  return failures == 0u ? 0 : 1;
}
