/* Host-side check that an NTFS record carries real times.
 *
 * Every record has two copies of four timestamps: $STANDARD_INFORMATION
 * (created 0x00, modified 0x08, MFT-changed 0x10, accessed 0x18) and the
 * unnamed $FILE_NAME value (created 0x08, modified 0x10, MFT-changed 0x18,
 * accessed 0x20; +0x00 is the parent reference). Windows shows and sorts by
 * the SI copy, `ls -l` on Linux reads the same fields, and this driver wrote
 * neither: $STANDARD_INFORMATION was built as a zeroed 48-byte value with only
 * FILE_ATTRIBUTE_ARCHIVE set, and $FILE_NAME carried parent/sizes and a zeroed
 * time region. A file made on this system therefore appeared with
 * 1601-01-01T00:00:00Z for all four times, and a file edited afterwards kept
 * its creation date as its modification date on the medium.
 *
 * The clock is injected through the same weak rtc_unix() the kernel exports
 * (kernel/rtc.c), so the expectations are exact numbers rather than "changed
 * somehow": FILETIME = unix * 10^7 + 116444736000000000.
 *
 * Sections:
 *   A create: all four SI times and all four FILE_NAME times are now
 *   B growing write: modified / MFT-changed move, created does not
 *   C same-length overwrite: still a modification (this is the case the
 *     size-sync path returns early on, so it is its own section)
 *   D truncate: modified moves, created stays
 *   E mkdir: a directory is stamped like a file, and a child created inside it
 *     carries the time of its own creation
 *   F no clock: nothing is stamped (a zero date is never written over a real
 *     one, and a record built with no clock keeps its zeros instead of 1970)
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
 * constants are repeated here instead of taken from ntfs_int.h so this test can
 * also be compiled against the driver as it was before the batch (the reverse
 * run that proves it catches the defect). */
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

/* SI time at `at` (0 = created, 8 = modified, 0x10 = MFT changed, 0x18 =
 * accessed), or all-ones when the value is missing. */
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

/* $FILE_NAME time at `at` (8/0x10/0x18/0x20). */
static UINT64 fn_time(UINT32 rec, UINT32 at) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 vlen = 0u;
  UINT32 off;

  memset(buf, 0, sizeof(buf));
  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return ~(UINT64)0;
  }
  off = value_at(buf, NTFS_AT_FILE_NAME, &vlen);
  if (off == 0u || vlen < at + 8u) {
    return ~(UINT64)0;
  }
  return ntf_le64(buf + off + at);
}

/* The attribute flags of $STANDARD_INFORMATION, which live at 0x20 (after the
 * four FILETIMEs at 0x00/0x08/0x10/0x18), or all-ones when unreadable. */
static UINT32 si_attr(UINT32 rec) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 vlen = 0u;
  UINT32 off;

  memset(buf, 0, sizeof(buf));
  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return 0xFFFFFFFFu;
  }
  off = value_at(buf, NTFS_AT_STANDARD_INFO, &vlen);
  if (off == 0u || vlen < 0x24u) {
    return 0xFFFFFFFFu;
  }
  return ntf_le32(buf + off + 0x20u);
}

