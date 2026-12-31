/* Host-side check that a directory shows what happened inside it, and that a
 * directory listing carries real times.
 *
 * Two copies of a file's four times matter: the record's own
 * $STANDARD_INFORMATION / $FILE_NAME (that part was fixed in one batch, see
 * ntfs-time-selftest.c) and the $FILE_NAME key inside the parent's $I30 index
 * entry, which is what a directory listing is served from. The index entry was
 * built with its whole time region zeroed and the driver never refreshed it, so
 * Explorer and `ls` kept listing every file as 1601-01-01 no matter how often
 * it had been written.
 *
 * The third copy is the directory's own times. Adding a name to a directory
 * rewrites that directory's $I30 but left its $STANDARD_INFORMATION untouched,
 * so a directory that had a hundred files created in it still reported the
 * moment it was created. ext4 and NovusFS both move the parent's mtime on
 * create / unlink / rename; NTFS did not.
 *
 * Sections:
 *   A create in the root: the root's own modified / MFT-changed move, its
 *     creation time does not, and the new entry's four times are "now"
 *   B a file created inside a subdirectory moves the subdirectory, not the root
 *   C a write moves the entry's modified / MFT-changed, not its creation time,
 *     and does not move the directory
 *   D unlink moves the directory
 *   E a cross-directory rename moves both directories
 *   F no clock: nothing is stamped, the stored times stay as they were
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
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

/* ---- clock ------------------------------------------------------------- */

static UINT64 g_now = 1766000000u; /* 2025-12-18T22:13:20Z, arbitrary */

/* FILETIME = 100-ns ticks since 1601-01-01 UTC, so unix + 11644473600 s. The
 * constants are repeated rather than taken from ntfs_int.h so this test also
 * compiles against the driver as it was before the batch (the reverse run). */
#define FT_TICKS 10000000ull
#define FT_EPOCH 116444736000000000ull

UINT64 rtc_unix(void) { return g_now; }

static UINT64 ft(UINT64 unix_s) {
  return unix_s * FT_TICKS + FT_EPOCH;
}

/* ---- host shims -------------------------------------------------------- */

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* ---- record readers ---------------------------------------------------- */

/* Offset of the resident value of the first attribute of `type`, or 0. */
static UINT32 value_at(const UINT8 *buf, UINT32 type, UINT32 *vlen) {
  UINT32 off = ntf_le16(buf + 0x14);
  UINT32 used = ntf_le32(buf + 0x18);

  if (used > NTFS_RECORD_SIZE) {
    return 0u;
  }
  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + off);
    UINT32 len = ntf_le32(buf + off + 4);

    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR || off + len > NTFS_RECORD_SIZE) {
      return 0u;
    }
    if (t == type && buf[off + 8] == 0u) {
      UINT32 voff = ntf_le16(buf + off + 0x14);
      UINT32 vl = ntf_le32(buf + off + 0x10);

      if (voff < NTFS_ATTR_HDR || voff > len || vl > len - voff) {
        return 0u;
      }
      *vlen = vl;
      return off + voff;
    }
    off += len;
  }
  return 0u;
}

/* $STANDARD_INFORMATION time of a record: 0x00 created, 0x08 modified,
 * 0x10 MFT changed, 0x18 accessed. All-ones when unreadable. */
static UINT64 si_time(UINT32 rec, UINT32 at) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 vlen = 0u;
  UINT32 off;

  memset(buf, 0, sizeof(buf));
  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return ~(UINT64)0;
  }
  off = value_at(buf, NTFS_AT_STANDARD_INFO, &vlen);
  if (off == 0u || vlen < at + 8u) {
    return ~(UINT64)0;
  }
  return ntf_le64(buf + off + at);
}

/* Walk one entry list (an INDEX_HEADER at `h`) looking for the entry that names
 * `rec`, and return the FILE_NAME time at `at`. Entries are 8-byte aligned and
 * the list ends with a LAST entry. */
static UINT64 scan_entries(const UINT8 *h, UINT32 limit, UINT32 rec, UINT32 at) {
  UINT32 base = ntf_le32(h);
  UINT32 total = ntf_le32(h + 4);
  UINT32 pos = base;

  while (pos + 0x10u <= total && pos + 0x10u <= limit) {
    const UINT8 *e = h + pos;
    UINT32 elen = ntf_le16(e + 8);

    if ((ntf_le16(e + 12) & NTFS_IDX_LAST) != 0u) {
      break;
    }
    if (elen < 0x10u) {
      break;
    }
    if (ntf_record_from_ref(ntf_le64(e)) == rec && ntf_le16(e + 10) >= at + 8u) {
      return ntf_le64(e + 0x10 + at);
    }
    pos += elen;
  }
  return ~(UINT64)0;
}

