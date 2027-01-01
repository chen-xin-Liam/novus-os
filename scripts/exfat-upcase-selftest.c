/*
 * Host-side check for exFAT name folding through the volume's up-case table.
 *
 * exFAT is case-insensitive through a table the volume itself carries: a
 * run-length compressed list of UTF-16 mappings in a 0x82 root entry. The
 * reader ignored it and folded ASCII bytes only, so on a volume written by
 * Windows or macOS every non-ASCII case pair was unreachable through lookup -
 * "Caf\u00e9.txt" could not be opened as "CAF\u00c9.TXT", and the same held for Greek,
 * Cyrillic and full-width names. The listing showed the name, the open did
 * not.
 *
 * What this file pins down:
 *
 *   - the table is decoded from its run-length form (0xFFFF starts a run of
 *     units that map to themselves, every other value maps the next unit);
 *   - the table data is followed through its cluster chain, not just its
 *     first cluster - the table below spans three clusters of 512 bytes;
 *   - the table checksum is checked, so a torn copy is ignored instead of
 *     folding wrongly;
 *   - a missing table, a wrong checksum and a table whose run overruns its
 *     own unit count all fall back to ASCII folding - all or nothing, never
 *     half a table;
 *   - folding maps code points, not UTF-8 bytes, so a name with an accent is
 *     not the same as one without;
 *   - ASCII folding keeps working in every case.
 *
 * The 256 KiB image is built here sector by sector, including the boot-region
 * checksum, and every directory entry set is stamped with the checksum the
 * reader verifies.
 *
 * The last group covers directory capacity. The node table that holds the
 * volume's entries used to be 256 fixed slots shared by the whole volume, and
 * the root takes one: a directory of 255 files filled it and the next entry made
 * the reader abandon the directory as a whole - readdir failed and every lookup
 * inside it answered "no such file". The table now grows by doubling on the
 * heap, so this image puts 300 entries in one directory, spread over a 57
 * cluster chain, and checks that all of them list, that the first and the last
 * are reachable by name, and that the table really did grow past the old bound.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exfat.h"
#include "gpt.h"

#define SECTOR        512u
#define TOTAL_SECTORS 512u
#define FAT_SECTOR    24u
#define FAT_LENGTH    4u
#define HEAP_SECTOR   28u
#define CLUSTERS      480u
#define TABLE_CLUSTER 400u
#define FILE_CLUSTER  410u /* after the table, which is at most 8 clusters */
#define BIG_FILES     300u

#define MODE_GOOD       0
#define MODE_BADSUM     1
#define MODE_NOTABLE    2
#define MODE_SHORTCOUNT 3
#define MODE_BIG        4

static UINT8 image[TOTAL_SECTORS * SECTOR];
static exfat_fs_t fs;
static UINT32 checks, failures;
static UINT32 table_len;
static UINT32 table_clusters;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* The reader keeps its directory entries in a heap block that grows, and
 * announces a refused directory through kputs. The host has neither heap nor
 * serial port, so the symbols only have to exist. */
void *kmalloc(UINT64 size) { return calloc(1, (size_t)size); }
void kfree(void *p) { free(p); }
void kputs(const char *s) { (void)s; }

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

/* A whole-volume device has no partition table to read. */
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d; (void)sector; (void)count; (void)buf;
  fprintf(stderr, "FAIL device: write attempted by a read-only test\n");
  failures++;
  return -1;
}

int gpt_read(blkdev_t *dev, gpt_table_t *out) {
  (void)dev;
  (void)out;
  return -1;
}

/* ---- volume construction ---------------------------------------------- */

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

static void put64(UINT8 *p, UINT64 v) {
  put32(p, (UINT32)v);
  put32(p + 4, (UINT32)(v >> 32));
}

static UINT8 *sector(UINT32 n) { return image + (UINTN)n * SECTOR; }

static UINT8 *cluster(UINT32 clus) {
  return sector(HEAP_SECTOR + (clus - 2u));
}

static void fat_set(UINT32 clus, UINT32 value) {
  put32(sector(FAT_SECTOR) + clus * 4u, value);
}

/* The up-case table checksum and the boot-region checksum: one rotated bit
 * per byte, added. */
static UINT32 rotate_sum(UINT32 sum, UINT8 b) {
  return ((sum >> 1) | (sum << 31)) + b;
}

