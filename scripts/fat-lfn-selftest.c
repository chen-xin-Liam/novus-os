/*
 * Host-side check for VFAT long file names in the FAT reader.
 *
 * The reader used to skip every 0x0F entry as "a long-name fragment", so a
 * volume written by Windows, macOS or Linux vfat listed as README~1.TXT the
 * file every other system shows as "Quarterly Report 2026 Final.txt". That is
 * the same class of defect the 8.3 pass fixed one round earlier: the reader
 * was not showing the volume the way the media records it.
 *
 * A long name is a chain of 0x0F entries in front of the short entry it
 * belongs to, written backwards (highest sequence number first), 13 UTF-16
 * units each, every fragment stamped with a checksum of the 11-byte short
 * name. Rules this file pins down:
 *
 *   - fragments may straddle a sector boundary, so the chain has to be
 *     accumulated across sector reads, not per sector;
 *   - a chain is only believed when every fragment arrived in order and its
 *     checksum matches the following short entry - an orphan left by a
 *     delete must not be pasted onto the next file;
 *   - a deleted entry (0xE5) and a volume label both end a pending chain;
 *   - a name of exactly 13 * n units fills the fragments with no terminator;
 *   - the name is UTF-16 and is shown as UTF-8, case preserved as stored;
 *   - a name that does not fit one node slot falls back to the 8.3 alias
 *     rather than being truncated into a different name.
 *
 * The 4 MiB FAT16 image is built here sector by sector; the checksum of every
 * chain is computed by this file's own implementation, and one vector is
 * compared against a value computed independently (see CHECK below).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR            512u
#define TOTAL_SECTORS     8192u /* 4 MiB, one sector per cluster */
#define CLUSTER_BYTES     SECTOR
#define DATA_START_SECTOR 65u   /* reserved 1 + FAT 32 + fixed root 32 */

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

/* The VFAT checksum of an 11-byte short name: one rotated bit per byte. */
static UINT8 checksum_of(const UINT8 raw[11]) {
  UINT8 sum = 0u;
  UINTN i;

  for (i = 0; i < 11u; i++) {
    sum = (UINT8)((((sum & 1u) != 0u) ? 0x80u : 0u) + (sum >> 1) + raw[i]);
  }
  return sum;
}

static UINT32 ascii16(const char *s, UINT16 *out) {
  UINT32 n = 0u;

  while (*s != '\0') {
    out[n++] = (UINT16)(UINT8)(*s++);
  }
  return n;
}

/* One 8.3 directory entry; `raw` is exactly the 11 bytes stored on media. */
static void entry(UINT8 *dir, UINT32 slot, const UINT8 raw[11], UINT8 attr,
                  UINT8 ntres, UINT32 first_clus, UINT32 size) {
  UINT8 *e = dir + slot * 32u;

  memset(e, 0, 32);
  memcpy(e, raw, 11);
  e[11] = attr;
  e[12] = ntres;
  put16(e + 26, first_clus & 0xFFFFu);
  put32(e + 28, size);
}

static UINT32 frags_of(UINT32 ulen) {
  if (ulen != 0u && (ulen % 13u) == 0u) {
    return ulen / 13u; /* exact fill: no room and no need for a terminator */
  }
  return (ulen + 1u + 12u) / 13u; /* characters plus the 0x0000 terminator */
}

/* Write the fragment run for `u` starting at `first`, highest number first. */
static void put_lfn_run(UINT8 *dir, UINT32 first, const UINT16 *u, UINT32 ulen,
                        UINT8 sum) {
  UINT32 frags = frags_of(ulen);
  UINT16 buf[20u * 13u];
  UINT32 f;
  UINTN  i;

  for (i = 0; i < sizeof(buf) / sizeof(buf[0]); i++) {
    buf[i] = 0xFFFFu;
  }
  for (i = 0; i < ulen; i++) {
    buf[i] = u[i];
  }
  if ((ulen % 13u) != 0u || ulen == 0u) {
    buf[ulen] = 0x0000u;
  }
  for (f = frags; f >= 1u; f--) {
    UINT8 *e = dir + (first + (frags - f)) * 32u;
    UINT32 base = (f - 1u) * 13u;

    memset(e, 0, 32);
    e[0] = (UINT8)(f | (f == frags ? 0x40u : 0u));
    e[11] = 0x0Fu;
    e[12] = 0u;
    e[13] = sum;
    for (i = 0; i < 5u; i++) {
      put16(e + 1u + i * 2u, buf[base + i]);
    }
    for (i = 0; i < 6u; i++) {
      put16(e + 14u + i * 2u, buf[base + 5u + i]);
    }
    for (i = 0; i < 2u; i++) {
      put16(e + 28u + i * 2u, buf[base + 11u + i]);
    }
  }
}

