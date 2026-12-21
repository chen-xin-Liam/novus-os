/*
 * Host check for the debug-crash-dump FAT32 path.
 *
 * Builds a 64 MiB FAT32 image whose volume label is DEBUG_FAT32, writes the
 * four bundle names through the low-level writer, remounts and reads them
 * back. Also checks that a differently labelled volume is reported honestly.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR        512u
#define TOTAL_SECTORS 131072u
#define FAT_SECTORS   128u
#define DATA_START    (1u + FAT_SECTORS)

static UINT8   image[TOTAL_SECTORS * SECTOR];
static UINT8   image_other[TOTAL_SECTORS * SECTOR];
static fat_fs_t fs;
static fat_fs_t fs2;
static UINT32   checks;
static UINT32   failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

static blkdev_t dev = {
  .name = "testdebug",
  .sector_count = TOTAL_SECTORS,
  .block_size = 512u,
  .flags = 0u,
};

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(buf, image + (UINTN)sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(image + (UINTN)sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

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

/* One FAT32 entry out of the image's first FAT copy. */
static UINT32 fat32_word(const UINT8 *img, UINT32 clus) {
  const UINT8 *p = img + (UINTN)1u * SECTOR + (UINTN)clus * 4u;
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static void build_image(UINT8 *img, const char *label11) {
  UINT8 *bpb = img;
  UINT8 *fat = img + (UINTN)1u * SECTOR;
  UINT8 *root = img + (UINTN)DATA_START * SECTOR;
  UINT32 i;

  memset(img, 0, (size_t)TOTAL_SECTORS * SECTOR);
  put16(bpb + 11, 512u);
  bpb[13] = 1u;
  put16(bpb + 14, 1u);
  bpb[16] = 1u;
  put16(bpb + 17, 0u);
  put16(bpb + 19, 0u);
  put16(bpb + 22, 0u);
  put32(bpb + 32, TOTAL_SECTORS);
  put32(bpb + 36, FAT_SECTORS);
  put32(bpb + 44, 2u);
  memcpy(bpb + 82, "FAT32   ", 8u);
  bpb[510] = 0x55u;
  bpb[511] = 0xAAu;

  put32(fat + 0u, 0x0FFFFFF8u);
  put32(fat + 4u, 0x0FFFFFFFu);
  put32(fat + 8u, 0x0FFFFFFFu); /* root directory cluster */
  for (i = 0u; i < 11u; i++) {
    root[i] = (UINT8)label11[i];
  }
  root[11] = 0x08u; /* volume label */
}

static int read_back(const char *name, const char *want, UINT32 want_len) {
  UINT8 out[512];
  UINT32 ino = fat_lookup(&fs2, FAT_ROOT_INO, name);
  UINT64 size = 0u;
  UINT16 mode = 0u;
  INT64 n;

  if (ino == 0u || fat_stat(&fs2, ino, &size, &mode) != 0 ||
      size != want_len) {
    return 0;
  }
  memset(out, 0, sizeof(out));
  n = fat_read(&fs2, ino, 0u, out, want_len);
  return n == (INT64)want_len && memcmp(out, want, want_len) == 0;
}

int main(void) {
  const char payload[] = "NOVUS DEBUG CRASH BUNDLE PAYLOAD";
  const char short_payload[] = "SHORT";
  char label[12];
  UINT32 i;

  build_image(image, "DEBUG_FAT32");
  build_image(image_other, "OTHERDISK  ");

  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fs.fat_type == 32u);
  CHECK(fat_volume_label(&fs, label) == 0);
  CHECK(strcmp(label, "DEBUG_FAT32") == 0);

  CHECK(fat_write_file(&fs, "BSOD.TXT", payload, sizeof(payload) - 1u) == 0);
  CHECK(fat_write_file(&fs, "SERIAL.LOG", payload, sizeof(payload) - 1u) == 0);
  CHECK(fat_write_file(&fs, "HWTABLE.TXT", payload,
                       sizeof(payload) - 1u) == 0);
  CHECK(fat_write_file(&fs, "MEMDUMP.BIN", payload,
                       sizeof(payload) - 1u) == 0);
  fat_unmount(&fs);

  CHECK(fat_mount(&fs2, &dev) == 0);
  CHECK(read_back("BSOD.TXT", payload, sizeof(payload) - 1u));
  CHECK(read_back("SERIAL.LOG", payload, sizeof(payload) - 1u));
  CHECK(read_back("HWTABLE.TXT", payload, sizeof(payload) - 1u));
  CHECK(read_back("MEMDUMP.BIN", payload, sizeof(payload) - 1u));

  /* Replacing a file must truncate the old cluster chain. */
  CHECK(fat_write_file(&fs2, "BSOD.TXT", short_payload,
                       sizeof(short_payload) - 1u) == 0);
  fat_unmount(&fs2);
  CHECK(fat_mount(&fs2, &dev) == 0);
  CHECK(read_back("BSOD.TXT", short_payload,
                  sizeof(short_payload) - 1u));
  fat_unmount(&fs2);

  /* A volume whose reserved FAT nibble is set. Only the low 28 bits of a FAT32
   * entry say whether a cluster is free: 0xF0000000 is an *unused* cluster to
   * every other implementation, but this scan compared the whole 32-bit word
   * against zero, so a disk with 0xF in those bits looked full and the dump
   * was refused. The writer also cleared that nibble on its own updates, which
   * throws away whatever the formatter put there. */
  build_image(image, "DEBUG_FAT32");
  for (i = 3u; i < FAT_SECTORS * (SECTOR / 4u); i++) {
    put32(image + (UINTN)1u * SECTOR + (UINTN)i * 4u, 0xF0000000u);
  }
  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fat_write_file(&fs, "BSOD.TXT", payload, sizeof(payload) - 1u) == 0);
  {
    UINT32 clus;
    UINT32 found = 0u;

    for (clus = 3u; clus < FAT_SECTORS * (SECTOR / 4u); clus++) {
      if ((fat32_word(image, clus) & 0x0FFFFFFFu) != 0u) {
        found = clus;
        break;
      }
    }
    CHECK(found != 0u);
    if (found != 0u) {
      CHECK((fat32_word(image, found) & 0xF0000000u) == 0xF0000000u);
    }
  }
  fat_unmount(&fs);

  /* A different label must not be mistaken for the dump volume. */
  memcpy(image, image_other, sizeof(image));
  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fat_volume_label(&fs, label) == 0);
  CHECK(strcmp(label, "DEBUG_FAT32") != 0);
  fat_unmount(&fs);

  if (failures != 0u) {
    fprintf(stderr, "%u/%u checks failed\n", failures, checks);
    return 1;
  }
  printf("fat-debug-write-selftest: %u checks passed\n", checks);
  return 0;
}
