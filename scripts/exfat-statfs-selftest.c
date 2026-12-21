/* Host-side check for exFAT free-space reporting.
 *
 * `SYS_STATFS` -> `vfs_space_path()` -> `vfs_fs_t::statfs` is how `df`, the
 * file manager's status line and any "is there room" check ask. exFAT keeps no
 * free-cluster counter: the root directory carries an allocation bitmap (entry
 * 0x81, one bit per cluster) and that is the only record of what is free. The
 * adapter never set the hook, so every exFAT volume - the format Windows asks
 * for on a card above 32 GB - answered "unknown" while the same card on Windows
 * answered at once.
 *
 * The volume here holds 500 clusters, so the bitmap is 63 bytes and the last
 * four bits of byte 62 are padding: they name no cluster and marking them used
 * must not shrink the answer. The mapping from bit N to cluster N+2 is checked
 * by moving one bit at a time.
 *
 * Build/run: scripts/exfat-statfs-selftest.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exfat.h"
#include "gpt.h"

#define SEC_BYTES   512u
#define SECTORS     556u  /* heap 56 + 500 clusters of one sector */
#define FAT_AT      24u
#define FAT_LEN     32u
#define HEAP_AT     56u
#define CLUSTERS    500u
#define ROOT_CLUS   2u
#define BITMAP_CLUS 3u
#define BITMAP_LEN  ((CLUSTERS + 7u) / 8u)

static UINT8     image[SECTORS * SEC_BYTES];
static exfat_fs_t fs;
static vfs_fs_t   view;
static UINT32     checks, failures;
static int        fail_reads;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 n) { return malloc((size_t)n); }
void kfree(void *p) { free(p); }

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d; (void)sector; (void)count; (void)buf;
  fprintf(stderr, "FAIL device: write attempted by a read-only test\n");
  failures++;
  return -1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (fail_reads) {
    return -1;
  }
  if (count == 0u || sector + count > SECTORS) {
    return -1;
  }
  memcpy(buf, image + sector * SEC_BYTES, (size_t)count * SEC_BYTES);
  return 0;
}