/* A run followed by the short entry it belongs to; returns the next free slot. */
static UINT32 add_lfn(UINT8 *dir, UINT32 slot, const UINT16 *u, UINT32 ulen,
                      const UINT8 raw[11], UINT8 attr, UINT8 ntres,
                      UINT32 first_clus, UINT32 size, UINT8 sum) {
  put_lfn_run(dir, slot, u, ulen, sum);
  entry(dir, slot + frags_of(ulen), raw, attr, ntres, first_clus, size);
  return slot + frags_of(ulen) + 1u;
}

static void build_image(void) {
  UINT8 *bpb = sector(0);
  UINT8 *root = sector(33u); /* root_dir_start = 1 + 32 */
  UINT8 *sub;
  UINT16 u[256];
  UINT32 n;
  UINT32 s;
  UINT32 i;
  static const UINT16 zh[] = { 0x5E74u, 0x5EA6u, 0x62A5u, 0x544Au,
                               '.', 't', 'x', 't' };
  static const UINT8 q_raw[11]  = { 'Q','U','A','R','T','E','~','1','T','X','T' };
  static const UINT8 n_raw[11]  = { 'N','O','T','E','S',' ',' ',' ','T','X','T' };
  static const UINT8 z_raw[11]  = { 'N','I','A','N','~','1',' ',' ','T','X','T' };
  static const UINT8 a_raw[11]  = { 'A','L','P','H','A','~','1',' ','T','X','T' };
  static const UINT8 p_raw[11]  = { 'P','A','D',' ',' ',' ',' ',' ','T','X','T' };
  static const UINT8 x_raw[11]  = { 'S','E','C','S','P','L','~','1','T','X','T' };
  static const UINT8 b_raw[11]  = { 'B','A','D','C','H','K','~','1','T','X','T' };
  static const UINT8 i_raw[11]  = { 'I','N','C','O','M','P','~','1','T','X','T' };
  static const UINT8 l_raw[11]  = { 'L','O','N','G','N','A','~','1','T','X','T' };
  static const UINT8 w_raw[11]  = { 'T','W','O','F','I','V','~','1','T','X','T' };
  static const UINT8 d_raw[11]  = { 'D','O','C','U','M','E','~','1',' ',' ',' ' };
  static const UINT8 af_raw[11] = { 'A','F','T','E','R',' ',' ',' ','T','X','T' };
  static const UINT8 p2_raw[11] = { 'P','L','A','I','N','2',' ',' ','T','X','T' };
  static const UINT8 pl_raw[11] = { 'P','L','A','I','N',' ',' ',' ','T','X','T' };
  static const UINT8 lbl[11]    = { 'N','O','V','U','S',' ',' ',' ',' ',' ',' ' };

  memset(image, 0, sizeof(image));
  memset(sector(1u), 0, 32u * SECTOR);  /* FAT sectors */
  memset(sector(33u), 0, 32u * SECTOR); /* fixed root directory */

  /* BPB, FAT16. */
  bpb[0] = 0xEB; bpb[1] = 0x3C; bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);
  bpb[13] = 1;
  put16(bpb + 14, 1);
  bpb[16] = 1;
  put16(bpb + 17, 512);
  put16(bpb + 19, TOTAL_SECTORS);
  bpb[21] = 0xF8;
  put16(bpb + 22, 32);
  put16(bpb + 24, 32);
  put16(bpb + 26, 64);
  bpb[510] = 0x55;
  bpb[511] = 0xAA;

  /* Clusters 2..8 are single-cluster chains. */
  fat_set(0, 0xFFF8u);
  fat_set(1, 0xFFFFu);
  for (i = 2u; i <= 8u; i++) {
    fat_set(i, 0xFFFFu);
  }

  entry(root, 0, (const UINT8 *)".          ", 0x10, 0x00, 0u, 0u);
  entry(root, 1, (const UINT8 *)"..         ", 0x10, 0x00, 0u, 0u);

  /* 1. Three fragments, spaces and mixed case. */
  n = ascii16("Quarterly Report 2026 Final.txt", u);
  CHECK(checksum_of(q_raw) == 0x6Eu); /* independent vector */
  s = add_lfn(root, 2u, u, n, q_raw, 0x20, 0x18, 2u, 5u, checksum_of(q_raw));
  CHECK(s == 6u);

  /* 2. A single fragment. */
  n = ascii16("Notes", u);
  s = add_lfn(root, s, u, n, n_raw, 0x20, 0x18, 3u, 3u, checksum_of(n_raw));
  CHECK(s == 8u);

  /* 3. UTF-16 that is not Latin-1. */
  s = add_lfn(root, s, zh, 8u, z_raw, 0x20, 0x18, 4u, 4u, checksum_of(z_raw));
  CHECK(s == 10u);

  /* 4. Exactly 26 units: two full fragments, no terminator. */
  n = ascii16("abcdefghijklmnopqrstuvwxyz", u);
  s = add_lfn(root, s, u, n, a_raw, 0x20, 0x18, 5u, 2u, checksum_of(a_raw));
  CHECK(s == 13u);

  /* 5. Filler that pushes the next run onto the sector boundary. */
  entry(root, s, p_raw, 0x20, 0x00, 2u, 0u);
  s++;

  /* 6. Two fragments at slots 14/15, short entry at slot 16: the chain is
   *    split by the sector the reader fetches. */
  n = ascii16("SectorSplit14!", u);
  CHECK(s == 14u);
  s = add_lfn(root, s, u, n, x_raw, 0x20, 0x18, 6u, 1u, checksum_of(x_raw));
  CHECK(s == 17u);

  /* 7. A chain stamped with somebody else's checksum: an orphan left by a
   *    delete. It must not name the entry that follows it. */
  n = ascii16("BadChecksumName.txt", u);
  s = add_lfn(root, s, u, n, b_raw, 0x20, 0x18, 2u, 0u,
              (UINT8)(checksum_of(b_raw) ^ 0xFFu));
  CHECK(s == 20u);

  /* 8. A fragment run followed by a deleted entry, then a plain file. */
  n = ascii16("Ghost.txt", u);
  put_lfn_run(root, s, u, n, checksum_of((const UINT8 *)"GHOST   TXT"));
  s++;
  entry(root, s, (const UINT8 *)"\xE5OST    TXT", 0x20, 0x18, 2u, 0u);
  s++;
  entry(root, s, pl_raw, 0x20, 0x00, 2u, 0u);
  s++;

  /* 9. The first fragment was lost: the run is incomplete. The short entry
   *    takes its place, so only fragment 2 is left in front of it. */
  n = ascii16("IncompleteRun!.?", u);
  put_lfn_run(root, s, u, n, checksum_of(i_raw));
  entry(root, s + 1u, i_raw, 0x20, 0x00, 2u, 0u);
  s += 2u;

  /* 10. A 100-unit name: 8 fragments, 100 UTF-8 bytes, more than a node
   *     slot holds. The 8.3 alias is shown instead of a truncated name. */
  for (i = 0; i < 100u; i++) {
    u[i] = (UINT16)('a' + (i % 26u));
  }
  s = add_lfn(root, s, u, 100u, l_raw, 0x20, 0x00, 2u, 0u, checksum_of(l_raw));

  /* 11. The longest name VFAT allows: 255 units, 20 fragments. The last
   *     fragment runs past the 255-unit name, so a reader that sizes its
   *     fragment buffer by the name rather than by the chain writes over the
   *     node table - caught here by the sentinel check below. */
  for (i = 0; i < 255u; i++) {
    u[i] = (UINT16)'x';
  }
  s = add_lfn(root, s, u, 255u, w_raw, 0x20, 0x00, 2u, 0u, checksum_of(w_raw));

  /* 12. A long name on a directory, with a long name inside it. */
  n = ascii16("Documents Folder", u);
  s = add_lfn(root, s, u, n, d_raw, 0x10, 0x00, 7u, 0u, checksum_of(d_raw));

  /* 13. A chain in front of a volume label: the label ends it. */
  n = ascii16("LabelRunTest.txt", u);
  put_lfn_run(root, s, u, n, checksum_of(af_raw));
  s += 2u;
  entry(root, s, lbl, 0x08, 0x00, 0u, 0u);
  s++;
  entry(root, s, af_raw, 0x20, 0x00, 2u, 0u);
  s++;

  /* 14. One plain 8.3 entry, to prove short names still decode. */
  entry(root, s, p2_raw, 0x20, 0x00, 2u, 0u);

  memcpy(cluster(2), "hello", 5);
  memcpy(cluster(3), "abc", 3);
  memcpy(cluster(4), "nest", 4);
  memcpy(cluster(5), "xy", 2);
  memcpy(cluster(6), "!", 1);
  memcpy(cluster(8), "inner!", 6);

  sub = cluster(7);
  memset(sub, 0, CLUSTER_BYTES);
  entry(sub, 0, (const UINT8 *)".          ", 0x10, 0x00, 7u, 0u);
  entry(sub, 1, (const UINT8 *)"..         ", 0x10, 0x00, 0u, 0u);
  n = ascii16("Inner Report.txt", u);
  (void)add_lfn(sub, 2u, u, n, (const UINT8 *)"INNER~1 TXT", 0x20, 0x18, 8u, 6u,
                checksum_of((const UINT8 *)"INNER~1 TXT"));
}

