/* Host-side check for SYS_STATFS' kernel half: vfs_space_path().
 *
 * The shell had no way to ask how much room a volume had left, so `df` did not
 * exist and the first sign of a filling disk was a write that failed. The
 * numbers are only useful if they are exact, so what this check requires is:
 *   - the root reports its own back end's name, and total bytes equal the data
 *     area the allocator covers (metadata is not advertised as free space);
 *   - free bytes equal what the allocator itself counts, before and after a
 *     write that must cost exactly five blocks;
 *   - removing the file puts the free count back exactly - a `df` that drifts
 *     by a block per create/remove cycle is worse than no `df`;
 *   - a missing path answers -1 and leaves the caller's storage untouched, so
 *     a typo cannot look like an empty disk;
 *   - the numbers survive a remount.
 *
 * Build/run: scripts/vfs-space-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"
#include "vfs_mount.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define FILE_LEN 20000u /* five blocks: past four, still inside the direct ones */

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 data[FILE_LEN];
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

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % SEC != 0) {
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  return (first + span <= BLOCKS) ? 1 : 0;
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

int main(void) {
  blkdev_t dev = {
    .name = "vfs-space", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  vfs_fs_t *view;
  UINT64 total = 0u, freeb = 0u, free0;
  UINT64 probe_total = 7u, probe_free = 9u;
  const char *kind = NULL;
  UINT32 i;

  memset(medium, 0, sizeof(medium));
  for (i = 0; i < FILE_LEN; i++) {
    data[i] = (UINT8)((i * 7u + 3u) & 0xFFu);
  }

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  /* vfs_root() would hand back the firmware-time instance; this volume is the
   * one under test, so it is installed as the root explicitly. */
  view = vfs_novusfs_wrap(&fs);
  CHECK(view != NULL);
  vfs_set_root(view);

  /* The root answers for NovusFS, and total is the data area - the blocks a
   * file can actually be given - not the whole medium. */
  CHECK(vfs_space_path("/", &total, &freeb, &kind) == 0);
  CHECK(kind != NULL && strcmp(kind, "NovusFS") == 0);
  CHECK(total == fs.data_blocks * (UINT64)NOVUSFS_BLOCK_SIZE);
  CHECK(total < (UINT64)BLOCKS * NOVUSFS_BLOCK_SIZE);
  CHECK(freeb == novusfs_balloc_free_count(&fs) * (UINT64)NOVUSFS_BLOCK_SIZE);
  CHECK(freeb > 0u && freeb <= total);
  free0 = freeb;
  /* The root directory already owns a block, so the baseline "used" is not
   * zero; every later comparison is against this, not against `total`. */
  {
    UINT64 used0 = total - free0;

    /* A typo is not a volume. Nothing may be written into the caller's storage
     * on failure either: two zeros there would print as a perfectly full disk. */
    CHECK(vfs_space_path("/nope", &probe_total, &probe_free, NULL) != 0);
    CHECK(probe_total == 7u && probe_free == 9u);
    CHECK(vfs_space_path(NULL, &probe_total, &probe_free, NULL) != 0);

    /* 20000 bytes is five 4096-byte blocks, and nothing else in the data area
     * is allocated by creating the file (its inode lives in the inode table). */
    CHECK(vfs_write_file(view, "/f", data, FILE_LEN) == 0);
    CHECK(vfs_space_path("/f", &total, &freeb, NULL) == 0);
    CHECK(freeb == free0 - 5u * (UINT64)NOVUSFS_BLOCK_SIZE);
    CHECK(total - freeb == used0 + 5u * (UINT64)NOVUSFS_BLOCK_SIZE);
  }

  /* Removing it has to put every block back, exactly. */
  CHECK(vfs_unlink_path(view, "/f") == 0);
  CHECK(vfs_space_path("/", &total, &freeb, NULL) == 0);
  CHECK(freeb == free0);

  /* And the counter is read from the medium, not from memory that a remount
   * would reset. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(vfs_space_path("/", &total, &freeb, NULL) == 0);
  CHECK(freeb == free0);

  if (failures != 0u) {
    fprintf(stderr, "%u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("vfs-space: %u checks, 0 failures\n", checks);
  return 0;
}
