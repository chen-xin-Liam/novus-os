/* Host-side check for NTFS directory names.
 *
 * NTFS is a case-insensitive file system, and the case that matters is not
 * the C library's: the volume carries $UpCase, a 65536-entry map from every
 * UTF-16 code unit to its uppercase form, and every name comparison is made
 * on the mapped units. The driver compared names byte for byte, so:
 *
 *   - `ls` showed "readme.txt", but typing "README.TXT" answered
 *     "no such file" for the same inode;
 *   - creating "README.TXT" next to "readme.txt" appended a second index
 *     entry, so one directory held two names that Windows folds to the same
 *     thing - chkdsk treats that as corruption, and lookup became ambiguous;
 *   - removing a name typed in another case failed inside the index update
 *     after the lookup had already found the record.
 *
 * The table is used rather than an ASCII map on purpose: "Тест.txt" and
 * "тест.txt" are the same file on NTFS, and ASCII folding cannot tell.
 *
 * The second defect here is index order. Entries were appended, but an NTFS
 * index is sorted by the same $UpCase collation; Windows and chkdsk report
 * an out-of-order index as damage. The test creates names in an order that
 * is neither sorted nor reverse sorted, then walks the directory and checks
 * that what came back is non-decreasing.
 *
 * The volume is built by the driver's own formatter, so the $UpCase table
 * the test folds against is the one the formatter writes, read back through
 * ntfs_mount() exactly as at boot.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs.h"

#define TOTAL_SECTORS 8192u /* 4 MiB, the size the built-in selftest uses */
#define SECTOR        512u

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

/* ---- kernel stubs ----------------------------------------------------- */

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    fprintf(stderr, "FAIL device read: sector %llu count %llu\n",
            (unsigned long long)sector, (unsigned long long)count);
    failures++;
    return -1;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    fprintf(stderr, "FAIL device write: sector %llu count %llu\n",
            (unsigned long long)sector, (unsigned long long)count);
    failures++;
    return -1;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* ---- helpers ---------------------------------------------------------- */

/* ASCII-only fold, used where the test must not borrow the driver's
 * folding to decide what the driver should have done. */
static unsigned char fold_ascii(unsigned char c) {
  return (c >= 'a' && c <= 'z') ? (unsigned char)(c - 0x20u) : c;
}

typedef struct {
  char   names[32][NTFS_NAME_UTF8_MAX];
  UINT32 n;
  UINT32 hit;      /* names equal to `want` under a caller-supplied rule */
  const char *want;
} ls_ctx_t;

static int same_folded_ascii(const char *a, const char *b) {
  UINT32 i = 0u;
  while (a[i] != '\0' && b[i] != '\0') {
    if (fold_ascii((unsigned char)a[i]) != fold_ascii((unsigned char)b[i])) {
      return 0;
    }
    i++;
  }
  return a[i] == '\0' && b[i] == '\0';
}

static void ls_cb(void *arg, UINT32 ino, const char *name) {
  ls_ctx_t *c = (ls_ctx_t *)arg;
  (void)ino;
  if (c->n < 32u) {
    snprintf(c->names[c->n], NTFS_NAME_UTF8_MAX, "%s", name);
    c->n++;
  }
  if (c->want != NULL && same_folded_ascii(c->want, name)) {
    c->hit++;
  }
}

static void ls_reset(ls_ctx_t *c, const char *want) {
  memset(c, 0, sizeof(*c));
  c->want = want;
}

/* A fresh Windows folder keeps its entries in the resident INDEX_ROOT and
 * only switches to an INDX block when they no longer fit; the driver always
 * allocates a block. Rebuild one record so that path is covered too. */
