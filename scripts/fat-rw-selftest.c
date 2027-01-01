/* Host-side read-write check for the FAT12/16/32 VFS adapter.
 *
 * Drives the public vfs_fs_t operations from fs/fat/vfs_fat.c against
 * synthetic FAT12, FAT16 and FAT32 volumes, including long (UTF-8) names,
 * directory creation/removal, sparse writes, rename, root-directory growth on
 * FAT32, and a full remount to verify on-disk persistence.
 *
 * Build/run: scripts/fat-rw-selftest.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR 512u
#define ROOT_INO FAT_ROOT_INO

static UINT8 *image;
static UINT32 image_sectors;
static UINT32 img_reserved, img_fat_size, img_num_fats;
static UINT8  img_type;
static blkdev_t dev;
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

static void put16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > image_sectors) return -1;
  memcpy(buf, image + (UINTN)sector * SECTOR, (UINTN)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > image_sectors) return -1;
  memcpy(image + (UINTN)sector * SECTOR, buf, (UINTN)count * SECTOR);
  return 0;
}

static void raw_fat_set(UINT8 *fat, UINT32 clus, UINT32 value) {
  if (img_type == 12u) {
    UINT32 pos = clus + (clus / 2u);
    UINT8  b0 = fat[pos], b1 = fat[pos + 1u];

    if ((clus & 1u) != 0u) {
      fat[pos] = (UINT8)((b0 & 0x0Fu) | ((value & 0x0Fu) << 4));
      fat[pos + 1u] = (UINT8)((value >> 4) & 0xFFu);
    } else {
      fat[pos] = (UINT8)(value & 0xFFu);
      fat[pos + 1u] = (UINT8)((b1 & 0xF0u) | ((value >> 8) & 0x0Fu));
    }
  } else if (img_type == 16u) {
    put16(fat + clus * 2u, value & 0xFFFFu);
  } else {
    put32(fat + clus * 4u, value & 0x0FFFFFFFu);
  }
}

/* Build a clean volume image for `type` (12, 16 or 32). */
static int build_volume(UINT8 type) {
  UINT32 total, reserved, fat_size, num_fats, root_entries, root_cluster;
  UINT8 *bpb;

  if (type == 32u) {
    reserved = 32u;
    fat_size = 600u;
    num_fats = 2u;
    root_entries = 0u;
    total = 68000u; /* 66,768 data clusters -> FAT32 */
    root_cluster = 2u;
  } else if (type == 16u) {
    reserved = 1u;
    fat_size = 20u;
    num_fats = 2u;
    root_entries = 512u;
    total = 5000u; /* 4,927 data clusters -> FAT16 */
    root_cluster = 0u;
  } else {
    reserved = 1u;
    fat_size = 9u;
    num_fats = 2u;
    root_entries = 224u;
    total = 2880u; /* 2,847 data clusters -> FAT12 */
    root_cluster = 0u;
  }
  free(image);
  image = (UINT8 *)calloc((size_t)total * SECTOR, 1);
  if (image == NULL) return -1;
  image_sectors = total;
  img_type = type;
  img_reserved = reserved;
  img_fat_size = fat_size;
  img_num_fats = num_fats;

  bpb = image;
  bpb[0] = 0xEB;
  bpb[1] = 0x3C;
  bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);
  bpb[13] = 1u;
  put16(bpb + 14, reserved);
  bpb[16] = (UINT8)num_fats;
  put16(bpb + 17, root_entries);
  if (total < 65536u) {
    put16(bpb + 19, total);
    put32(bpb + 32, 0u);
  } else {
    put16(bpb + 19, 0u);
    put32(bpb + 32, total);
  }
  bpb[21] = 0xF8u;
  put16(bpb + 22, (type == 32u) ? 0u : fat_size);
  put32(bpb + 36, (type == 32u) ? fat_size : 0u);
  put32(bpb + 44, root_cluster);
  bpb[510] = 0x55u;
  bpb[511] = 0xAAu;

  for (UINT32 f = 0u; f < num_fats; f++) {
    UINT8 *fat = image + (UINTN)(reserved + f * fat_size) * SECTOR;

    raw_fat_set(fat, 0u, (type == 32u) ? 0x0FFFFFF8u
                        : (type == 16u) ? 0xFFF8u : 0x0FF8u);
    raw_fat_set(fat, 1u, (type == 32u) ? 0x0FFFFFFFu
                        : (type == 16u) ? 0xFFFFu : 0x0FFFu);
    if (type == 32u) {
      raw_fat_set(fat, 2u, 0x0FFFFFFFu);
    }
  }
  return 0;
}