/* An INDX record carries an update sequence array: the last two bytes of every
 * 512-byte sector hold the sequence number and the saved bytes live in the USA.
 * Undo that, so the entries can be read as plain bytes. */
static int indx_fixup(UINT8 *rec, UINT32 size) {
  UINT32 usa_off = ntf_le16(rec + 4);
  UINT32 usa_cnt = ntf_le16(rec + 6);
  UINT32 sectors = size / NTFS_SECTOR_SIZE;
  UINT32 i;

  if (usa_cnt != sectors + 1u || usa_off + usa_cnt * 2u > size) {
    return -1;
  }
  for (i = 1u; i <= sectors; i++) {
    UINT8 *tail = rec + i * NTFS_SECTOR_SIZE - 2u;

    if (tail[0] != rec[usa_off] || tail[1] != rec[usa_off + 1u]) {
      return -1; /* torn record */
    }
    tail[0] = rec[usa_off + i * 2u];
    tail[1] = rec[usa_off + i * 2u + 1u];
  }
  return 0;
}

/* The $FILE_NAME time at `at` (0x08 created, 0x10 modified, 0x18 MFT changed,
 * 0x20 accessed) of the entry that names `rec`, wherever the index keeps it:
 * resident in $INDEX_ROOT or in the $INDEX_ALLOCATION records. All-ones when
 * the entry is not there. */
static UINT64 entry_time(UINT32 dir, UINT32 rec, UINT32 at) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 vlen = 0u;
  UINT32 off;
  UINT64 t;
  ntfs_attr_t ia;

  memset(buf, 0, sizeof(buf));
  if (ntfs_record_read(&fs, dir, buf) != 0) {
    return ~(UINT64)0;
  }
  off = value_at(buf, NTFS_AT_INDEX_ROOT, &vlen);
  if (off == 0u || vlen < 0x30u) {
    return ~(UINT64)0;
  }
  t = scan_entries(buf + off + 0x10, vlen - 0x10u, rec, at);
  if (t != ~(UINT64)0) {
    return t;
  }
  memset(&ia, 0, sizeof(ia));
  if (ntfs_attr_load(&fs, dir, NTFS_AT_INDEX_ALLOC, &ia) != 0 || !ia.non_resident) {
    kfree(ia.value);
    return ~(UINT64)0;
  }
  {
    UINT32 rsize = fs.index_record_size;
    UINT32 nrec = (UINT32)(ia.data_size / rsize);
    UINT32 vcn;

    for (vcn = 0u; vcn < nrec; vcn++) {
      UINT8 *blk;

      if (rsize < 0x100u || rsize > 4096u) {
        break;
      }
      blk = (UINT8 *)malloc(rsize);
      if (blk == NULL) {
        break;
      }
      if (ntf_run_read(&fs, ia.runs, ia.n_runs, (UINT64)vcn * rsize, blk,
                       rsize) == 0 &&
          memcmp(blk, "INDX", 4) == 0 && indx_fixup(blk, rsize) == 0) {
        t = scan_entries(blk + 0x18, rsize - 0x18u, rec, at);
      }
      free(blk);
      if (t != ~(UINT64)0) {
        kfree(ia.value);
        return t;
      }
    }
  }
  kfree(ia.value);
  return ~(UINT64)0;
}