int main(void) {
  blkdev_t dev;
  UINT8   *rd;
  UINT64   t_create;
  UINT64   t_write;
  UINT64   t_over;
  UINT64   t_trunc;
  UINT32   rec;
  UINT32   sub;
  UINT32   sub_rec = 0u;
  UINT64   size = 0u;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  rd = (UINT8 *)malloc(4096u);
  CHECK(rd != NULL);
  if (rd == NULL) {
    return 1;
  }
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);

  /* ---- A. create ------------------------------------------------------ */
  t_create = g_now;
  rec = ntfs_create_with_data(&fs, fs.root_record, "a.txt",
                              (const UINT8 *)"0123456789", 10u);
  CHECK(rec != 0u);
  CHECK(si_time(rec, 0x00u) == ft(t_create)); /* created */
  CHECK(si_time(rec, 0x08u) == ft(t_create)); /* modified */
  CHECK(si_time(rec, 0x10u) == ft(t_create)); /* MFT changed */
  CHECK(si_time(rec, 0x18u) == ft(t_create)); /* accessed */
  CHECK(fn_time(rec, 0x08u) == ft(t_create));
  CHECK(fn_time(rec, 0x10u) == ft(t_create));
  CHECK(fn_time(rec, 0x18u) == ft(t_create));
  CHECK(fn_time(rec, 0x20u) == ft(t_create));
  /* The point of the whole batch: 1601-01-01 (or 1970) must not be what a
   * freshly created file says. */
  CHECK(si_time(rec, 0x08u) != 0u);
  CHECK(si_time(rec, 0x00u) == si_time(rec, 0x08u));
  /* The flags are at 0x20 - before this batch they were written at 0x00, so
   * the creation time held 32 ticks and the flags read back as 0. */
  CHECK(si_attr(rec) == 0x20u);
  /* The formatter's root directory carries FILE_ATTRIBUTE_DIRECTORY at 0x20. */
  CHECK(si_attr(fs.root_record) == 0x10u);

  /* ---- B. growing write ----------------------------------------------- */
  g_now += 60u;
  t_write = g_now;
  memset(rd, 'w', 4096u);
  CHECK(ntfs_data_write(&fs, rec, 0u, rd, 4096u) == 4096);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == 4096u);
  CHECK(si_time(rec, 0x08u) == ft(t_write));
  CHECK(si_time(rec, 0x10u) == ft(t_write));
  CHECK(fn_time(rec, 0x10u) == ft(t_write));
  CHECK(fn_time(rec, 0x18u) == ft(t_write));
  /* A modification is not a birth. */
  CHECK(si_time(rec, 0x00u) == ft(t_create));
  CHECK(fn_time(rec, 0x08u) == ft(t_create));

  /* ---- C. same-length overwrite --------------------------------------- */
  g_now += 60u;
  t_over = g_now;
  memset(rd, 'o', 4096u);
  CHECK(ntfs_data_write(&fs, rec, 0u, rd, 4096u) == 4096);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == 4096u); /* the write changed nothing about the length */
  CHECK(si_time(rec, 0x08u) == ft(t_over));
  CHECK(fn_time(rec, 0x10u) == ft(t_over));
  CHECK(si_time(rec, 0x00u) == ft(t_create));
  /* The bytes really did change (this is not a no-op write). */
  {
    UINT8 one[1];

    CHECK(ntfs_data_read(&fs, rec, 0u, one, 1u) == 1);
    CHECK(one[0] == (UINT8)'o');
  }

  /* ---- D. truncate ---------------------------------------------------- */
  g_now += 60u;
  t_trunc = g_now;
  CHECK(ntfs_data_truncate(&fs, rec) == 0);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == 0u);
  CHECK(si_time(rec, 0x08u) == ft(t_trunc));
  CHECK(si_time(rec, 0x00u) == ft(t_create));
  CHECK(fn_time(rec, 0x10u) == ft(t_trunc));
  CHECK(fn_time(rec, 0x08u) == ft(t_create));

  /* ---- E. directories ------------------------------------------------- */
  g_now += 60u;
  sub = ntfs_mkdir(&fs, fs.root_record, "sub");
  CHECK(sub != 0u);
  CHECK(si_time(sub, 0x00u) == ft(g_now));
  CHECK(si_time(sub, 0x08u) == ft(g_now));
  CHECK(fn_time(sub, 0x08u) == ft(g_now));
  {
    UINT64      t_sub = g_now;
    const char *nm = "inside.txt";

    g_now += 60u;
    sub_rec = ntfs_create_with_data(&fs, sub, nm,
                                    (const UINT8 *)"xy", 2u);
    CHECK(sub_rec != 0u);
    CHECK(si_time(sub_rec, 0x00u) == ft(g_now));
    CHECK(si_time(sub_rec, 0x08u) == ft(g_now));
    CHECK(si_time(sub_rec, 0x00u) != ft(t_sub));
  }

  /* ---- F. no clock ---------------------------------------------------- */
  g_now = 0u;
  {
    UINT32 z = ntfs_create_with_data(&fs, fs.root_record, "z.txt",
                                     (const UINT8 *)"z", 1u);

    CHECK(z != 0u);
    /* No clock means no claim: the field stays as it was (zero), it is not
     * stamped with 1601-01-01 or 1970. */
    CHECK(si_time(z, 0x00u) == 0u);
    CHECK(si_time(z, 0x08u) == 0u);
    CHECK(fn_time(z, 0x08u) == 0u);
  }

  printf("[NTFS-TIME-TEST] %u checks, %u failures\n", checks, failures);
  free(rd);
  return failures == 0u ? 0 : 1;
}
