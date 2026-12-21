/*
 * Host-side check for FAT directories larger than the reader's node table.
 *
 * A FAT directory is materialised into fs/fat/fat.h's fixed node table
 * (FAT_MAX_NODES = 128 slots, node 0 unused, node 1 the volume root), because
 * an inode number *is* an index into that table - there is nowhere else for a
 * name to live. When the table filled up, scan_sector() skipped the rest of
 * the directory and the scan still reported success:
 *
 *   - `ls /mnt/usb/DCIM` listed the first 126 names of a 200-photo card and
 *     exited 0, so nothing on screen said the listing was cut short;
 *   - `cp -r /mnt/usb/DCIM /home` copied 126 of 200 files and reported
 *     success - the one failure mode where a user loses data without noticing;
 *   - `cat` on any later file answered "no such file", which is also what a
 *     genuinely absent name gets, so the two cannot be told apart.
 *
 * FAT keeps its table fixed at 128 slots (an inode number is the index into it)
 * and now answers a full table with an error instead of a short success; exFAT,
 * which has the same property, grows its table on the heap.
 * The reader now returns -1 (rollback included) and says why once in the log.
 *
 * The image is built here sector by sector: a 4 MiB FAT16 volume whose root
 * holds three directories - one with 110 names (fits), one with exactly 6
 * names (fills the table to its last slot) and one with 150 names (does not
 * fit).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR        512u
#define TOTAL_SECTORS 8192u  /* 4 MiB: FAT16, one sector per cluster */
#define DATA_START    65u    /* reserved 1 + FAT 32 + fixed root 32 */
#define MAX_LISTED    200u

static UINT8    image[TOTAL_SECTORS * SECTOR];
static fat_fs_t fs;
static fat_fs_t fs2;         /* a second mount, for the isolated case */
static UINT32   checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* The reader announces a refused directory through kputs; the host test has no
 * serial port, so the symbols only have to exist for the link. */
void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

/* fat.c also carries the debug-only FAT32 writer since PR #68, so it needs this
 * symbol at link time even though this case only reads. A read-only case that
 * ever gets here is a bug: refuse the write and count it. */
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  (void)sector;
  (void)count;
  (void)buf;
  fprintf(stderr, "FAIL device: write attempted by a read-only test\n");
  failures++;
  return -1;
}

/* ---- the block device the reader sees --------------------------------- */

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
  return sector(DATA_START + (clus - 2u));
}

static void fat_set(UINT32 clus, UINT32 value) {
  put16(sector(1u) + clus * 2u, value);
}

/* One 8.3 directory entry. The name is spelled from `base` (up to 4 chars),
 * padded with spaces, extension "TXT". Slots are numbered from 0. */
static void entry(UINT8 *dir, UINT32 slot, const char *base, char ext0,
                  char ext1, char ext2, UINT8 attr, UINT32 first_clus) {
  UINT8 *e = dir + slot * 32u;
  UINTN  i;
  UINTN  n = 0u;

  memset(e, 0, 32);
  /* Stopped at the terminator once: `base[i] != '\0' ? base[i] : ' '`
   * still read base[i] past the end of "." and ".." for the rest of the
   * eight bytes. */
  while (n < 8u && base[n] != '\0') n++;
  for (i = 0; i < 8u; i++) {
    e[i] = (UINT8)(i < n ? (UINT8)base[i] : ' ');
  }
  e[8] = (UINT8)ext0;
  e[9] = (UINT8)ext1;
  e[10] = (UINT8)ext2;
  e[11] = attr;
  put16(e + 26, first_clus & 0xFFFFu);
  put32(e + 28, 0u);
}

/* A directory chain: `count` single-sector clusters starting at `first`. */
static void chain(UINT32 first, UINT32 count) {
  UINT32 i;

  for (i = 0; i < count; i++) {
    fat_set(first + i, (i + 1u < count) ? first + i + 1u : 0xFFFFu);
  }
}

/* Fill one directory with "." / ".." and `names` file entries whose base is
 * <prefix><3 digits>. Returns the entry count written. */
