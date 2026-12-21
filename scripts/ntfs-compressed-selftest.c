/* Host-side check for NTFS files whose $DATA is not stored in the clear.
 *
 * Two attribute flags change what the bytes on the medium mean: 0x0001 says
 * the stream is LZNT1-compressed (16-cluster compression units, sparse units
 * standing for zeroes, the last unit padded), 0x4000 says it is EFS-encrypted.
 * This driver implements neither decoder, and it used to ignore both flags
 * entirely - the runlist of a compressed file is a perfectly ordinary runlist,
 * so ntfs_data_read() walked it and handed back the *encoded* bytes as file
 * content. Copying such a file out produced a copy that looked complete and
 * was garbage, reading an encrypted one exposed ciphertext as text, and
 * nothing in the log said so. Writes and truncation were worse: they laid
 * plain bytes into a stream the volume expects as an LZNT1 unit, and rewrote
 * the runlist of a stream whose layout they cannot even measure.
 *
 * The driver now refuses all three with one log line per cause (capped), and
 * keeps working normally on everything else: sparse streams (flag 0x8000) are
 * still read, resident values are still read even when the flag is set (LZNT1
 * only ever applies to a value that had to leave the record, and EFS data
 * never fits in one), and clearing the flag makes the file readable again,
 * which is how this test proves the refusal did not touch the bytes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB, 2048 clusters of 4 KiB */
#define SECTOR        512u
#define CS            4096u
#define LOG_CAP       (4096u)

static UINT8     image[TOTAL_SECTORS * SECTOR];
static ntfs_fs_t fs;
static UINT32    checks, failures;
static char      g_log[LOG_CAP];
static UINT32    g_log_n;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* The driver logs through kputs(); capture it so the refusal's wording is part
 * of the assertion, not just the -1. */
void kputs(const char *s) {
  while (*s != '\0' && g_log_n + 1u < LOG_CAP) {
    g_log[g_log_n++] = *s++;
  }
  g_log[g_log_n] = '\0';
}

void kputs_hex(UINT64 v) {
  char  tmp[19];
  UINT32 n = 0u;

  tmp[n++] = '0';
  tmp[n++] = 'x';
  if (v == 0u) {
    tmp[n++] = '0';
  } else {
    char   rev[17];
    UINT32 r = 0u;

    while (v != 0u && r < 16u) {
      UINT32 d = (UINT32)(v & 0xFu);

      rev[r++] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
      v >>= 4;
    }
    while (r != 0u) {
      tmp[n++] = rev[--r];
    }
  }
  tmp[n] = '\0';
  kputs(tmp);
}

void kputs_dec(UINT64 v) {
  char  tmp[24];
  UINT32 n = 0u;

  if (v == 0u) {
    kputs("0");
    return;
  }
  while (v != 0u && n < 23u) {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  while (n != 0u) {
    char one[2];

    one[0] = tmp[--n];
    one[1] = '\0';
    kputs(one);
  }
}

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

static int log_has(const char *needle) {
  return strstr(g_log, needle) != NULL;
}

static void log_reset(void) {
  memset(g_log, 0, sizeof(g_log));
  g_log_n = 0u;
}

/* Locate the unnamed non-resident $DATA attribute of `rec` and write `flags`
 * into its header (bytes 0x0C..0x0D). Returns 0 on success. */
static int set_data_flags(UINT32 rec, UINT16 flags) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 used;
  UINT32 o;

  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return -1;
  }
  used = ntf_le32(buf + 0x18);
  o = ntf_rec_attr_off(buf);
  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + o);
    UINT32 l = ntf_le32(buf + o + 4);

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_DATA && buf[o + 9] == 0u) {
      ntf_st16(buf + o + 0x0C, flags);
      return ntfs_record_write(&fs, rec, buf);
    }
    o += l;
  }
  fprintf(stderr, "fixture: no $DATA in record %u\n", rec);
  return -1;
}

static UINT16 data_flags(UINT32 rec) {
  ntfs_attr_t at;

  if (ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) != 0) {
    return 0xFFFFu;
  }
  kfree(at.value);
  return at.flags;
}

static UINT64 data_size_of(UINT32 rec) {
  UINT64 s = ~(UINT64)0u;

  (void)ntfs_data_size(&fs, rec, &s);
  return s;
}