static int read_exact(vfs_fs_t *v, UINT32 ino, UINT64 off, void *buf,
                      UINT32 len) {
  return v->read(v, ino, off, buf, len) == (INT64)len;
}

static UINT64 free_clusters(vfs_fs_t *v, UINT32 cluster_bytes) {
  UINT64 total = 0u, freeb = 0u;

  if (v->statfs(v, &total, &freeb, NULL) != 0) return ~0ULL;
  return freeb / cluster_bytes;
}

static void test_type(UINT8 type) {
  fat_fs_t fs;
  vfs_fs_t view;
  UINT8 big[1500], rb[4300], tail[5] = { 9, 8, 7, 6, 5 };
  UINT64 free0, sz = 0u;
  UINT32 f, d, inner, many_expected;

  memset(&dev, 0, sizeof(dev));
  dev.name = "fat-rw-selftest";
  dev.flags = 0u;
  CHECK(build_volume(type) == 0);
  dev.sector_count = image_sectors;
  dev.block_size = SECTOR;
  memset(&fs, 0, sizeof(fs));
  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fs.fat_type == type);
  fat_vfs_init(&view, &fs);
  CHECK(view.readonly == 0u);
  CHECK(view.creat != NULL && view.mkdir != NULL && view.unlink != NULL &&
        view.write != NULL && view.trunc != NULL && view.rename != NULL &&
        view.stat != NULL && view.statfs != NULL);
  free0 = free_clusters(&view, SECTOR);
  CHECK(free0 != ~0ULL && free0 > 100u);

  f = view.creat(&view, ROOT_INO, "hello.txt");
  CHECK(f != 0u);
  CHECK(view.lookup(&view, ROOT_INO, "HELLO.TXT") == f);
  CHECK(view.write(&view, f, 0u, "Hello FAT!\n", 11u) == 11);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(&view, f, 0u, rb, 11u) &&
        memcmp(rb, "Hello FAT!\n", 11u) == 0);
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == 11u);
  CHECK(free_clusters(&view, SECTOR) == free0 - 1u);

  for (UINT32 i = 0u; i < sizeof(big); i++) big[i] = (UINT8)(i * 7u + 3u);
  CHECK(view.write(&view, f, 0u, big, sizeof(big)) == (INT64)sizeof(big));
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(&view, f, 0u, rb, sizeof(big)) &&
        memcmp(rb, big, sizeof(big)) == 0);
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == sizeof(big));
  CHECK(free_clusters(&view, SECTOR) == free0 - 3u);

  /* Sparse write past EOF zero-fills the hole and grows the chain. */
  CHECK(view.write(&view, f, 4096u, tail, sizeof(tail)) == (INT64)sizeof(tail));
  CHECK(view.stat(&view, f, &sz, NULL) == 0 && sz == 4101u);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(&view, f, 1500u, rb, 2596u));
  {
    int zero = 1;

    for (UINT32 i = 0u; i < 2596u; i++) {
      if (rb[i] != 0u) { zero = 0; break; }
    }
    CHECK(zero);
  }
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(&view, f, 4096u, rb, 5u) && memcmp(rb, tail, 5u) == 0);
  CHECK(free_clusters(&view, SECTOR) == free0 - 9u);

  d = view.mkdir(&view, ROOT_INO, "Dir 中文 Long");
  CHECK(d != 0u);
  inner = view.creat(&view, d, "inner.bin");
  CHECK(inner != 0u);
  CHECK(view.write(&view, inner, 0u, "inside", 6u) == 6);
  CHECK(read_exact(&view, inner, 0u, rb, 6u) &&
        memcmp(rb, "inside", 6u) == 0);
  CHECK(view.unlink(&view, ROOT_INO, "Dir 中文 Long") == -1); /* not empty */
  CHECK(view.unlink(&view, d, "inner.bin") == 0);
  CHECK(view.unlink(&view, ROOT_INO, "Dir 中文 Long") == 0);
  CHECK(view.lookup(&view, ROOT_INO, "Dir 中文 Long") == 0u);
  CHECK(free_clusters(&view, SECTOR) == free0 - 9u);

  CHECK(view.rename(&view, ROOT_INO, "hello.txt", ROOT_INO,
                    "renamed 长文件名.txt") == 0);
  CHECK(view.lookup(&view, ROOT_INO, "hello.txt") == 0u);
  f = view.lookup(&view, ROOT_INO, "renamed 长文件名.txt");
  CHECK(f != 0u);
  memset(rb, 0, sizeof(rb));
  CHECK(read_exact(&view, f, 0u, rb, 32u) && memcmp(rb, big, 32u) == 0);

  /* Eight lowercase names need short+LFN slots and grow the FAT32 root
   * directory past its first cluster. */
  for (UINT32 i = 0u; i < 8u; i++) {
    char nm[16];

    snprintf(nm, sizeof(nm), "many%02u.txt", (unsigned)i);
    inner = view.creat(&view, ROOT_INO, nm);
    CHECK(inner != 0u);
    CHECK(view.write(&view, inner, 0u, nm, 10u) == 10);
    CHECK(read_exact(&view, inner, 0u, rb, 10u) &&
          memcmp(rb, nm, 10u) == 0);
  }
  many_expected = (type == 32u) ? 1u : 0u;
  CHECK(free_clusters(&view, SECTOR) == free0 - 17u - many_expected);

  /* Full remount: parsed from the on-disk directory entries. */
  {
    fat_fs_t fs2;
    vfs_fs_t view2;

    memset(&fs2, 0, sizeof(fs2));
    CHECK(fat_mount(&fs2, &dev) == 0);
    CHECK(fs2.fat_type == type);
    fat_vfs_init(&view2, &fs2);
    CHECK(view2.readonly == 0u);
    for (UINT32 i = 0u; i < 8u; i++) {
      char nm[16];
      UINT32 ino;

      snprintf(nm, sizeof(nm), "many%02u.txt", (unsigned)i);
      ino = view2.lookup(&view2, ROOT_INO, nm);
      CHECK(ino != 0u);
      memset(rb, 0, sizeof(rb));
      if (ino != 0u) {
        CHECK(read_exact(&view2, ino, 0u, rb, 10u) &&
              memcmp(rb, nm, 10u) == 0);
      }
    }
    f = view2.lookup(&view2, ROOT_INO, "renamed 长文件名.txt");
    CHECK(f != 0u);
    memset(rb, 0, sizeof(rb));
    if (f != 0u) {
      CHECK(read_exact(&view2, f, 0u, rb, 32u) &&
            memcmp(rb, big, 32u) == 0);
      CHECK(view2.trunc(&view2, f) == 0);
      CHECK(view2.stat(&view2, f, &sz, NULL) == 0 && sz == 0u);
      CHECK(free_clusters(&view2, SECTOR) == free0 - 8u - many_expected);
    }
    for (UINT32 i = 0u; i < 8u; i++) {
      char nm[16];

      snprintf(nm, sizeof(nm), "many%02u.txt", (unsigned)i);
      CHECK(view2.unlink(&view2, ROOT_INO, nm) == 0);
    }
    CHECK(view2.unlink(&view2, ROOT_INO, "renamed 长文件名.txt") == 0);
    CHECK(view2.lookup(&view2, ROOT_INO, "renamed 长文件名.txt") == 0u);
    CHECK(free_clusters(&view2, SECTOR) == free0 - many_expected);
  }

  /* Read-only medium: the write hooks must refuse and not touch the image. */
  {
    fat_fs_t fs3;
    vfs_fs_t view3;

    dev.flags = BLKDEV_FLAG_READONLY;
    memset(&fs3, 0, sizeof(fs3));
    CHECK(fat_mount(&fs3, &dev) == 0);
    fat_vfs_init(&view3, &fs3);
    CHECK(view3.readonly == 1u);
    CHECK(view3.creat(&view3, ROOT_INO, "nope.txt") == 0u);
    CHECK(view3.mkdir(&view3, ROOT_INO, "nope") == 0u);
    CHECK(view3.unlink(&view3, ROOT_INO, "x") == -1);
    CHECK(view3.write(&view3, 2u, 0u, "x", 1u) == -1);
    dev.flags = 0u;
  }
  free(image);
  image = NULL;
}

int main(void) {
  test_type(12u);
  test_type(16u);
  test_type(32u);
  if (failures != 0) {
    fprintf(stderr, "[FAT-RW] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("[FAT-RW] %u checks, 0 failures\n", checks);
  return 0;
}