static UINT32 fill_dir(UINT32 first, UINT32 clusters, const char *prefix,
                       UINT32 names) {
  UINT32 made = 0;
  UINT32 c;

  for (c = 0; c < clusters; c++) {
    UINT8 *d = cluster(first + c);
    UINT32 slot;

    memset(d, 0, SECTOR);
    if (c != 0u) {
      continue;
    }
    entry(d, 0, ".", ' ', ' ', ' ', 0x10, first);
    entry(d, 1, "..", ' ', ' ', ' ', 0x10, 0u);
    for (slot = 2; slot < 16u && made < names; slot++, made++) {
      char base[9];

      snprintf(base, sizeof(base), "%s%03u", prefix, (unsigned)made);
      entry(d, slot, base, 'T', 'X', 'T', 0x20, 0u);
    }
  }
  /* Continue on the following clusters of the same chain. */
  for (c = 1; c < clusters; c++) {
    UINT8 *d = cluster(first + c);
    UINT32 slot;

    for (slot = 0; slot < 16u && made < names; slot++, made++) {
      char base[9];

      snprintf(base, sizeof(base), "%s%03u", prefix, (unsigned)made);
      entry(d, slot, base, 'T', 'X', 'T', 0x20, 0u);
    }
  }
  return made;
}

/*
 * Cluster map: MANY 2..8 (7 clusters, 110 names), FILL 9 (6 names, ends with
 * the table exactly full), OVER 10..20 (11 clusters, 150 names).
 */
#define MANY_FIRST  2u
#define MANY_CLUS   7u
#define MANY_NAMES  110u
#define FILL_FIRST  9u
#define FILL_NAMES  8u
#define OVER_FIRST  10u
#define OVER_CLUS   11u
#define OVER_NAMES  150u

static void build_image(void) {
  UINT8 *bpb = sector(0);
  UINT8 *root = sector(DATA_START - 32u); /* root_dir_start = 33 */

  memset(image, 0xEE, sizeof(image));   /* dirty cluster bodies are visible */
  memset(sector(1u), 0, 32u * SECTOR);  /* FAT sectors */
  memset(sector(33u), 0, 32u * SECTOR); /* fixed root directory */

  bpb[0] = 0xEB; bpb[1] = 0x3C; bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);
  bpb[13] = 1;                    /* sectors per cluster */
  put16(bpb + 14, 1);             /* reserved sectors */
  bpb[16] = 1;                    /* number of FATs */
  put16(bpb + 17, 512);           /* root directory entries */
  put16(bpb + 19, TOTAL_SECTORS);
  bpb[21] = 0xF8;
  put16(bpb + 22, 32);            /* sectors per FAT */
  bpb[510] = 0x55;
  bpb[511] = 0xAA;

  fat_set(0, 0xFFF8u);
  fat_set(1, 0xFFFFu);
  chain(MANY_FIRST, MANY_CLUS);
  fat_set(FILL_FIRST, 0xFFFFu);
  chain(OVER_FIRST, OVER_CLUS);

  /* Root: "." / "..", five files, and the three directories under test. */
  entry(root, 0, ".", ' ', ' ', ' ', 0x10, 0u);
  entry(root, 1, "..", ' ', ' ', ' ', 0x10, 0u);
  entry(root, 2, "F1", 'T', 'X', 'T', 0x20, 0u);
  entry(root, 3, "F2", 'T', 'X', 'T', 0x20, 0u);
  entry(root, 4, "F3", 'T', 'X', 'T', 0x20, 0u);
  entry(root, 5, "F4", 'T', 'X', 'T', 0x20, 0u);
  entry(root, 6, "F5", 'T', 'X', 'T', 0x20, 0u);
  entry(root, 7, "MANY", ' ', ' ', ' ', 0x10, MANY_FIRST);
  entry(root, 8, "FILL", ' ', ' ', ' ', 0x10, FILL_FIRST);
  entry(root, 9, "OVER", ' ', ' ', ' ', 0x10, OVER_FIRST);
  /* slot 10 stays zero: the end-of-directory marker */

  CHECK(fill_dir(MANY_FIRST, MANY_CLUS, "M", MANY_NAMES) == MANY_NAMES);
  CHECK(fill_dir(FILL_FIRST, 1u, "F", FILL_NAMES) == FILL_NAMES);
  CHECK(fill_dir(OVER_FIRST, OVER_CLUS, "O", OVER_NAMES) == OVER_NAMES);
}

/* ---- assertions -------------------------------------------------------- */

typedef struct {
  char   seen[MAX_LISTED][16];
  UINT32 n;
} listing_t;

static void list_cb(void *arg, UINT32 ino, const char *name) {
  listing_t *l = (listing_t *)arg;

  (void)ino;
  if (l->n < MAX_LISTED) {
    memset(l->seen[l->n], 0, sizeof(l->seen[l->n]));
    strncpy(l->seen[l->n], name, sizeof(l->seen[l->n]) - 1u);
  }
  l->n++; /* count past the buffer too: a duplicate is then visible */
}

