/* Host-side read-write check for fs/exfat/exfat.c.
 * Build/run: scripts/exfat-rw-selftest.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exfat.h"
#include "gpt.h"

#define SEC_BYTES 512u
#define EXFAT_ROOT 1u
#define SECTORS   556u
#define FAT_AT    24u
#define FAT_LEN   32u
#define HEAP_AT   56u
#define CLUSTERS  500u
#define ROOT_CLUS 2u
#define BITMAP_CLUS 3u
#define BITMAP_LEN ((CLUSTERS + 7u) / 8u)

static UINT8 image[SECTORS * SEC_BYTES];
static exfat_fs_t fs;
static vfs_fs_t view;
static blkdev_t dev;
static UINT32 checks, failures;

#define CHECK(c) do { checks++; if (!(c)) { \
  fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 n) { return malloc((size_t)n); }
void kfree(void *p) { free(p); }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > SECTORS) return -1;
  memcpy(buf, image + sector * SEC_BYTES, (size_t)count * SEC_BYTES);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > SECTORS) return -1;
  memcpy(image + sector * SEC_BYTES, buf, (size_t)count * SEC_BYTES);
  return 0;
}

int gpt_read(blkdev_t *dev, gpt_table_t *out) {
  (void)dev; (void)out; return -1;
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16); p[3] = (UINT8)(v >> 24);
}
static void put64(UINT8 *p, UINT64 v) { put32(p, (UINT32)v); put32(p + 4, (UINT32)(v >> 32)); }
static UINT8 *sector(UINT32 n) { return image + (UINTN)n * SEC_BYTES; }
static UINT8 *cluster(UINT32 c) { return sector(HEAP_AT + (c - ROOT_CLUS)); }

static void boot_checksum(void) {
  UINT32 sum = 0u;
  for (UINT32 i = 0; i <= 10u; i++) {
    UINT8 *s = sector(i);
    for (UINT32 j = 0; j < SEC_BYTES; j++) {
      if (i == 0u && (j == 106u || j == 107u || j == 112u)) continue;
      sum = ((sum >> 1) | (sum << 31)) + s[j];
    }
  }
  for (UINT32 j = 0; j < SEC_BYTES; j += 4u) put32(sector(11u) + j, sum);
}

static void build_volume(void) {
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
  put32(b + 104, 0x00000100u);
  b[108] = 9; b[109] = 0; b[110] = 1; b[111] = 0x80;
  b[510] = 0x55; b[511] = 0xAA;
  for (UINT32 i = 1u; i <= 8u; i++) put32(sector(i) + SEC_BYTES - 4u, 0xaa550000u);
  boot_checksum();
  put32(sector(FAT_AT) + ROOT_CLUS * 4u, 0xFFFFFFFFu);
  put32(sector(FAT_AT) + BITMAP_CLUS * 4u, 0xFFFFFFFFu);
  {
    UINT8 *e = cluster(ROOT_CLUS);
    e[0] = 0x81; e[1] = 0u;
    put32(e + 20, BITMAP_CLUS);
    put64(e + 24, BITMAP_LEN);
    e[32] = 0u;
  }
  /* root and bitmap clusters are in use */
  cluster(BITMAP_CLUS)[0] |= 0x03u;
}

static int read_exact(UINT32 ino, UINT64 off, void *buf, UINT32 len) {
  return view.read(&view, ino, off, buf, len) == (INT64)len;
}

static UINT64 free_clusters(void) {
  UINT64 total = 0u, freeb = 0u;
  if (view.statfs(&view, &total, &freeb, NULL) != 0) return ~0ULL;
  return freeb / SEC_BYTES;
}

