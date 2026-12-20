/*
 * Host-side check for FAT directory names: the reader must show a volume the
 * way the media records it, and must resolve a component the way FAT itself
 * does - case-insensitively.
 *
 * Two separate defects used to hide behind the same screenshot:
 *
 *   1. The VT-NTRes byte (offset 12 of a short name entry) carries the case
 *      the entry was created with: bit 0x08 lower-cases the 8.3 base, bit
 *      0x10 lower-cases the extension. Windows, macOS and Linux vfat all
 *      write "readme.txt" as "README  TXT" plus 0x18 in that byte, so the
 *      reader showed README.TXT for a file every other OS shows as
 *      readme.txt.
 *   2. fat_lookup() compared the typed component byte for byte. FAT is a
 *      case-insensitive file system: with the name on screen being
 *      "README.TXT" and the name in the shell being "readme.txt", `cat`
 *      answered "no such file" for a file that is plainly there. exFAT and
 *      NTFS in this same tree already fold case (fs/exfat/exfat.c fold()).
 *
 * The image below is built here, sector by sector, instead of being read from
 * a fixture: it covers an all-caps entry, an entry with only the base
 * lower-cased, only the extension lower-cased, both lower-cased, a directory
 * with a lower-cased base, a nested entry inside that directory, and the 0x05
 * escape (a first byte of 0xE5, which is how FAT stores a name whose first
 * character would otherwise read as "deleted").
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR        512u
#define TOTAL_SECTORS 8192u  /* 4 MiB: FAT16, one sector per cluster */
#define CLUSTER_BYTES SECTOR
#define DATA_START_SECTOR 65u /* reserved 1 + FAT 32 + fixed root 32 */

static UINT8  image[TOTAL_SECTORS * SECTOR];
static fat_fs_t fs;
static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* ---- the block device the reader sees --------------------------------- */

/* The reader logs a refused directory through kputs; the host test has no
 * serial port, so it only has to exist for the link. */
/* fat.c has carried the debug-only FAT32 writer since PR #68, so it needs this
 * symbol at link time even though this case only reads. A read-only case that
 * ever gets here is a bug: refuse the write and count it instead of letting a
 * silent success hide the reason. */
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  (void)sector;
  (void)count;
  (void)buf;
  fprintf(stderr, "FAIL device: write attempted by a read-only test\n");
  failures++;
  return -1;
}

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    fprintf(stderr, "FAIL device: read sector %llu count %llu out of range\n",
            (unsigned long long)sector, (unsigned long long)count);
    failures++;
    return -1;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

/* ---- building the volume ---------------------------------------------- */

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

static UINT8 *sector(UINT32 n) { return image + (UINTN)n * SECTOR; }

static UINT8 *cluster(UINT32 clus) {
  return sector(DATA_START_SECTOR + (clus - 2u));
}

static void fat_set(UINT32 clus, UINT32 value) {
  put16(sector(1u) + clus * 2u, value);
}

/* One 8.3 directory entry. `raw` is exactly 11 bytes: the name as stored on
 * the medium. `ntres` is the VT-NTRes case byte. */
static void entry(UINT8 *dir, UINT32 slot, const char raw[11], UINT8 attr,
                  UINT8 ntres, UINT32 first_clus, UINT32 size) {
  UINT8 *e = dir + slot * 32u;

  memset(e, 0, 32);
  memcpy(e, raw, 11);
  e[11] = attr;
  e[12] = ntres;
  put16(e + 26, first_clus & 0xFFFFu);
  put32(e + 28, size);
}