/* A directory entry set uses the same idea at 16 bits. */
static UINT16 set_sum(UINT16 sum, UINT8 b) {
  return (UINT16)(((sum >> 1) | ((UINT32)sum << 15)) + b);
}

/* What the volume's table says `cp` folds to. Ranges chosen the way a real
 * table looks: uppercase Latin, Greek and Cyrillic map to themselves and the
 * lowercase forms are explicit, which the encoder below turns into
 * alternating short identity runs and mappings. */
static UINT32 fold_of(UINT32 cp) {
  if (cp >= 'a' && cp <= 'z') return cp - 32u;
  if (cp >= 0xE0u && cp <= 0xFEu && cp != 0xF7u) return cp - 32u;
  if (cp >= 0x100u && cp <= 0x17Fu && (cp & 1u) != 0u) return cp - 1u;
  if (cp >= 0x1E00u && cp <= 0x1EFFu && (cp & 1u) != 0u) return cp - 1u;
  if (cp == 0x3ACu) return 0x386u;
  if (cp == 0x3ADu) return 0x388u;
  if (cp == 0x3AEu) return 0x389u;
  if (cp == 0x3AFu) return 0x38Au; /* U+0389 and U+038A are not adjacent */
  if (cp == 0x3C2u) return 0x3A3u;
  if (cp >= 0x3B1u && cp <= 0x3C9u) return cp - 0x20u;
  if (cp >= 0x430u && cp <= 0x44Fu) return cp - 0x20u;
  if (cp >= 0xFF41u && cp <= 0xFF5Au) return cp - 0x20u;
  return cp;
}

/* Encode units 0..65535 in run-length form. Returns the byte count. */
static UINT32 encode_upcase(UINT8 *out, UINT32 cap) {
  UINT32 at = 0, cp = 0;

  while (cp < 0x10000u) {
    if (fold_of(cp) != cp) {
      if (at + 2u > cap) return 0u;
      put16(out + at, fold_of(cp));
      at += 2u;
      cp++;
      continue;
    }
    UINT32 run = 0;

    while (cp + run < 0x10000u && fold_of(cp + run) == cp + run &&
           run < 0xFFFFu) {
      run++;
    }
    if (at + 4u > cap) return 0u;
    put16(out + at, 0xFFFFu);
    put16(out + at + 2u, run);
    at += 4u;
    cp += run;
  }
  return at;
}

/* One file: the 0x85 primary, the 0xC0 stream extension and its 0xC1 name
 * entries, all stamped with the set checksum the reader recomputes. */
static UINT32 put_file(UINT8 *dir, UINT32 slot, const UINT16 *u, UINT32 units,
                       UINT8 attr, UINT32 first, UINT64 size) {
  UINT32 names = (units + 14u) / 15u;
  UINT32 count = 1u + names;
  UINT8 *primary = dir + slot * 32u;
  UINT16 sum = 0;
  UINT32 i, j, copied = 0;

  memset(primary, 0, 32);
  primary[0] = 0x85u;
  primary[1] = (UINT8)count;
  put16(primary + 4, attr);
  for (i = 0; i < 32u; i++) {
    if (i == 2u || i == 3u) continue;
    sum = set_sum(sum, primary[i]);
  }

  for (i = 1u; i <= count; i++) {
    UINT8 *e = dir + (slot + i) * 32u;

    memset(e, 0, 32);
    if (i == 1u) {
      e[0] = 0xC0u;
      e[1] = 0x03u; /* AllocationPossible | NoFatChain */
      e[3] = (UINT8)units;
      put64(e + 8, size);
      put32(e + 20, first);
      put64(e + 24, size);
    } else {
      e[0] = 0xC1u;
      for (j = 0; j < 15u && copied < units; j++) {
        put16(e + 2u + j * 2u, u[copied++]);
      }
    }
    for (j = 0; j < 32u; j++) sum = set_sum(sum, e[j]);
  }
  put16(primary + 2, sum);
  return slot + count + 1u;
}

