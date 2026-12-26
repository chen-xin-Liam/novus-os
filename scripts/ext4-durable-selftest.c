/* Host-side durability check for ext4: does sync() reach the medium?
 *
 * A disk answers a write once the bytes are in its write-back cache, not on
 * the platter. So "the file is saved" is only true after a cache flush, and
 * every other host test for this driver missed that because it ran on a
 * memory image where a write *is* the medium.
 *
 * This test puts a volatile cache in front of the image:
 *
 *   write  -> lands in `view` (what a later read sees), medium untouched
 *   flush  -> view copied into `medium`
 *   cut    -> view refilled from `medium`: everything not flushed is gone
 *
 * The driver is then asked to save a file and sync. If sync does not flush,
 * the power cut throws the file away and the remount below comes back either
 * without the file or with a stale size - while the sync call reported
 * success. That is exactly the failure a user sees as "it said saved and the
 * file was gone after the power went out".
 *
 * The same image is then used for a second write that is *not* synced, and
 * the cut has to remove it. That second case is the harness checking itself:
 * it proves the cache is really volatile, so a passing first case cannot be
 * an artefact of writes going straight through.
 */
#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"

static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* The two images: `medium` is what survives a power cut, `view` is what the
 * device answers reads from while the machine is up. */
static UINT8 *medium;
static UINT8 *view;
static UINT64 g_sectors;
static UINT32 flushes;
static UINT32 cuts;

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }
void panic(const char *s) { fprintf(stderr, "panic: %s\n", s); exit(2); }
void *kmalloc(UINT64 size) { return calloc(1, (size_t)size); }
void kfree(void *p) { free(p); }
blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }

static int cache_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, view + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int cache_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(view + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

static int cache_flush(void *ctx) {
  (void)ctx;
  memcpy(medium, view, (size_t)(g_sectors * 512u));
  flushes++;
  return 0;
}

/* Power cut: whatever the cache still held is lost, the medium is all that
 * is left, and the machine comes back up on it. */
static void power_cut(void) {
  memcpy(view, medium, (size_t)(g_sectors * 512u));
  cuts++;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return cache_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return cache_write(dev->ctx, sector, count, buf);
}

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u
#define NAME      "durable.txt"
#define NAME2     "unsynced.txt"
#define LEN       3800u

static UINT8 want[LEN];
static UINT8 got[LEN + 64u];

int main(void) {
  blkdev_t  dev;
  ext4_fs_t fs;
  UINT32    ino, u32;
  UINT64    size = 0u;
  UINT32    before_sync;

  g_sectors = VOL_BYTES / 512u;
  medium = (UINT8 *)calloc(1, VOL_BYTES);
  view = (UINT8 *)calloc(1, VOL_BYTES);
  if (medium == NULL || view == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  memset(&dev, 0, sizeof(dev));
  dev.name = "wbc";
  dev.sector_count = g_sectors;
  dev.block_size = 512u;
  dev.read = cache_read;
  dev.write = cache_write;
  dev.flush = cache_flush;

  /* ---- a formatted volume, committed the way mkfs would ---------------- */
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_format(&fs, &dev, VOL_BYTES) == 0);
  CHECK(blkdev_flush(&dev) == 0);
  CHECK(ext4_mount(&fs, &dev) == 0);
  CHECK(fs.read_only == 0u);

  for (u32 = 0u; u32 < LEN; u32++) {
    want[u32] = (UINT8)((u32 * 31u + 7u) & 0xFFu);
  }

  /* ---- 1. save a file and sync: the cut must not lose it -------------- */
  ino = ext4_creat(&fs, ROOT_INO, NAME);
  CHECK(ino != 0u);
  CHECK(ext4_write(&fs, ino, 0u, want, LEN) == (INT64)LEN);

  before_sync = flushes;
  CHECK(ext4_sync(&fs) == 0);
  /* The one assertion the driver failed before this test existed: a sync
   * that promises the metadata is on the volume has to have moved the cache
   * onto the medium first. */
  CHECK(flushes > before_sync);

  power_cut();

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, NAME) == ino);
  CHECK(ext4_stat(&fs, ino, &size, NULL) == 0);
  CHECK(size == (UINT64)LEN);
  memset(got, 0, sizeof(got));
  CHECK(ext4_read(&fs, ino, 0u, got, LEN) == (INT64)LEN);
  CHECK(memcmp(got, want, LEN) == 0);

  /* ---- 2. harness self-check: an unsynced write must be gone ----------- */
  ino = ext4_creat(&fs, ROOT_INO, NAME2);
  CHECK(ino != 0u);
  CHECK(ext4_write(&fs, ino, 0u, want, 128u) == 128);

  power_cut();

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, NAME2) == 0u);

  /* ---- 3. the volume is still usable after both cuts ------------------- */
  CHECK(ext4_creat(&fs, ROOT_INO, "after.txt") != 0u);
  CHECK(ext4_sync(&fs) == 0);
  power_cut();
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "after.txt") != 0u);

  fprintf(stderr, "[EXT4-DURABLE] %u checks, %u failures (flushes=%u cuts=%u)\n",
          checks, failures, flushes, cuts);
  return failures == 0u ? 0 : 1;
}