int main(void) {
  blkdev_t dev;
  UINT8   *rd;
  UINT32   root;
  UINT32   a_rec;
  UINT32   sub;
  UINT32   inside;
  UINT32   y_rec;
  UINT64   root_created;
  UINT64   t_first;
  UINT64   t_sub;
  UINT64   t_inside;
  UINT64   t_write;
  UINT64   t_unlink;
  UINT64   t_rename;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  rd = (UINT8 *)malloc(4096u);
  CHECK(rd != NULL);
  if (rd == NULL) {
    return 1;
  }
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  root = fs.root_record;
  root_created = si_time(root, 0x00u);
  CHECK(root_created != ~(UINT64)0);

  /* ---- A. create in the root ------------------------------------------ */
  t_first = g_now;
  a_rec = ntfs_create_with_data(&fs, root, "a.txt", (const UINT8 *)"0123", 4u);
  CHECK(a_rec != 0u);
  /* The directory itself moved: an entry was added to its name list. */
  CHECK(si_time(root, 0x08u) == ft(t_first));
  CHECK(si_time(root, 0x10u) == ft(t_first));
  /* ... and it is still the directory it was, not a new one. */
  CHECK(si_time(root, 0x00u) == root_created);
  /* The listing copy in the parent's index entry is stamped too. */
  CHECK(entry_time(root, a_rec, 0x08u) == ft(t_first));
  CHECK(entry_time(root, a_rec, 0x10u) == ft(t_first));
  CHECK(entry_time(root, a_rec, 0x18u) == ft(t_first));
  CHECK(entry_time(root, a_rec, 0x20u) == ft(t_first));

  /* ---- B. a subdirectory ---------------------------------------------- */
  g_now += 60u;
  t_sub = g_now;
  sub = ntfs_mkdir(&fs, root, "sub");
  CHECK(sub != 0u);
  CHECK(si_time(root, 0x08u) == ft(t_sub));
  CHECK(entry_time(root, sub, 0x08u) == ft(t_sub));
  CHECK(entry_time(root, sub, 0x10u) == ft(t_sub));
  {
    UINT64 root_before = si_time(root, 0x08u);

    g_now += 60u;
    t_inside = g_now;
    inside = ntfs_create_with_data(&fs, sub, "b.txt", (const UINT8 *)"bcde", 4u);
    CHECK(inside != 0u);
    /* The subdirectory moved; its parent did not - nothing was added to the
     * root's name list. */
    CHECK(si_time(sub, 0x08u) == ft(t_inside));
    CHECK(si_time(sub, 0x10u) == ft(t_inside));
    CHECK(si_time(root, 0x08u) == root_before);
    CHECK(entry_time(sub, inside, 0x08u) == ft(t_inside));
    CHECK(entry_time(sub, inside, 0x10u) == ft(t_inside));
    /* A new subdirectory's own record is a birth: created == modified. */
    CHECK(si_time(sub, 0x00u) == ft(t_sub));
  }

  /* ---- C. writing a file ---------------------------------------------- */
  g_now += 60u;
  t_write = g_now;
  memset(rd, 'w', 4096u);
  CHECK(ntfs_data_write(&fs, inside, 0u, rd, 4096u) == 4096);
  /* The listing copy follows the write, and only its modified / MFT-changed
   * move: the entry was created at t_inside and stays that way. */
  CHECK(entry_time(sub, inside, 0x10u) == ft(t_write));
  CHECK(entry_time(sub, inside, 0x18u) == ft(t_write));
  CHECK(entry_time(sub, inside, 0x08u) == ft(t_inside));
  /* Writing a file is not a change to its directory's name list. */
  CHECK(si_time(sub, 0x08u) == ft(t_inside));

  /* ---- D. unlink ------------------------------------------------------- */
  g_now += 60u;
  t_unlink = g_now;
  CHECK(ntfs_unlink(&fs, sub, "b.txt") == 0);
  CHECK(si_time(sub, 0x08u) == ft(t_unlink));
  CHECK(si_time(sub, 0x10u) == ft(t_unlink));
  CHECK(si_time(sub, 0x00u) == ft(t_sub)); /* still the same directory */

  /* ---- E. cross-directory rename -------------------------------------- */
  g_now += 60u;
  t_rename = g_now;
  CHECK(ntfs_create_with_data(&fs, sub, "c.txt", (const UINT8 *)"c", 1u) != 0u);
  g_now += 60u;
  t_rename = g_now;
  CHECK(ntfs_rename(&fs, sub, "c.txt", root, "y.txt") == 0);
  CHECK(si_time(sub, 0x08u) == ft(t_rename));
  CHECK(si_time(root, 0x08u) == ft(t_rename));
  y_rec = ntfs_lookup(&fs, root, "y.txt");
  CHECK(y_rec != 0u);
  if (y_rec != 0u) {
    CHECK(entry_time(root, y_rec, 0x08u) == ft(t_rename));
    CHECK(entry_time(root, y_rec, 0x10u) == ft(t_rename));
  }

  /* ---- F. no clock ----------------------------------------------------- */
  {
    UINT64 root_mtime = si_time(root, 0x08u);
    UINT32 z;

    g_now = 0u;
    z = ntfs_create_with_data(&fs, root, "z.txt", (const UINT8 *)"z", 1u);
    CHECK(z != 0u);
    /* Nothing is stamped: the directory keeps the time it had, and the record
     * and its entry are left at zero rather than at 1601-01-01. */
    CHECK(si_time(root, 0x08u) == root_mtime);
    CHECK(si_time(z, 0x00u) == 0u);
    if (z != 0u) {
      CHECK(entry_time(root, z, 0x08u) == 0u);
    }
  }

  printf("[NTFS-DIR-TIME-TEST] %u checks, %u failures\n", checks, failures);
  free(rd);
  return failures == 0u ? 0 : 1;
}