static void build_boot(void) {
  UINT8 *boot = sector(0);
  UINT32 sum = 0, i, j;

  boot[0] = 0xEB; boot[1] = 0x76; boot[2] = 0x90;
  memcpy(boot + 3, "EXFAT   ", 8);
  put64(boot + 64, 0u);
  put64(boot + 72, TOTAL_SECTORS);
  put32(boot + 80, FAT_SECTOR);
  put32(boot + 84, FAT_LENGTH);
  put32(boot + 88, HEAP_SECTOR);
  put32(boot + 92, CLUSTERS);
  put32(boot + 96, 2u); /* root cluster */
  put32(boot + 100, 0x5A3C21D7u);
  put16(boot + 104, 0x0100u); /* revision 1.00 */
  put16(boot + 106, 0u);
  boot[108] = 9u;  /* 512-byte sectors */
  boot[109] = 0u;  /* one sector per cluster */
  boot[110] = 1u;  /* one FAT */
  boot[111] = 0x80u;
  boot[112] = 0u;
  boot[510] = 0x55;
  boot[511] = 0xAA;

  for (i = 1; i <= 8u; i++) {
    sector(i)[508] = 0x00u;
    sector(i)[509] = 0x00u;
    sector(i)[510] = 0x55u;
    sector(i)[511] = 0xAAu;
  }
  for (i = 0; i < 11u; i++) {
    for (j = 0; j < SECTOR; j++) {
      if (i == 0u && (j == 106u || j == 107u || j == 112u)) continue;
      sum = rotate_sum(sum, sector(i)[j]);
    }
  }
  for (i = 0; i < SECTOR; i += 4u) put32(sector(11) + i, sum);
}

static void build_image(int mode) {
  static UINT8 table[4096];
  static UINT8 rootbuf[64u * SECTOR];
  static const UINT16 cafe[] = { 'C', 'a', 'f', 0x00E9u, '.', 't', 'x', 't' };
  static const UINT16 greek[] = { 0x03A3u, 0x03BFu, 0x03C6u, 0x03AFu, 0x03B1u,
                                  '.', 't', 'x', 't' };
  static const UINT16 cyr[] = { 0x041Fu, 0x0440u, 0x0438u, 0x0432u, 0x0435u,
                                0x0442u, '.', 't', 'x', 't' };
  static const UINT16 readme[] = { 'R', 'E', 'A', 'D', 'M', 'E', '.', 't', 'x',
                                   't' };
  UINT8 *root = rootbuf;
  UINT32 sum = 0, slot = 0, i, root_bytes, root_clusters;

  memset(image, 0, sizeof(image));
  memset(rootbuf, 0, sizeof(rootbuf));
  build_boot();

  fat_set(0, 0xFFFFFFF8u);
  fat_set(1, 0xFFFFFFFFu);

  table_len = encode_upcase(table, sizeof(table));
  table_clusters = (table_len + SECTOR - 1u) / SECTOR;
  for (i = 0; i < table_len; i++) sum = rotate_sum(sum, table[i]);
  for (i = 0; i < table_clusters; i++) {
    fat_set(TABLE_CLUSTER + i, i + 1u < table_clusters ? TABLE_CLUSTER + i + 1u
                                                      : 0xFFFFFFFFu);
    memcpy(cluster(TABLE_CLUSTER + i), table + i * SECTOR,
           table_len - i * SECTOR < SECTOR ? table_len - i * SECTOR : SECTOR);
  }
  if (mode == MODE_BADSUM) sum ^= 0x00010000u;
  if (mode != MODE_NOTABLE) {
    UINT8 *e = root;

    memset(e, 0, 32);
    e[0] = 0x82u;
    e[1] = 0u;
    put32(e + 4, sum);
    put32(e + 8, 0u);              /* first unit */
    put32(e + 12, 0x10000u);       /* units covered */
    put32(e + 20, TABLE_CLUSTER);  /* first cluster of the table */
    put64(e + 24, table_len);
    slot = 1u;
    /* A table claiming fewer units than its first run covers. */
    if (mode == MODE_SHORTCOUNT) put32(e + 12, 100u);
  } else {
    UINT8 *e = root;

    memset(e, 0, 32);
    e[0] = 0x83u; /* a volume label stands where the table would be */
    e[1] = 0u;
    put16(e + 2, 8u);
    memcpy(e + 4, "NOVUS   ", 8);
    slot = 1u;
  }

  if (mode == MODE_BIG) {
    /* 300 empty files: `f000.txt` .. `f299.txt`, three entries each, so the
     * root directory needs a chain and the node table has to grow. */
    static const UINT16 base[8] = { 'f', '0', '0', '0', '.', 't', 'x', 't' };

    for (i = 0; i < BIG_FILES; i++) {
      UINT16 name[8];

      memcpy(name, base, sizeof(name));
      name[1] = (UINT16)('0' + (i / 100u) % 10u);
      name[2] = (UINT16)('0' + (i / 10u) % 10u);
      name[3] = (UINT16)('0' + i % 10u);
      slot = put_file(root, slot, name, 8u, 0x20u, 0u, 0u);
    }
    root_bytes = slot * 32u;
  } else {
    slot = put_file(root, slot, cafe, 8u, 0x20u, FILE_CLUSTER + 0u, 5u);
    slot = put_file(root, slot, greek, 9u, 0x20u, FILE_CLUSTER + 1u, 5u);
    slot = put_file(root, slot, cyr, 10u, 0x20u, FILE_CLUSTER + 2u, 3u);
    slot = put_file(root, slot, readme, 10u, 0x20u, FILE_CLUSTER + 3u, 4u);
    for (i = 0; i < 4u; i++) fat_set(FILE_CLUSTER + i, 0xFFFFFFFFu);
    memcpy(cluster(FILE_CLUSTER + 0u), "hello", 5);
    memcpy(cluster(FILE_CLUSTER + 1u), "greek", 5);
    memcpy(cluster(FILE_CLUSTER + 2u), "cyr", 3);
    memcpy(cluster(FILE_CLUSTER + 3u), "read", 4);
    root_bytes = slot * 32u;
  }

  /* The root is a chain of whole clusters, like any directory that outgrew
   * one cluster; the reader walks the FAT, so the tail of the last cluster is
   * the end-of-directory hole. */
  root_clusters = (root_bytes + SECTOR - 1u) / SECTOR;
  if (root_clusters == 0u) root_clusters = 1u;
  for (i = 0; i < root_clusters; i++) {
    fat_set(2u + i, i + 1u < root_clusters ? 3u + i : 0xFFFFFFFFu);
    memcpy(cluster(2u + i), rootbuf + (UINTN)i * SECTOR, SECTOR);
  }
}