/* A whole-volume device (a superfloppy) has no partition table to read. */
int gpt_read(blkdev_t *dev, gpt_table_t *out) {
  (void)dev;
  (void)out;
  return -1;
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static void put64(UINT8 *p, UINT64 v) {
  put32(p, (UINT32)v);
  put32(p + 4, (UINT32)(v >> 32));
}

static UINT8 *sector(UINT32 n) { return image + (UINTN)n * SEC_BYTES; }

static UINT8 *cluster(UINT32 c) {
  return sector(HEAP_AT + (c - ROOT_CLUS));
}

/* The boot region checksum, computed the way fs/exfat/exfat.c verifies it. */
static void boot_checksum(void) {
  UINT32 sum = 0u;

  for (UINT32 i = 0; i <= 10u; i++) {
    UINT8 *s = sector(i);

    for (UINT32 j = 0; j < SEC_BYTES; j++) {
      if (i == 0u && (j == 106u || j == 107u || j == 112u)) continue;
      sum = ((sum >> 1) | (sum << 31)) + s[j];
    }
  }
  for (UINT32 j = 0; j < SEC_BYTES; j += 4u) {
    put32(sector(11u) + j, sum);
  }
}

static void build_volume(int with_bitmap) {
  UINT8 *b;

  memset(image, 0, sizeof(image));
  b = sector(0);
  b[0] = 0xEB; b[1] = 0x76; b[2] = 0x90;
  memcpy(b + 3, "EXFAT   ", 8);
  put64(b + 64, 0u);
  put64(b + 72, SECTORS);
  put32(b + 80, FAT_AT);
  put32(b + 84, FAT_LEN);
  put32(b + 88, HEAP_AT);
  put32(b + 92, CLUSTERS);
  put32(b + 96, ROOT_CLUS);
  put32(b + 104, 0x00000100u); /* revision 1.00: boot[105] == 1 */
  b[108] = 9;  /* 512-byte sectors */
  b[109] = 0;  /* one sector per cluster */
  b[110] = 1;  /* one FAT */
  b[111] = 0x80;
  b[510] = 0x55;
  b[511] = 0xAA;
  for (UINT32 i = 1u; i <= 8u; i++) {
    put32(sector(i) + SEC_BYTES - 4u, 0xaa550000u);
  }
  boot_checksum();

  /* The FAT: root and bitmap are single-cluster chains. */
  put32(sector(FAT_AT) + ROOT_CLUS * 4u, 0xFFFFFFFFu);
  put32(sector(FAT_AT) + BITMAP_CLUS * 4u, 0xFFFFFFFFu);

  if (with_bitmap) {
    UINT8 *e = cluster(ROOT_CLUS);

    e[0] = 0x81;
    e[1] = 0u;
    put32(e + 20, BITMAP_CLUS);
    put64(e + 24, BITMAP_LEN);
  }
}

/* Mark cluster `c` used (bit index c - 2) in the bitmap the volume holds. */
static void mark_cluster(UINT32 c) {
  UINT32 bit = c - ROOT_CLUS;
  UINT8 *bits = cluster(BITMAP_CLUS);

  bits[bit / 8u] |= (UINT8)(1u << (bit % 8u));
}

int main(void) {
  blkdev_t dev;
  UINT64 total = 0u, freeb = 0u;
  const char *type = NULL;
  UINT64 clus_bytes = SEC_BYTES;

  memset(&dev, 0, sizeof(dev));
  dev.name = "exfat-statfs-selftest";
  dev.sector_count = SECTORS;
  dev.block_size = SEC_BYTES;
  dev.flags = BLKDEV_FLAG_READONLY;

  /* ---- 1. an empty bitmap: every cluster is free ----------------------- */
  build_volume(1);
  CHECK(exfat_mount(&view, &fs, &dev) == 0);
  CHECK(view.statfs != NULL);
  CHECK(view.statfs(&view, &total, &freeb, &type) == 0);
  CHECK(total == (UINT64)CLUSTERS * clus_bytes);
  CHECK(type != NULL && strcmp(type, "exfat") == 0);
  CHECK(freeb == (UINT64)CLUSTERS * clus_bytes);

  /* ---- 2. each used bit costs exactly one cluster ---------------------- */
  mark_cluster(2u);  /* bit 0: the root directory's own cluster */
  mark_cluster(3u);  /* bit 1: the bitmap's own cluster */
  CHECK(view.statfs(&view, &total, &freeb, &type) == 0);
  CHECK(freeb == (UINT64)(CLUSTERS - 2u) * clus_bytes);

  /* A cluster in the middle and the very last one: the bit numbering runs
   * from cluster 2, so a reader that started at bit 0 = cluster 0 would land
   * two clusters off here. */
  mark_cluster(250u);
  mark_cluster(CLUSTERS + 1u);
  CHECK(view.statfs(&view, &total, &freeb, &type) == 0);
  CHECK(freeb == (UINT64)(CLUSTERS - 4u) * clus_bytes);

  /* ---- 3. padding bits past cluster_count are not free space ---------- */
  {
    UINT8 *bits = cluster(BITMAP_CLUS);
    UINT32 pad = CLUSTERS % 8u; /* bits CLUSTERS..7 of the last byte */

    for (UINT32 i = pad; i < 8u; i++) {
      bits[BITMAP_LEN - 1u] |= (UINT8)(1u << i);
    }
    CHECK(view.statfs(&view, &total, &freeb, &type) == 0);
    CHECK(freeb == (UINT64)(CLUSTERS - 4u) * clus_bytes);
  }

  /* ---- 4. NULL out-parameters and the direct entry point -------------- */
  CHECK(view.statfs(&view, NULL, NULL, NULL) == 0);
  CHECK(view.statfs(&view, &total, NULL, NULL) == 0 &&
        total == (UINT64)CLUSTERS * clus_bytes);
  CHECK(view.statfs(&view, NULL, &freeb, NULL) == 0 &&
        freeb == (UINT64)(CLUSTERS - 4u) * clus_bytes);

  /* ---- 5. a volume whose bitmap cannot be found or read is "unknown" --- */
  fail_reads = 1;
  CHECK(view.statfs(&view, &total, &freeb, &type) == -1);
  fail_reads = 0;

  build_volume(0); /* no 0x81 entry: nothing describes the free clusters */
  CHECK(view.statfs(&view, &total, &freeb, &type) == -1);

  /* A bitmap shorter than cluster_count bits is malformed: refuse it rather
   * than answer from a table that does not cover the volume. */
  build_volume(1);
  put64(cluster(ROOT_CLUS) + 24, BITMAP_LEN - 1u);
  CHECK(view.statfs(&view, &total, &freeb, &type) == -1);

  exfat_unmount(&fs);
  if (failures != 0) {
    fprintf(stderr, "[EXFAT-STATFS] %u checks, %u failures\n", checks,
            failures);
    return 1;
  }
  printf("[EXFAT-STATFS] %u checks, 0 failures\n", checks);
  return 0;
}