static void build_image(void) {
  UINT8 *bpb = sector(0);
  UINT8 *root = sector(DATA_START_SECTOR - 32u); /* root_dir_start = 33 */
  UINT8 *sub;
  UINT32 i;
  static const UINT8 esc[11] = { 0x05u, 'X', ' ', ' ', ' ', ' ', ' ', ' ',
                                 'T', 'X', 'T' };

  memset(image, 0xEE, sizeof(image));   /* dirty cluster bodies are visible */
  memset(sector(1u), 0, 32u * SECTOR);  /* FAT sectors */
  memset(sector(33u), 0, 32u * SECTOR); /* fixed root directory */

  /* BPB, FAT16. */
  bpb[0] = 0xEB; bpb[1] = 0x3C; bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);        /* bytes per sector */
  bpb[13] = 1;                    /* sectors per cluster */
  put16(bpb + 14, 1);             /* reserved sectors */
  bpb[16] = 1;                    /* number of FATs */
  put16(bpb + 17, 512);           /* root directory entries */
  put16(bpb + 19, TOTAL_SECTORS); /* total sectors (16-bit form) */
  bpb[21] = 0xF8;                 /* media descriptor: fixed disk */
  put16(bpb + 22, 32);            /* sectors per FAT (32 * 512 = 16384 B) */
  put16(bpb + 24, 32);            /* sectors per track, unused */
  put16(bpb + 26, 64);            /* heads, unused */
  bpb[510] = 0x55;
  bpb[511] = 0xAA;

  /* FAT: clusters 2..7 are single-cluster chains. */
  fat_set(0, 0xFFF8u);
  fat_set(1, 0xFFFFu);
  for (i = 2; i <= 7u; i++) {
    fat_set(i, 0xFFFFu);
  }

  /* Root directory. Slots 0/1 are the directory's own "." and "..". */
  entry(root, 0, ".          ", 0x10, 0x00, 0u, 0u);
  entry(root, 1, "..         ", 0x10, 0x00, 0u, 0u);
  entry(root, 2, "README  TXT", 0x20, 0x18, 2u, 5u);  /* readme.txt */
  entry(root, 3, "DOC     HTM", 0x20, 0x10, 3u, 6u);  /* DOC.htm */
  entry(root, 4, "DATA    BIN", 0x20, 0x00, 4u, 3u);  /* DATA.BIN */
  entry(root, 5, "MUSIC      ", 0x10, 0x08, 5u, 0u);  /* music/ */
  entry(root, 6, (const char *)esc, 0x20, 0x18, 7u, 1u); /* 0xE5x.txt */
  /* slot 7 stays zero: the end-of-directory marker */

  memcpy(cluster(2), "hello", 5);
  memcpy(cluster(3), "<html>", 6);
  memcpy(cluster(4), "bin", 3);
  memcpy(cluster(7), "z", 1);

  /* Subdirectory "music", one cluster. */
  sub = cluster(5);
  memset(sub, 0, CLUSTER_BYTES);
  entry(sub, 0, ".          ", 0x10, 0x00, 5u, 0u);
  entry(sub, 1, "..         ", 0x10, 0x00, 0u, 0u);
  entry(sub, 2, "INNER   TXT", 0x20, 0x18, 6u, 4u); /* inner.txt */
  memcpy(cluster(6), "nest", 4);
}

/* ---- assertions -------------------------------------------------------- */

typedef struct {
  char seen[8][16];
  UINT32 n;
} listing_t;

static void list_cb(void *arg, UINT32 ino, const char *name) {
  listing_t *l = (listing_t *)arg;

  (void)ino;
  if (l->n < 8u) {
    memset(l->seen[l->n], 0, sizeof(l->seen[l->n]));
    strncpy(l->seen[l->n], name, sizeof(l->seen[l->n]) - 1u);
    l->n++;
  }
}

static int has_name(const listing_t *l, const char *want) {
  UINT32 i;

  for (i = 0; i < l->n; i++) {
    if (strcmp(l->seen[i], want) == 0) {
      return 1;
    }
  }
  return 0;
}

static int read_file(UINT32 ino, char *out, UINT32 cap) {
  INT64 n = fat_read(&fs, ino, 0, out, cap - 1u);

  if (n < 0) {
    return -1;
  }
  out[n] = '\0';
  return (int)n;
}

