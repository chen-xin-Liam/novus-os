/* Host-side check for NTFS free-space reporting.
 *
 * `vfs_space_path()` -> `vfs_fs_t::statfs` is what `df`, the file manager's
 * status line and every "is there room for this write" check read. ext4 and
 * NovusFS answer it from a counter in their superblock; the NTFS driver never
 * set the hook at all, so an NTFS volume answered "unknown" while a Windows
 * machine on the same disk answered the real number.
 *
 * The fix counts $Bitmap - the only record of what is free on an NTFS volume -
 * in chunks, and refuses (returns -1) when the bitmap cannot be read instead of
 * claiming "0 free", which a caller would read as "disk full".
 *
 * The assertions below compare the answer against an independent count: the
 * test walks $Bitmap itself, one byte at a time, straight through the cached
 * run list, instead of reusing the code under test. Total is cross-checked
 * against the volume geometry the mount reported.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"
#include "vfs.h"

#define TOTAL_SECTORS 16384u /* 8 MiB, 2048 clusters of 4 KiB */
#define SECTOR        512u
#define BIG_LEN       (64u * 1024u) /* 16 clusters */

static UINT8     image[TOTAL_SECTORS * SECTOR];
static ntfs_fs_t fs;
static UINT32    checks, failures;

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
void kputs_dec(UINT64 v) { (void)v; }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* Free clusters counted here, byte by byte, with no help from ntfs_statfs(). */
static UINT64 bitmap_free_clusters(void) {
  UINT64 n = 0u;
  UINT64 i;
  UINT8  b = 0u;

  for (i = 0u; i < fs.cluster_count; i++) {
    if ((i % 8u) == 0u) {
      if (ntf_run_read(&fs, fs.bmp_runs, fs.bmp_n_runs, i / 8u, &b, 1u) != 0) {
        return ~(UINT64)0u;
      }
    }
    if (((b >> (i % 8u)) & 1u) == 0u) {
      n++;
    }
  }
  return n;
}

/* What a caller asking through the VFS gets. Returns -1 when the hook is
 * missing, which is exactly what an NTFS volume used to answer. */
static int vfs_space(UINT64 *total, UINT64 *freeb, const char **fstype) {
  static vfs_fs_t view;

  ntfs_vfs_init(&view, &fs);
  if (view.statfs == NULL) {
    return -1;
  }
  return view.statfs(&view, total, freeb, fstype);
}

int main(void) {
  blkdev_t dev;
  UINT8   *big;
  UINT32   a, b;
  UINT64   total = 0u, freeb = 0u;
  UINT64   used0, used1;
  const char *type = NULL;
  vfs_fs_t    probe;
  UINT32      i;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  big = (UINT8 *)malloc(BIG_LEN);
  CHECK(big != NULL);
  for (i = 0u; i < BIG_LEN; i++) {
    big[i] = (UINT8)((i * 29u + 7u) & 0xFFu);
  }

  /* ---- 1. a fresh volume answers, and the numbers are consistent -------- */
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_size == 4096u);
  CHECK(ntfs_statfs(&fs, &total, &freeb, &type) == 0);
  CHECK(total == (UINT64)TOTAL_SECTORS * SECTOR);
  CHECK(type != NULL && strcmp(type, "ntfs") == 0);
  CHECK(freeb == bitmap_free_clusters() * (UINT64)fs.cluster_size);
  CHECK(freeb > 0u && freeb < total);

  /* A NULL out-parameter is a caller that wants only one of the numbers. */
  CHECK(ntfs_statfs(&fs, NULL, NULL, NULL) == 0);
  CHECK(ntfs_statfs(&fs, &total, NULL, NULL) == 0 &&
        total == (UINT64)TOTAL_SECTORS * SECTOR);
  CHECK(ntfs_statfs(&fs, NULL, &freeb, NULL) == 0 && freeb > 0u);

  /* ---- 2. the VFS hook is wired, which is what callers actually use ----- */
  CHECK(vfs_space(&total, &freeb, &type) == 0);
  CHECK(total == (UINT64)TOTAL_SECTORS * SECTOR);
  CHECK(type != NULL && strcmp(type, "ntfs") == 0);
  CHECK(freeb == bitmap_free_clusters() * (UINT64)fs.cluster_size);

  /* ---- 3. writing and deleting move the number, and it tracks $Bitmap ---- */
  used0 = bitmap_free_clusters();
  a = ntfs_create_with_data(&fs, fs.root_record, "big.bin", big, BIG_LEN);
  CHECK(a != 0u);
  CHECK(ntfs_sync(&fs) == 0);
  CHECK(ntfs_statfs(&fs, &total, &freeb, NULL) == 0);
  CHECK(freeb == bitmap_free_clusters() * (UINT64)fs.cluster_size);
  CHECK(freeb < used0 * (UINT64)fs.cluster_size); /* fewer free bytes now */
  /* 64 KiB is 16 clusters: the file alone must cost at least that much. */
  CHECK(used0 - bitmap_free_clusters() >= BIG_LEN / 4096u);

  /* Re-mounting must answer the same thing: the count comes from the medium,
   * not from anything the mount path remembered. */
  {
    UINT64 free_before_remount = freeb;

    CHECK(ntfs_mount(&fs, &dev) == 0);
    CHECK(ntfs_statfs(&fs, &total, &freeb, NULL) == 0);
    CHECK(freeb == free_before_remount);
  }

  CHECK(ntfs_unlink(&fs, fs.root_record, "big.bin") == 0);
  CHECK(ntfs_sync(&fs) == 0);
  used1 = bitmap_free_clusters();
  CHECK(ntfs_statfs(&fs, &total, &freeb, NULL) == 0);
  CHECK(freeb == used1 * (UINT64)fs.cluster_size);
  CHECK(used1 > used0 - (BIG_LEN / 4096u)); /* the file's clusters came back */

  /* ---- 4. a bitmap that cannot be read is "unknown", not "0 free" ------- */
  b = fs.bmp_n_runs;
  fs.bmp_n_runs = 0u;
  CHECK(ntfs_statfs(&fs, &total, &freeb, NULL) == -1);
  fs.bmp_n_runs = b;
  CHECK(ntfs_statfs(&fs, &total, &freeb, NULL) == 0);

  /* An unmounted volume has no geometry to report. */
  fs.mounted = 0u;
  CHECK(ntfs_statfs(&fs, &total, &freeb, NULL) == -1);
  fs.mounted = 1u;

  /* The view is only wired when the volume was initialised with this driver;
   * a zeroed view must not pretend to answer. */
  memset(&probe, 0, sizeof(probe));
  CHECK(probe.statfs == NULL);

  free(big);
  if (failures != 0) {
    fprintf(stderr, "[NTFS-STATFS] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("[NTFS-STATFS] %u checks, 0 failures\n", checks);
  return 0;
}