/* ---- assertions -------------------------------------------------------- */

typedef struct {
  char   seen[16][64];
  UINT32 n;
} listing_t;

static void list_cb(void *arg, UINT32 ino, const char *name) {
  listing_t *l = (listing_t *)arg;

  (void)ino;
  if (l->n < 16u) {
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
  static const char zh_utf8[] =
      "\xE5\xB9\xB4\xE5\xBA\xA6\xE6\x8A\xA5\xE5\x91\x8A.txt";
  listing_t root_ls;
  listing_t sub_ls;
  blkdev_t dev;
  char buf[64];
  UINT32 q, notes, zh, alpha, split, docs;
  UINT64 size = 0;
  UINT16 mode = 0;

  build_image();
  memset(&dev, 0, sizeof(dev));
  dev.name = "fat-lfn-selftest";
  dev.sector_count = TOTAL_SECTORS;
  dev.block_size = SECTOR;
  dev.flags = BLKDEV_FLAG_READONLY;

  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fs.fat_type == 16u);

  /* 1. The listing shows long names. */
  memset(&root_ls, 0, sizeof(root_ls));
  CHECK(fat_readdir(&fs, FAT_ROOT_INO, list_cb, &root_ls) == 0);
  CHECK(root_ls.n == 14u);
  CHECK(has_name(&root_ls, "Quarterly Report 2026 Final.txt"));
  CHECK(has_name(&root_ls, "Notes"));
  CHECK(has_name(&root_ls, zh_utf8));
  CHECK(has_name(&root_ls, "abcdefghijklmnopqrstuvwxyz"));
  CHECK(has_name(&root_ls, "SectorSplit14!"));
  CHECK(has_name(&root_ls, "Documents Folder"));
  CHECK(has_name(&root_ls, "PAD.TXT"));
  CHECK(has_name(&root_ls, "PLAIN2.TXT"));

  /* The fragment buffer is sized by the chain (20 x 13 units), not by the
   * 255-unit name: a 20-fragment name must not write past it into the node
   * table that follows. Node 0 is the "absent" sentinel and stays zeroed. */
  CHECK(fs.nodes[0].used == 0u);
  CHECK(fs.nodes[0].name[0] == '\0');

  /* 2. Fallbacks: orphan chain, incomplete run, name too long, label chain. */
  CHECK(has_name(&root_ls, "badchk~1.txt")); /* NTRes says lower case */
  CHECK(!has_name(&root_ls, "BadChecksumName.txt"));
  CHECK(has_name(&root_ls, "INCOMP~1.TXT"));
  CHECK(!has_name(&root_ls, "IncompleteRun!.?"));
  CHECK(has_name(&root_ls, "LONGNA~1.TXT"));
  CHECK(has_name(&root_ls, "TWOFIV~1.TXT")); /* 255 units, 20 fragments */
  CHECK(has_name(&root_ls, "AFTER.TXT"));
  CHECK(has_name(&root_ls, "PLAIN.TXT"));
  CHECK(!has_name(&root_ls, "Ghost.txt"));
  CHECK(!has_name(&root_ls, "LabelRunTest.txt"));
  CHECK(!has_name(&root_ls, "README.TXT"));

  /* 3. The 8.3 spelling never wins over an intact chain. */
  CHECK(!has_name(&root_ls, "QUARTE~1.TXT"));
  CHECK(!has_name(&root_ls, "NIAN~1.TXT"));
  CHECK(!has_name(&root_ls, "NOTES.TXT"));
  CHECK(!has_name(&root_ls, "DOCUME~1"));

  /* 4. Lookups resolve a long name, case-insensitively like FAT itself. */
  q = fat_lookup(&fs, FAT_ROOT_INO, "Quarterly Report 2026 Final.txt");
  CHECK(q != 0u);
  CHECK(q == fat_lookup(&fs, FAT_ROOT_INO, "quarterly report 2026 final.txt"));
  CHECK(q == fat_lookup(&fs, FAT_ROOT_INO, "QUARTERLY REPORT 2026 FINAL.TXT"));
  notes = fat_lookup(&fs, FAT_ROOT_INO, "Notes");
  CHECK(notes != 0u);
  CHECK(notes == fat_lookup(&fs, FAT_ROOT_INO, "notes"));
  zh = fat_lookup(&fs, FAT_ROOT_INO, zh_utf8);
  CHECK(zh != 0u);
  alpha = fat_lookup(&fs, FAT_ROOT_INO, "abcdefghijklmnopqrstuvwxyz");
  CHECK(alpha != 0u);
  split = fat_lookup(&fs, FAT_ROOT_INO, "SectorSplit14!");
  CHECK(split != 0u);
  CHECK(split == fat_lookup(&fs, FAT_ROOT_INO, "sectorsplit14!"));
  docs = fat_lookup(&fs, FAT_ROOT_INO, "Documents Folder");
  CHECK(docs != 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "LONGNA~1.TXT") != 0u);

  /* 5. Sizes, modes and contents still come from the short entry. */
  CHECK(fat_stat(&fs, q, &size, &mode) == 0);
  CHECK(size == 5u);
  CHECK(mode == VFS_MODE_FILE);
  CHECK(read_file(q, buf, sizeof(buf)) == 5);
  CHECK(strcmp(buf, "hello") == 0);
  CHECK(read_file(notes, buf, sizeof(buf)) == 3);
  CHECK(strcmp(buf, "abc") == 0);
  CHECK(read_file(zh, buf, sizeof(buf)) == 4);
  CHECK(strcmp(buf, "nest") == 0);
  CHECK(read_file(alpha, buf, sizeof(buf)) == 2);
  CHECK(strcmp(buf, "xy") == 0);
  CHECK(read_file(split, buf, sizeof(buf)) == 1);
  CHECK(strcmp(buf, "!") == 0);

  /* 6. A long-named directory resolves inside itself. */
  CHECK(fat_stat(&fs, docs, &size, &mode) == 0);
  CHECK(mode == VFS_MODE_DIR);
  memset(&sub_ls, 0, sizeof(sub_ls));
  CHECK(fat_readdir(&fs, docs, list_cb, &sub_ls) == 0);
  CHECK(sub_ls.n == 1u);
  CHECK(has_name(&sub_ls, "Inner Report.txt"));
  {
    UINT32 inner = fat_lookup(&fs, docs, "inner report.txt");

    CHECK(inner != 0u);
    CHECK(read_file(inner, buf, sizeof(buf)) == 6);
    CHECK(strcmp(buf, "inner!") == 0);
  }

  /* 7. Absent names stay absent. */
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "Quarterly Report 2026 Final.txt ") == 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "Notes.txt") == 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "Ghost.txt") == 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "LabelRunTest.txt") == 0u);
  CHECK(fat_lookup(&fs, FAT_ROOT_INO, "inner report.txt") == 0u);

  fat_unmount(&fs);

  printf("[FAT-LFN-TEST] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