int main(void) {
  UINT32 f, d, inner;
  UINT8 big[1500], rb[4200], tail[5] = {9, 8, 7, 6, 5};
  UINT64 sz = 0u;

  memset(&dev, 0, sizeof(dev));
  dev.name = "exfat-rw-selftest";
  dev.sector_count = SECTORS;
  dev.block_size = SEC_BYTES;
  dev.flags = 0u;
  build_volume();
  CHECK(exfat_mount(&view, &fs, &dev) == 0);
  CHECK(view.readonly == 0u);
  CHECK(free_clusters() == 498u);
  CHECK(view.creat != NULL && view.mkdir != NULL && view.unlink != NULL &&
        view.write != NULL && view.trunc != NULL && view.rename != NULL);

  f = view.creat(&view, EXFAT_ROOT, "hello.txt");
  CHECK(f != 0u);
  CHECK(view.lookup(&view, EXFAT_ROOT, "HELLO.TXT") == f);
  CHECK(view.write(&view, f, 0u, "Hello exFAT!\n", 13u) == 13);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(f, 0u, rb, 13u) && memcmp(rb, "Hello exFAT!\n", 13u) == 0);
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == 13u);

  for (UINT32 i = 0u; i < sizeof(big); i++) big[i] = (UINT8)(i * 7u + 3u);
  CHECK(view.write(&view, f, 0u, big, sizeof(big)) == (INT64)sizeof(big));
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(f, 0u, rb, sizeof(big)) && memcmp(rb, big, sizeof(big)) == 0);
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == sizeof(big));
  CHECK(free_clusters() == 495u); /* 2 metadata + 3 file clusters */

  /* Sparse write past EOF must zero-fill the hole and extend the chain. */
  CHECK(view.write(&view, f, 4096u, tail, sizeof(tail)) == (INT64)sizeof(tail));
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == 4101u);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(f, 1500u, rb, 2596u));
  {
    int zero = 1;
    for (UINT32 i = 0u; i < 2596u; i++) if (rb[i] != 0u) { zero = 0; break; }
    CHECK(zero);
  }
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(f, 4096u, rb, 5u) && memcmp(rb, tail, 5u) == 0);
  CHECK(free_clusters() == 489u); /* 4101 bytes -> 9 clusters */

  d = view.mkdir(&view, EXFAT_ROOT, "Dir 中文 Long");
  CHECK(d != 0u);
  inner = view.creat(&view, d, "inner.bin");
  CHECK(inner != 0u);
  CHECK(view.write(&view, inner, 0u, "inside", 6u) == 6);
  CHECK(read_exact(inner, 0u, rb, 6u) && memcmp(rb, "inside", 6u) == 0);
  CHECK(view.unlink(&view, EXFAT_ROOT, "Dir 中文 Long") == -1); /* not empty */
  CHECK(view.unlink(&view, d, "inner.bin") == 0);
  CHECK(view.unlink(&view, EXFAT_ROOT, "Dir 中文 Long") == 0);
  CHECK(view.lookup(&view, EXFAT_ROOT, "Dir 中文 Long") == 0u);

  CHECK(view.rename(&view, EXFAT_ROOT, "hello.txt", EXFAT_ROOT,
                    "renamed 长文件名.txt") == 0);
  CHECK(view.lookup(&view, EXFAT_ROOT, "hello.txt") == 0u);
  f = view.lookup(&view, EXFAT_ROOT, "renamed 长文件名.txt");
  CHECK(f != 0u);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(f, 0u, rb, 32u) && memcmp(rb, big, 32u) == 0);

  /* Enough directory entry sets to overflow the root directory's first
   * cluster: the directory chain must grow and remain readable after reload. */
  for (UINT32 i = 0u; i < 8u; i++) {
    char nm[16];
    snprintf(nm, sizeof(nm), "many%02u.txt", (unsigned)i);
    {
      UINT32 m = view.creat(&view, EXFAT_ROOT, nm);
      CHECK(m != 0u);
      CHECK(view.write(&view, m, 0u, nm, 10u) == 10);
    }
  }

  /* Remount and verify directory entry checksums, sizes and data survive. */
  CHECK(view.sync(&view) == 0);
  exfat_unmount(&fs);
  memset(&view, 0, sizeof(view));
  CHECK(exfat_mount(&view, &fs, &dev) == 0);
  for (UINT32 i = 0u; i < 8u; i++) {
    char nm[16];
    snprintf(nm, sizeof(nm), "many%02u.txt", (unsigned)i);
    UINT32 m = view.lookup(&view, EXFAT_ROOT, nm);
    CHECK(m != 0u);
    memset(rb, 0, sizeof(rb));
    CHECK(read_exact(m, 0u, rb, 10u) && memcmp(rb, nm, 10u) == 0);
    CHECK(view.unlink(&view, EXFAT_ROOT, nm) == 0);
    CHECK(view.lookup(&view, EXFAT_ROOT, nm) == 0u);
  }
  f = view.lookup(&view, EXFAT_ROOT, "renamed 长文件名.txt");
  CHECK(f != 0u);
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == 4101u);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(f, 0u, rb, sizeof(big)) && memcmp(rb, big, sizeof(big)) == 0);
  CHECK(view.trunc(&view, f) == 0);
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == 0u);
  CHECK(view.write(&view, f, 0u, "x", 1u) == 1);
  CHECK(read_exact(f, 0u, rb, 1u) && rb[0] == 'x');
  CHECK(view.unlink(&view, EXFAT_ROOT, "renamed 长文件名.txt") == 0);
  CHECK(free_clusters() == 497u); /* root directory grew by one cluster */
  CHECK(view.creat(&view, EXFAT_ROOT, "bad/name") == 0u);
  CHECK(view.lookup(&view, EXFAT_ROOT, "renamed 长文件名.txt") == 0u);
  exfat_unmount(&fs);

  if (failures != 0u) {
    fprintf(stderr, "[EXFAT-RW] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("[EXFAT-RW] %u checks, 0 failures\n", checks);
  return 0;
}