static int has_name(const listing_t *l, const char *want) {
  UINT32 i;

  for (i = 0; i < l->n && i < MAX_LISTED; i++) {
    if (strcmp(l->seen[i], want) == 0) {
      return 1;
    }
  }
  return 0;
}

static void mount_dev(blkdev_t *dev) {
  memset(dev, 0, sizeof(*dev));
  dev->name = "fat-capacity-selftest";
  dev->sector_count = TOTAL_SECTORS;
  dev->block_size = SECTOR;
  dev->flags = BLKDEV_FLAG_READONLY;
}

int main(void) {
  static listing_t ls;
  blkdev_t dev;
  UINT32 root_ino, many, fill, over;

  build_image();
  mount_dev(&dev);

  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fs.fat_type == 16u);

  /* 1. The root itself is small: it lists in full and its directories resolve.
   */
  memset(&ls, 0, sizeof(ls));
  CHECK(fat_readdir(&fs, FAT_ROOT_INO, list_cb, &ls) == 0);
  CHECK(ls.n == 8u);
  CHECK(has_name(&ls, "MANY"));
  CHECK(has_name(&ls, "FILL"));
  CHECK(has_name(&ls, "OVER"));
  CHECK(fs.used_nodes == 10u); /* root node + 8 names */

  /* 2. A directory that fits the table lists every name, including the last. */
  many = fat_lookup(&fs, FAT_ROOT_INO, "many");
  CHECK(many != 0u);
  memset(&ls, 0, sizeof(ls));
  CHECK(fat_readdir(&fs, many, list_cb, &ls) == 0);
  CHECK(ls.n == MANY_NAMES);
  CHECK(has_name(&ls, "M000.TXT"));
  CHECK(has_name(&ls, "M109.TXT"));
  CHECK(fat_lookup(&fs, many, "m109.txt") != 0u);

  /* 3. A directory with exactly six more names fills the table's last slot:
   *    that is still a complete listing and must keep working. */
  fill = fat_lookup(&fs, FAT_ROOT_INO, "fill");
  CHECK(fill != 0u);
  memset(&ls, 0, sizeof(ls));
  CHECK(fat_readdir(&fs, fill, list_cb, &ls) == 0);
  CHECK(ls.n == FILL_NAMES);
  CHECK(fs.used_nodes == FAT_MAX_NODES);

  /* 4. The 150-name directory no longer fits. It must say so, not hand back
   *    the names that happened to fit. */
  over = fat_lookup(&fs, FAT_ROOT_INO, "over");
  CHECK(over != 0u);
  CHECK(fat_readdir(&fs, over, list_cb, &ls) == -1);
  CHECK(fat_readdir(&fs, over, list_cb, &ls) == -1); /* retry: same answer */
  CHECK(fs.used_nodes == FAT_MAX_NODES);             /* rolled back exactly */
  CHECK(fat_lookup(&fs, over, "O000.TXT") == 0u);    /* nothing half-resolved */

  /* 5. A refused directory leaves the ones already scanned intact. */
  memset(&ls, 0, sizeof(ls));
  CHECK(fat_readdir(&fs, FAT_ROOT_INO, list_cb, &ls) == 0);
  CHECK(ls.n == 8u);
  memset(&ls, 0, sizeof(ls));
  CHECK(fat_readdir(&fs, many, list_cb, &ls) == 0);
  CHECK(ls.n == MANY_NAMES);

  fat_unmount(&fs);

  /* 6. The same volume on a fresh mount: a single oversized directory is
   *    refused on its own, with the table otherwise empty. This is the shape a
   *    real card has (`/mnt/usb/DCIM` with 200 photos). */
  CHECK(fat_mount(&fs2, &dev) == 0);
  root_ino = fat_lookup(&fs2, FAT_ROOT_INO, "over");
  CHECK(root_ino != 0u);
  memset(&ls, 0, sizeof(ls));
  CHECK(fat_readdir(&fs2, root_ino, list_cb, &ls) == -1);
  CHECK(ls.n == 0u); /* a refused listing hands back no prefix at all */
  CHECK(fs2.used_nodes == 10u); /* only the root's own entries survive */
  CHECK(fat_lookup(&fs2, root_ino, "O149.TXT") == 0u);
  fat_unmount(&fs2);

  printf("[FAT-CAPACITY-TEST] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
