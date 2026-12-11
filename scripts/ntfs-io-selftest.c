/* Host-side check for the NTFS byte-range I/O paths.
 *
 * Two defects, both on the read/write side rather than the directory side:
 *
 * 1. ntfs_create_with_data() with a payload > 700 bytes wrote whole
 *    clusters straight from the caller's buffer. The caller (install.c)
 *    hands over a kmalloc of exactly the file size, so a 4100-byte payload
 *    on a 4 KiB-cluster volume made the driver read 8192 bytes: up to
 *    cluster_size-1 bytes past the end of the allocation, stored on disk as
 *    the last cluster's slack. Depending on what followed the allocation
 *    that read faulted (the first host probe took a SIGSEGV) or quietly
 *    wrote heap contents into the file.
 *
 * 2. ntf_run_read()/ntf_run_write() stage a partial sector in a bounce
 *    buffer of NTFS_CLUSTER_SIZE bytes and refused whenever
 *    ceil((shift + len) / 512) sectors did not fit. So any single read whose
 *    length was not a multiple of 512 and larger than 4 KiB returned -1, for
 *    a file that was entirely present - 4100, 5000, 9000 and 20000-byte
 *    reads all failed. Writes had the same wall.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u
#define BIG           20000u
#define PAYLOAD       4100u
#define GUARD         0xA5u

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

int main(void) {
  blkdev_t dev;
  UINT8   *arena;
  UINT8   *src;
  UINT8   *rd;
  UINT64   size = 0u;
  UINT32   rec, wide;
  static const UINT32 lens[] = {512u, 4096u, 4100u, 5000u, 8192u, 9000u,
                                BIG};
  UINT32 i;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(BIG);
  rd = (UINT8 *)malloc(BIG + 1u);
  CHECK(src != NULL);
  CHECK(rd != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_size > 700u); /* the >700 path really is cluster-backed */
  arena = (UINT8 *)malloc(PAYLOAD + fs.cluster_size + 4096u);
  CHECK(arena != NULL);

  /* ---- 1. a payload that is not a whole number of clusters ------------ */
  memset(arena, GUARD, PAYLOAD + fs.cluster_size + 4096u);
  memset(arena, 0x11, PAYLOAD);
  rec = ntfs_create_with_data(&fs, fs.root_record, "payload.bin", arena,
                              PAYLOAD);
  CHECK(rec != 0u);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == PAYLOAD);
  /* Bytes the caller never owned must not reach the disk: look at the
   * clusters the file owns, past its data length. */
  {
    ntfs_attr_t at;
    UINT64      base;
    UINT64      on_disk = 0u;
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs >= 1u);
    base = at.runs[0].lcn * fs.cluster_size;
    for (i = PAYLOAD; i < at.alloc_size; i++) {
      if (image[base + i] == GUARD) {
        on_disk++;
      }
    }
    kfree(at.value);
    if (on_disk != 0u) {
      fprintf(stderr, "guard bytes in slack: %llu\n",
              (unsigned long long)on_disk);
    }
    CHECK(on_disk == 0u);
  }
  memset(rd, 0, BIG + 1u);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, PAYLOAD) == (int)PAYLOAD);
  CHECK(memcmp(rd, arena, PAYLOAD) == 0);

  /* ---- 2. one read call, many lengths -------------------------------- */
  for (i = 0u; i < BIG; i++) {
    src[i] = (UINT8)((i * 7u + 3u) & 0xFFu);
  }
  wide = ntfs_create_with_data(&fs, fs.root_record, "wide.bin", src, BIG);
  CHECK(wide != 0u);
  for (i = 0u; i < sizeof(lens) / sizeof(lens[0]); i++) {
    int n;
    memset(rd, 0xEE, BIG + 1u);
    n = ntfs_data_read(&fs, wide, 0u, rd, lens[i]);
    if (n != (int)lens[i] || memcmp(rd, src, lens[i]) != 0) {
      fprintf(stderr, "read len=%u -> %d\n", lens[i], n);
    }
    CHECK(n == (int)lens[i]);
    CHECK(memcmp(rd, src, lens[i]) == 0);
  }
  /* Unaligned start and unaligned length, still one call. */
  {
    int n;
    memset(rd, 0xEE, BIG + 1u);
    n = ntfs_data_read(&fs, wide, 512u, rd, 9000u);
    CHECK(n == 9000);
    CHECK(memcmp(rd, src + 512u, 9000u) == 0);
  }
  /* Non-resident write, unaligned length over several clusters. */
  {
    UINT8 patch[5000];
    int   n;
    memset(patch, 0x5A, sizeof(patch));
    n = ntfs_data_write(&fs, wide, 0u, patch, sizeof(patch));
    CHECK(n == (int)sizeof(patch));
    memset(rd, 0xEE, BIG + 1u);
    n = ntfs_data_read(&fs, wide, 0u, rd, 5000u);
    CHECK(n == 5000);
    CHECK(memcmp(rd, patch, sizeof(patch)) == 0);
    memset(rd, 0xEE, BIG + 1u);
    n = ntfs_data_read(&fs, wide, 5000u, rd, 1000u);
    CHECK(n == 1000);
    CHECK(memcmp(rd, src + 5000u, 1000u) == 0);
  }

  /* ---- 3. the same numbers survive a remount ------------------------- */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_data_size(&fs, wide, &size) == 0);
  CHECK(size == BIG);
  {
    int n;
    memset(rd, 0xEE, BIG + 1u);
    n = ntfs_data_read(&fs, wide, 0u, rd, BIG);
    CHECK(n == (int)BIG);
    CHECK(rd[0] == 0x5Au);
    CHECK(rd[5000] == src[5000]);
    CHECK(rd[BIG - 1u] == src[BIG - 1u]);
  }

  printf("ntfs io selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