static int make_index_resident(ntfs_fs_t *fs, UINT32 dir) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT32 off, used, i;

  if (ntfs_record_read(fs, dir, rec) != 0) {
    return -1;
  }
  if ((rec[4] | (rec[5] << 8)) == 0u) {
    return -1; /* not a FILE record */
  }
  off = (UINT32)(rec[0x14] | (rec[0x15] << 8));
  used = (UINT32)rec[0x18] | ((UINT32)rec[0x19] << 8) |
         ((UINT32)rec[0x1A] << 16) | ((UINT32)rec[0x1B] << 24);
  while (off + 0x18u <= used) {
    UINT32 type = (UINT32)rec[off] | ((UINT32)rec[off + 1] << 8) |
                  ((UINT32)rec[off + 2] << 16) | ((UINT32)rec[off + 3] << 24);
    UINT32 len = (UINT32)rec[off + 4] | ((UINT32)rec[off + 5] << 8) |
                 ((UINT32)rec[off + 6] << 16) | ((UINT32)rec[off + 7] << 24);

    if (type == 0xFFFFFFFFu || len < 0x18u) {
      break;
    }
    if (type == 0xA0u || type == 0xB0u) { /* $INDEX_ALLOCATION, $BITMAP */
      for (i = 0u; i < used - (off + len); i++) {
        rec[off + i] = rec[off + len + i];
      }
      used -= len;
      rec[0x18] = (UINT8)used;
      rec[0x19] = (UINT8)(used >> 8);
      rec[0x1A] = (UINT8)(used >> 16);
      rec[0x1B] = (UINT8)(used >> 24);
      continue;
    }
    if (type == 0x90u && rec[off + 8] == 0u) { /* resident $INDEX_ROOT */
      UINT32 voff = off + (UINT32)(rec[off + 0x14] | (rec[off + 0x15] << 8));
      UINT32 entries = voff + 0x10u + 0x10u;

      rec[voff + 0x1C] = 0u; /* no index allocation */
      rec[voff + 0x14] = 0x10u; /* total entry bytes */
      rec[voff + 0x15] = 0u;
      rec[voff + 0x18] = 0x10u; /* allocated entry bytes */
      rec[voff + 0x19] = 0u;
      memset(rec + entries, 0, 0x10u);
      rec[entries + 8] = 0x10u; /* last entry only */
      rec[entries + 9] = 0u;
      rec[entries + 12] = 0x02u; /* NTFS_IDX_LAST */
      rec[entries + 13] = 0u;
      off += len;
      continue;
    }
    off += len;
  }
  return ntfs_record_write(fs, dir, rec);
}

/* Non-decreasing under ASCII folding; the order names below are ASCII. */
static int sorted_ascii(const ls_ctx_t *c) {
  UINT32 i;
  for (i = 1u; i < c->n; i++) {
    UINT32 k = 0u;
    const char *a = c->names[i - 1u];
    const char *b = c->names[i];
    while (a[k] != '\0' && b[k] != '\0' &&
           fold_ascii((unsigned char)a[k]) == fold_ascii((unsigned char)b[k])) {
      k++;
    }
    if (fold_ascii((unsigned char)a[k]) > fold_ascii((unsigned char)b[k])) {
      fprintf(stderr, "  out of order: \"%s\" before \"%s\"\n", a, b);
      return 0;
    }
  }
  return 1;
}

/* How many attributes of `type` the record still carries. */
static UINT32 count_attr(ntfs_fs_t *fs, UINT32 recno, UINT32 type_want) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT32 off, used, n = 0u;

  if (ntfs_record_read(fs, recno, rec) != 0) {
    return 0xFFFFFFFFu;
  }
  off = (UINT32)(rec[0x14] | (rec[0x15] << 8));
  used = (UINT32)rec[0x18] | ((UINT32)rec[0x19] << 8) |
         ((UINT32)rec[0x1A] << 16) | ((UINT32)rec[0x1B] << 24);
  while (off + 0x18u <= used) {
    UINT32 type = (UINT32)rec[off] | ((UINT32)rec[off + 1] << 8) |
                  ((UINT32)rec[off + 2] << 16) | ((UINT32)rec[off + 3] << 24);
    UINT32 len = (UINT32)rec[off + 4] | ((UINT32)rec[off + 5] << 8) |
                 ((UINT32)rec[off + 6] << 16) | ((UINT32)rec[off + 7] << 24);
    if (type == 0xFFFFFFFFu || len < 0x18u) {
      break;
    }
    if (type == type_want) {
      n++;
    }
    off += len;
  }
  return n;
}