int main(void) {
  listing_t root_ls;
  blkdev_t dev;
  char buf[64];
  UINT32 readme, readme_upper, doc, data, music, esc, inner;
  UINT64 size = 0;
  UINT16 mode = 0;

  build_image();
  memset(&dev, 0, sizeof(dev));
  dev.name = "fat-selftest";
  dev.sector_count = TOTAL_SECTORS;
  dev.block_size = SECTOR;
  dev.flags = BLKDEV_FLAG_READONLY;

  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fs.fat_type == 16u);

  /* 1. Names come back the way the media says they are spelled. */
  memset(&root_ls, 0, sizeof(root_ls));
  CHECK(fat_readdir(&fs, FAT_ROOT_INO, list_cb, &root_ls) == 0);
  CHECK(root_ls.n == 5u);
  CHECK(has_name(&root_ls, "readme.txt"));
  CHECK(has_name(&root_ls, "DOC.htm"));
  CHECK(has_name(&root_ls, "DATA.BIN"));
  CHECK(has_name(&root_ls, "music"));
  CHECK(has_name(&root_ls, "\xE5x.txt"));
  CHECK(!has_name(&root_ls, "README.TXT")); /* the raw 8.3 spelling */
  CHECK(!has_name(&root_ls, "MUSIC"));      /* base lower-cased on media */

  /* 2. Lookups fold case, exactly like the VFAT driver that wrote them. */
  readme       = fat_lookup(&fs, FAT_ROOT_INO, "readme.txt");
  readme_upper = fat_lookup(&fs, FAT_ROOT_INO, "README.TXT");
  CHECK(readme != 0u);
  CHECK(readme == readme_upper);
  CHECK(readme == fat_lookup(&fs, FAT_ROOT_INO, "ReAdMe.TxT"));

  doc = fat_lookup(&fs, FAT_ROOT_INO, "doc.htm");
  CHECK(doc != 0u);
  CHECK(doc == fat_lookup(&fs, FAT_ROOT_INO, "DOC.HTM"));

  data = fat_lookup(&fs, FAT_ROOT_INO, "data.bin");
  CHECK(data != 0u);
  CHECK(data == fat_lookup(&fs, FAT_ROOT_INO, "Data.Bin"));

  music = fat_lookup(&fs, FAT_ROOT_INO, "music");
  CHECK(music != 0u);
  CHECK(music == fat_lookup(&fs, FAT_ROOT_INO, "MUSIC"));
  CHECK(fat_stat(&fs, music, &size, &mode) == 0);
  CHECK(mode == VFS_MODE_DIR);

  esc = fat_lookup(&fs, FAT_ROOT_INO, "\xE5x.txt");
  CHECK(esc != 0u);

  /* 3. Content and size still follow the entry. */
  CHECK(read_file(readme, buf, sizeof(buf)) == 5);
  CHECK(strcmp(buf, "hello") == 0);
  CHECK(fat_stat(&fs, readme, &size, &mode) == 0);
  CHECK(size == 5u);
  CHECK(mode == VFS_MODE_FILE);
  CHECK(read_file(doc, buf, sizeof(buf)) == 6);
  CHECK(strcmp(buf, "<html>") == 0);
  CHECK(read_file(data, buf, sizeof(buf)) == 3);
  CHECK(strcmp(buf, "bin") == 0);
  CHECK(read_file(esc, buf, sizeof(buf)) == 1);
  CHECK(strcmp(buf, "z") == 0);

  /* 4. A directory entry resolves inside its parent, either spelling. */
  inner = fat_lookup(&fs, music, "inner.txt");
  CHECK(inner != 0u);
  CHECK(inner == fat_lookup(&fs, music, "INNER.TXT"));
  CHECK(read_file(inner, buf, sizeof(buf)) == 4);
  CHECK(strcmp(buf, "nest") == 0);

  /* 5. Absent names stay absent. */
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "readme.txt ") == 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "readme.txt.bak") == 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "readm") == 0u);

  fat_unmount(&fs);

  printf("[FAT-NAME-TEST] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