/* ---- assertions -------------------------------------------------------- */

typedef struct {
  char   seen[8][64];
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
    if (strcmp(l->seen[i], want) == 0) return 1;
  }
  return 0;
}

/* Counts entries without keeping them, for the 300 entry directory. */
typedef struct {
  UINT32 n;
  UINT32 first;
  UINT32 last;
  UINT32 other;
} big_t;

static void big_cb(void *arg, UINT32 ino, const char *name) {
  big_t *b = (big_t *)arg;
  UINT32 i, shaped = strlen(name) == 8u && name[0] == 'f' &&
                    name[4] == '.' && strcmp(name + 5, "txt") == 0;

  (void)ino;
  for (i = 1; shaped && i < 4u; i++) {
    shaped = name[i] >= '0' && name[i] <= '9';
  }
  if (shaped && strcmp(name, "f000.txt") == 0) b->first++;
  else if (shaped && strcmp(name, "f299.txt") == 0) b->last++;
  else if (!shaped) b->other++;
  b->n++;
}

static int mount_image(int mode, vfs_fs_t *view) {
  blkdev_t dev;

  build_image(mode);
  memset(&dev, 0, sizeof(dev));
  dev.name = "exfat-upcase-selftest";
  dev.sector_count = TOTAL_SECTORS;
  dev.block_size = SECTOR;
  dev.flags = BLKDEV_FLAG_READONLY;
  /* The same struct is mounted again and again: an unmount first, so the
   * previous node table is released instead of being leaked by the mount. */
  exfat_unmount(&fs);
  memset(view, 0, sizeof(*view));
  return exfat_mount(view, &fs, &dev);
}