int main(void) {
  blkdev_t dev;
  UINT8    payload[16];
  UINT8    back[16];
  UINT32   readme, docs, cyr, latin, d;
  UINT32   i;
  ls_ctx_t ls;

  memset(&dev, 0, sizeof(dev));
  for (i = 0u; i < sizeof(payload); i++) {
    payload[i] = (UINT8)(0x40u + i);
  }

  /* A volume from the driver's own formatter: no fixture to drift. */
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);

  /* --- 1. one file, every spelling ------------------------------------ */
  readme = ntfs_create_with_data(&fs, fs.root_record, "readme.txt", payload,
                                 sizeof(payload));
  CHECK(readme != 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "readme.txt") == readme);
  CHECK(ntfs_lookup(&fs, fs.root_record, "README.TXT") == readme);
  CHECK(ntfs_lookup(&fs, fs.root_record, "ReAdMe.TxT") == readme);

  /* Same file spelled differently is the same file: no second record. */
  CHECK(ntfs_creat(&fs, fs.root_record, "README.TXT") == 0u);

  ls_reset(&ls, "readme.txt");
  CHECK(ntfs_readdir(&fs, fs.root_record, ls_cb, &ls) == 0);
  CHECK(ls.hit == 1u);

  CHECK(ntfs_data_read(&fs, readme, 0u, back, sizeof(back)) ==
        (int)sizeof(back));
  CHECK(memcmp(back, payload, sizeof(back)) == 0);

  /* --- 2. directories ------------------------------------------------- */
  docs = ntfs_mkdir(&fs, fs.root_record, "Docs");
  CHECK(docs != 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "docs") == docs);
  CHECK(ntfs_lookup(&fs, fs.root_record, "DOCS") == docs);
  CHECK(ntfs_mkdir(&fs, fs.root_record, "DOCS") == 0u);

  /* --- 3. the table, not ASCII: Cyrillic and Latin-1 ------------------ */
  cyr = ntfs_create_with_data(&fs, fs.root_record, "Тест.txt", payload,
                              sizeof(payload));
  CHECK(cyr != 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "тест.txt") == cyr);
  CHECK(ntfs_lookup(&fs, fs.root_record, "ТЕСТ.TXT") == cyr);
  CHECK(ntfs_creat(&fs, fs.root_record, "тест.txt") == 0u);

  latin = ntfs_create_with_data(&fs, fs.root_record, "Ärger.txt", payload,
                                sizeof(payload));
  CHECK(latin != 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "ärger.txt") == latin);
  CHECK(ntfs_creat(&fs, fs.root_record, "ärger.txt") == 0u);

  /* --- 4. near misses stay misses ------------------------------------- */
  CHECK(ntfs_lookup(&fs, fs.root_record, "readme.txt ") == 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "readme") == 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "readme.txt.bak") == 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "readme.txtx") == 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "тест.txt ") == 0u);

  /* --- 5. removal typed in another case ------------------------------- */
  CHECK(ntfs_unlink(&fs, fs.root_record, "README.TXT") == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "readme.txt") == 0u);
  CHECK(ntfs_unlink(&fs, fs.root_record, "ТЕСТ.TXT") == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "тест.txt") == 0u);

  /* --- 6. index order -------------------------------------------------- */
  d = ntfs_mkdir(&fs, fs.root_record, "sorted");
  CHECK(d != 0u);
  CHECK(ntfs_create_with_data(&fs, d, "zebra", payload, sizeof(payload)) != 0u);
  CHECK(ntfs_create_with_data(&fs, d, "apple", payload, sizeof(payload)) != 0u);
  CHECK(ntfs_create_with_data(&fs, d, "Mango", payload, sizeof(payload)) != 0u);
  CHECK(ntfs_create_with_data(&fs, d, "banana", payload, sizeof(payload)) != 0u);
  ls_reset(&ls, NULL);
  CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
  CHECK(ls.n == 6u); /* ".", ".." and the four names */
  CHECK(sorted_ascii(&ls));

  /* --- 7. a directory whose index is resident -------------------------- */
  /* Same rules, other rebuild path: these names never touch an INDX block. */
  d = ntfs_mkdir(&fs, fs.root_record, "resident");
  CHECK(d != 0u);
  CHECK(make_index_resident(&fs, d) == 0);
  /* The conversion really happened: no INDX block left to rebuild. */
  CHECK(count_attr(&fs, d, 0xA0u) == 0u);
  CHECK(count_attr(&fs, d, 0xB0u) == 0u);
  ls_reset(&ls, NULL);
  CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
  CHECK(ls.n == 0u);
  CHECK(ntfs_create_with_data(&fs, d, "zulu", payload, sizeof(payload)) != 0u);
  CHECK(ntfs_create_with_data(&fs, d, "alpha", payload, sizeof(payload)) != 0u);
  CHECK(ntfs_create_with_data(&fs, d, "Mike", payload, sizeof(payload)) != 0u);
  ls_reset(&ls, NULL);
  CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
  /* The conversion dropped the block that held ".", ".." - the three names
   * are what the resident index has to hold now. */
  CHECK(ls.n == 3u);
  CHECK(sorted_ascii(&ls));
  CHECK(ntfs_lookup(&fs, d, "ALPHA") != 0u);
  CHECK(ntfs_lookup(&fs, d, "mike") != 0u);
  CHECK(ntfs_unlink(&fs, d, "ZULU") == 0);
  CHECK(ntfs_lookup(&fs, d, "zulu") == 0u);

  /* --- 8. everything survives a remount ------------------------------- */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "DOCS") == docs);
  CHECK(ntfs_lookup(&fs, fs.root_record, "ärger.txt") == latin);
  CHECK(ntfs_lookup(&fs, fs.root_record, "READme.txt") == 0u); /* unlinked */
  CHECK(ntfs_lookup(&fs, d, "alpha") != 0u);
  CHECK(ntfs_lookup(&fs, d, "zulu") == 0u);
  ls_reset(&ls, NULL);
  CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
  CHECK(sorted_ascii(&ls));
  ntfs_unmount(&fs);

  fprintf(stderr, "[NTFS-NAME-TEST] %u checks, %u failures\n", checks,
          failures);
  return failures == 0u ? 0 : 1;
}