int main(void) {
  blkdev_t      dev;
  UINT8        *src;
  UINT8        *rd;
  UINT8        *small;
  UINT32        rec;
  UINT32        res;
  UINT32        i;
  static UINT8  before[8u * CS];

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(8u * CS);
  rd = (UINT8 *)malloc(8u * CS);
  small = (UINT8 *)malloc(64u);
  CHECK(src != NULL && rd != NULL && small != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  for (i = 0u; i < 8u * CS; i++) {
    src[i] = (UINT8)((i * 37u + 5u) & 0xFFu);
  }
  for (i = 0u; i < 64u; i++) {
    small[i] = (UINT8)('A' + (i % 26u));
  }

  /* ---- A. a plain 8 KiB file reads, and its bytes are the file's --------- */
  rec = ntfs_create_with_data(&fs, fs.root_record, "plain.bin", src, 8u * CS);
  CHECK(rec != 0u);
  CHECK(data_flags(rec) == 0u);
  CHECK(data_size_of(rec) == 8u * CS);
  memset(rd, 0, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == (int)(8u * CS));
  CHECK(memcmp(rd, src, 8u * CS) == 0);
  memcpy(before, rd, 8u * CS);

  /* ---- B. flag 0x0001: read refuses, and says which flag ---------------- */
  log_reset();
  CHECK(set_data_flags(rec, NTFS_ATTR_F_COMPRESSED) == 0);
  CHECK(data_flags(rec) == NTFS_ATTR_F_COMPRESSED);
  memset(rd, 0xEE, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == -1);
  CHECK(log_has("is LZNT1-compressed; this driver cannot decode it, refusing"));
  /* A refused read must not have written anything into the caller's buffer. */
  CHECK(rd[0] == 0xEEu && rd[8u * CS - 1u] == 0xEEu);
  /* Reading past the end is still "0 bytes", not a refusal: the caller asked
   * for nothing, and EOF is knowable without decoding anything. */
  CHECK(ntfs_data_read(&fs, rec, 8u * CS, rd, 16u) == 0);

  /* ---- C. the medium is untouched: clear the flag, read the same bytes --- */
  CHECK(set_data_flags(rec, 0u) == 0);
  CHECK(data_flags(rec) == 0u);
  memset(rd, 0, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == (int)(8u * CS));
  CHECK(memcmp(rd, before, 8u * CS) == 0);

  /* ---- D. a write into an encoded stream is refused, file unchanged ------ */
  CHECK(set_data_flags(rec, NTFS_ATTR_F_COMPRESSED) == 0);
  CHECK(ntfs_data_write(&fs, rec, 0u, small, 16u) == -1);
  CHECK(data_size_of(rec) == 8u * CS);
  CHECK(set_data_flags(rec, 0u) == 0);
  memset(rd, 0, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == (int)(8u * CS));
  CHECK(memcmp(rd, before, 8u * CS) == 0);

  /* ---- E. so is emptying it ---------------------------------------------- */
  CHECK(set_data_flags(rec, NTFS_ATTR_F_COMPRESSED) == 0);
  CHECK(ntfs_data_truncate(&fs, rec) == -1);
  CHECK(data_size_of(rec) == 8u * CS);
  CHECK(set_data_flags(rec, 0u) == 0);
  memset(rd, 0, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == (int)(8u * CS));
  CHECK(memcmp(rd, before, 8u * CS) == 0);

  /* ---- F. EFS flag 0x4000 is refused with its own wording ----------------- */
  log_reset();
  CHECK(set_data_flags(rec, NTFS_ATTR_F_ENCRYPTED) == 0);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == -1);
  CHECK(log_has("is EFS-encrypted; this driver cannot decode it, refusing"));
  CHECK(!log_has("LZNT1-compressed"));
  CHECK(set_data_flags(rec, 0u) == 0);

  /* ---- G. sparse (0x8000) is still read: it is a layout, not an encoding -- */
  log_reset();
  CHECK(set_data_flags(rec, NTFS_ATTR_F_SPARSE) == 0);
  memset(rd, 0, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == (int)(8u * CS));
  CHECK(memcmp(rd, before, 8u * CS) == 0);
  CHECK(!log_has("cannot decode it"));
  /* Both bits together still name an encoded stream. */
  CHECK(set_data_flags(rec,
                       (UINT16)(NTFS_ATTR_F_SPARSE | NTFS_ATTR_F_COMPRESSED)) == 0);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == -1);
  CHECK(set_data_flags(rec, 0u) == 0);

  /* ---- H. a resident value keeps reading even with the flag set ----------
   * LZNT1 only ever applies once the value had to leave the record, so a
   * record from a writer that sets the flag early (or a hand-made fixture)
   * must not become unreadable. This is the boundary of the refusal. */
  res = ntfs_create_with_data(&fs, fs.root_record, "small.bin", small, 64u);
  CHECK(res != 0u);
  CHECK(data_flags(res) == 0u);
  CHECK(set_data_flags(res, NTFS_ATTR_F_COMPRESSED) == 0);
  memset(rd, 0, 64u);
  CHECK(ntfs_data_read(&fs, res, 0u, rd, 64u) == 64);
  CHECK(memcmp(rd, small, 64u) == 0);
  CHECK(set_data_flags(res, 0u) == 0);

  /* ---- I. the refusal is capped, not one line per read ------------------- */
  log_reset();
  CHECK(set_data_flags(rec, NTFS_ATTR_F_COMPRESSED) == 0);
  for (i = 0u; i < 64u; i++) {
    CHECK(ntfs_data_read(&fs, rec, 0u, rd, CS) == -1);
  }
  {
    UINT32 lines = 0u;
    const char *p = g_log;

    while (*p != '\0') {
      if (*p == '\n') {
        lines++;
      }
      p++;
    }
    /* 8 is the cap shared with the other NTFS log helpers; one per read would
     * be 64 lines and bury the rest of the boot log. */
    CHECK(lines <= 8u);
    CHECK(lines >= 1u);
  }
  CHECK(set_data_flags(rec, 0u) == 0);

  /* ---- J. the flag survives a remount, and the refusal comes back -------- */
  CHECK(set_data_flags(rec, NTFS_ATTR_F_COMPRESSED) == 0);
  CHECK(ntfs_sync(&fs) == 0);
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  rec = ntfs_lookup(&fs, fs.root_record, "plain.bin");
  CHECK(rec != 0u);
  CHECK(data_flags(rec) == NTFS_ATTR_F_COMPRESSED);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == -1);
  CHECK(set_data_flags(rec, 0u) == 0);
  memset(rd, 0, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == (int)(8u * CS));
  CHECK(memcmp(rd, before, 8u * CS) == 0);

  free(src);
  free(rd);
  free(small);
  printf("ntfs compressed/encrypted selftest: %u checks, %u failures\n",
         checks, failures);
  return failures == 0u ? 0 : 1;
}