int main(void) {
  /* Café.txt, Σοφία.txt, Привет.txt in UTF-8. */
  static const char cafe_utf8[] = "Caf\xC3\xA9.txt";
  static const char cafe_upper[] = "CAF\xC3\x89.TXT";
  static const char cafe_lower[] = "caf\xC3\xA9.txt";
  static const char greek_utf8[] = "\xCE\xA3\xCE\xBF\xCF\x86\xCE\xAF\xCE\xB1.txt";
  static const char greek_upper[] = "\xCE\xA3\xCE\x9F\xCE\xA6\xCE\x8A\xCE\x91.TXT";
  static const char greek_lower[] = "\xCF\x83\xCE\xBF\xCF\x86\xCE\xAF\xCE\xB1.txt";
  static const char cyr_utf8[] = "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82.txt";
  static const char cyr_upper[] = "\xD0\x9F\xD0\xA0\xD0\x98\xD0\x92\xD0\x95\xD0\xA2.TXT";
  static const char cyr_lower[] = "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82.txt";
  vfs_fs_t view;
  listing_t ls;
  big_t big;
  char buf[32];
  UINT64 size = 0;
  UINT16 mode = 0;
  UINT32 cafe, greek, cyr, readme, i, good_units;

  /* The table must be long enough to need more than one cluster, otherwise
   * the chain walk is not exercised at all. */
  build_image(MODE_GOOD);
  CHECK(table_len > 1024u);
  CHECK(table_clusters >= 3u);

  /* 1. The good volume: the table loads and folds code points. */
  CHECK(mount_image(MODE_GOOD, &view) == 0);
  CHECK(view.kind == VFS_KIND_EXFAT);
  CHECK(fs.up_ok == 1u);
  CHECK(fs.up_count > 300u);
  CHECK(fs.up_count <= EXFAT_UPCASE_MAX);
  for (i = 1; i < fs.up_count; i++) {
    CHECK(fs.up_from[i - 1u] < fs.up_from[i]); /* binary search needs order */
  }
  CHECK(fs.up_to[0] == 'A'); /* 'a' is the first mapped unit */

  memset(&ls, 0, sizeof(ls));
  CHECK(view.readdir(&view, view.root, list_cb, &ls) == 0);
  CHECK(ls.n == 4u);
  CHECK(has_name(&ls, cafe_utf8));
  CHECK(has_name(&ls, greek_utf8));
  CHECK(has_name(&ls, cyr_utf8));
  CHECK(has_name(&ls, "README.txt"));

  cafe = view.lookup(&view, view.root, cafe_upper);
  CHECK(cafe != 0u);
  CHECK(cafe == view.lookup(&view, view.root, cafe_lower));
  CHECK(cafe == view.lookup(&view, view.root, "Caf\xC3\xA9.txt"));
  CHECK(cafe == view.lookup(&view, view.root, "caf\xC3\x89.TxT"));
  greek = view.lookup(&view, view.root, greek_upper);
  CHECK(greek != 0u);
  CHECK(greek == view.lookup(&view, view.root, greek_lower));
  cyr = view.lookup(&view, view.root, cyr_upper);
  CHECK(cyr != 0u);
  CHECK(cyr == view.lookup(&view, view.root, cyr_lower));
  readme = view.lookup(&view, view.root, "readme.txt");
  CHECK(readme != 0u);
  CHECK(readme == view.lookup(&view, view.root, "README.TXT"));

  /* Folding is by code point, not by byte: an accent is not decoration. */
  CHECK(view.lookup(&view, view.root, "cafe.txt") == 0u);
  CHECK(view.lookup(&view, view.root, "CAFE.TXT") == 0u);
  CHECK(view.lookup(&view, view.root, "CAF\xC3\x89.TXT ") == 0u);

  /* Contents and metadata still come from the entry set. */
  CHECK(view.stat(&view, cafe, &size, &mode) == 0);
  CHECK(size == 5u);
  CHECK(mode == VFS_MODE_FILE);
  CHECK(view.read(&view, cafe, 0, buf, sizeof(buf)) == 5);
  CHECK(memcmp(buf, "hello", 5) == 0);
  CHECK(view.read(&view, greek, 0, buf, sizeof(buf)) == 5);
  CHECK(memcmp(buf, "greek", 5) == 0);
  good_units = fs.up_count;

  /* 2. A torn table is ignored, not applied halfway: ASCII still folds, the
   *    accented pairs stop folding, and the exact stored name still opens. */
  CHECK(mount_image(MODE_BADSUM, &view) == 0);
  CHECK(fs.up_ok == 0u);
  CHECK(fs.up_count == 0u);
  CHECK(view.lookup(&view, view.root, "readme.txt") != 0u);
  CHECK(view.lookup(&view, view.root, cafe_upper) == 0u);
  CHECK(view.lookup(&view, view.root, cafe_utf8) != 0u);
  CHECK(view.lookup(&view, view.root, greek_upper) == 0u);

  /* 3. A volume without a table behaves the same way. */
  CHECK(mount_image(MODE_NOTABLE, &view) == 0);
  CHECK(fs.up_ok == 0u);
  CHECK(view.lookup(&view, view.root, "README.TXT") != 0u);
  CHECK(view.lookup(&view, view.root, cyr_upper) == 0u);
  CHECK(view.lookup(&view, view.root, cyr_utf8) != 0u);

  /* 4. A table whose units overrun the count it declares is refused. */
  CHECK(mount_image(MODE_SHORTCOUNT, &view) == 0);
  CHECK(fs.up_ok == 0u);
  CHECK(view.lookup(&view, view.root, "readme.txt") != 0u);

  /* 5. The checksum is the documented rotate-and-add: a fixed vector. */
  CHECK(rotate_sum(rotate_sum(0u, 0x41u), 0x00u) == 0x80000020u);

  /* 6. One directory of 300 entries: more than the table used to hold, and more
   *    than fits in one cluster, so both the chain walk and the grow run. The
   *    window build cannot list this directory at all; group 8 covers it. */
#ifndef EXFAT_SMALL_WINDOW
  CHECK(mount_image(MODE_BIG, &view) == 0);
  memset(&big, 0, sizeof(big));
  CHECK(view.readdir(&view, view.root, big_cb, &big) == 0);
  CHECK(big.n == BIG_FILES);
  CHECK(big.first == 1u);
  CHECK(big.last == 1u);
  CHECK(big.other == 0u);          /* nothing lost, nothing renamed */
  CHECK(fs.used == BIG_FILES + 1u); /* the root itself takes one slot */
  CHECK(fs.node_cap > 256u);        /* the bound that used to refuse */
  CHECK(fs.node_cap >= fs.used);
  CHECK(view.lookup(&view, view.root, "f000.txt") != 0u);
  CHECK(view.lookup(&view, view.root, "F299.TXT") != 0u); /* still folds */
  CHECK(view.lookup(&view, view.root, "f300.txt") == 0u);
  CHECK(view.stat(&view, view.lookup(&view, view.root, "f150.txt"), &size,
                  &mode) == 0);
  CHECK(size == 0u);
  CHECK(mode == VFS_MODE_FILE);
  /* Scanning a directory must mark it scanned. The write used to go through
   * a node pointer taken before nodes_reserve() moved the table: it landed
   * in freed memory and left the real node unscanned, so every later lookup
   * walked and appended the 300 names again (fs.used 301 -> 601). */
  CHECK(fs.used == BIG_FILES + 1u);
#endif

  /* 7. The struct mounts again after an unmount: no stale table is reused. */
  CHECK(mount_image(MODE_GOOD, &view) == 0);
  memset(&ls, 0, sizeof(ls));
  CHECK(view.readdir(&view, view.root, list_cb, &ls) == 0);
  CHECK(ls.n == 4u);
  CHECK(fs.used == 5u);

#ifdef EXFAT_SMALL_WINDOW
  /* 8. Build the same 300 entry directory with the scan window shrunk to one
   *    cluster (the builder passes -DEXFAT_DIR_LIMIT=512). It cannot fit, so
   *    the directory has to be refused as a whole, with nothing handed to the
   *    callback and the table rolled back - the reader used to list what fit,
   *    mark the directory scanned and return success. */
  CHECK(mount_image(MODE_BIG, &view) == 0);
  memset(&big, 0, sizeof(big));
  CHECK(view.readdir(&view, view.root, big_cb, &big) == -1);
  CHECK(big.n == 0u);
  CHECK(fs.used == 1u);            /* only the root is left in the table */
  CHECK(view.lookup(&view, view.root, "f000.txt") == 0u);
  memset(&big, 0, sizeof(big));
  CHECK(view.readdir(&view, view.root, big_cb, &big) == -1); /* same answer */
  CHECK(big.n == 0u);
#endif

  printf("[EXFAT-UPCASE-TEST] %u checks, %u failures (table %u bytes, %u "
         "clusters, %u mapped units)\n",
         checks, failures, table_len, table_clusters, good_units);
  if (failures != 0u) return 1;
  return 0;
}
