/* Host-side check for NTFS files whose $DATA is not stored in the clear.
 *
 * Two attribute flags change what the bytes on the medium mean: 0x0001 says
 * the stream is LZNT1-compressed (compression units of 2^exp clusters, sparse
 * units standing for zeroes, the last unit padded), 0x4000 says it is
 * EFS-encrypted.
 *
 * The driver used to ignore both flags entirely - the runlist of a compressed
 * file is a perfectly ordinary runlist, so ntfs_data_read() walked it and
 * handed back the *encoded* bytes as file content. Copying such a file out
 * produced a copy that looked complete and was garbage, reading an encrypted
 * one exposed ciphertext as text, and nothing in the log said so. A refusal
 * followed, which was honest but left every compressed file unreadable.
 *
 * Reading LZNT1 is implemented now (fs/ntfs/lznt1.c plus the unit walk in
 * ntfs_data_read). What this test pins down:
 *   - a well-formed compressed unit decodes to the file's bytes, including a
 *     read that starts mid-chunk and crosses a chunk boundary;
 *   - a unit that the encoder could not shrink is stored raw and is read
 *     as-is, not decoded;
 *   - a stream that does not decode is refused whole - the caller's buffer is
 *     left untouched, not half-filled;
 *   - EFS is still refused, writes and truncation into an LZNT1 stream are
 *     still refused (this driver can read a unit but cannot produce one), and
 *     sparse streams and resident values keep working;
 *   - clearing the flag makes the file readable as before, which is how this
 *     test proves the refusal never touched the bytes.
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

/* Same walk, but also writes the compression unit exponent (header 0x22). The
 * flag alone would leave the read path on its default of 16 clusters, which is
 * right for a real volume and wrong for a test that wants a small unit. */
static int set_data_encoding(UINT32 rec, UINT16 flags, UINT16 comp_exp) {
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
      ntf_st16(buf + o + 0x22, comp_exp);
      return ntfs_record_write(&fs, rec, buf);
    }
    o += l;
  }
  fprintf(stderr, "fixture: no $DATA in record %u\n", rec);
  return -1;
}

/* Rewrite the non-resident $DATA run list as exactly `n` runs, given the VCN
 * and LCN of each. The allocation size (header 0x28) is set from the run
 * lengths, so the record stays self-consistent. This is how the fixture
 * produces a compression unit whose clusters come from more than one extent -
 * the layout a file gets when it is compressed on a volume that no longer has
 * a free 16-cluster stretch. Returns 0 on success. */
static int set_data_runs(UINT32 rec, const UINT64 *vcns, const UINT64 *lcns,
                         const UINT64 *counts, UINT32 n) {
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
      UINT32 ro = o + ntf_le16(buf + o + 0x20);
      UINT32 cap = o + l; /* first byte past the attribute */
      UINT64 prev = 0u;
      UINT64 total = 0u;
      UINT32 k;

      if (ro < o + NTFS_ATTR_HDR || ro >= cap) {
        fprintf(stderr, "fixture: bad run list offset in record %u\n", rec);
        return -1;
      }
      for (k = 0u; k < n; k++) {
        UINT64 len = counts[k];
        int    sparse = (lcns[k] == ~(UINT64)0u); /* a hole inside the unit */
        INT64  d = (INT64)lcns[k] - (INT64)prev;
        UINT32 lb = 1u;
        UINT32 ob = sparse ? 0u : 1u;

        while (lb < 8u && (len >> (lb * 8u)) != 0u) {
          lb++;
        }
        /* Seven bytes is the widest offset the fixture ever needs; a delta
         * that does not fit means the test picked clusters absurdly far
         * apart, which is a bug in the test, not in the driver. */
        while (!sparse && ob < 7u) {
          INT64 lim = ((INT64)1) << (ob * 8u - 1u);

          if (d >= -lim && d <= lim - 1) {
            break;
          }
          ob++;
        }
        if (!sparse) {
          INT64 lim = ((INT64)1) << (ob * 8u - 1u);

          if (d < -lim || d > lim - 1) {
            fprintf(stderr, "fixture: run offset does not encode\n");
            return -1;
          }
        }
        if (ro + 1u + lb + ob > cap) {
          fprintf(stderr, "fixture: run list does not fit in record %u\n", rec);
          return -1;
        }
        buf[ro++] = (UINT8)((ob << 4) | lb);
        {
          UINT32 b;
          for (b = 0u; b < lb; b++) {
            buf[ro++] = (UINT8)((len >> (b * 8u)) & 0xFFu);
          }
          for (b = 0u; b < ob; b++) {
            buf[ro++] = (UINT8)(((UINT64)d >> (b * 8u)) & 0xFFu);
          }
        }
        if (!sparse) {
          prev = (INT64)lcns[k];
        }
        total += len;
        (void)vcns[k]; /* implied by the run lengths; documented at the call */
      }
      if (ro + 1u > cap) {
        fprintf(stderr, "fixture: no room for the run list terminator\n");
        return -1;
      }
      buf[ro] = 0u;
      ntf_st64(buf + o + 0x28, total * fs.cluster_size);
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

  /* ---- B. flag 0x0001 over bytes that are not an LZNT1 stream: refused ----
   * The flag alone does not make a file decodable: this stream is the plain
   * pattern, whose first 16-bit chunk header has signature bits 0b010 where
   * LZNT1 requires 0b011. Refusing is the point - decoding what one can and
   * handing that back would be garbage presented as content. */
  log_reset();
  CHECK(set_data_flags(rec, NTFS_ATTR_F_COMPRESSED) == 0);
  CHECK(data_flags(rec) == NTFS_ATTR_F_COMPRESSED);
  memset(rd, 0xEE, 8u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == -1);
  CHECK(log_has("is LZNT1-compressed and a compression unit does not decode"));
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

  /* ---- K. a well-formed LZNT1 unit decodes to the file's bytes -----------
   * Eight KiB of 'Z' is two chunks, each "literal Z, then a 4095-byte
   * back-reference to it": four payload bytes per chunk, six with the header.
   * The stream goes into the two clusters the file already owns, with flag
   * 0x0001 and a unit exponent of 4 (sixteen 4 KiB clusters) - the shape
   * Windows writes, where the run is *shorter* than the unit, which is what
   * says "this unit is compressed" in the first place. */
  {
    UINT8      *enc = (UINT8 *)malloc(2u * CS);
    UINT8      *want = (UINT8 *)malloc(2u * CS);
    UINT8      *got = (UINT8 *)malloc(2u * CS);
    ntfs_attr_t kat;
    UINT32      zrec;
    UINT64      zlcn;
    UINT32      o = 0u;

    CHECK(enc != NULL && want != NULL && got != NULL);
    for (i = 0u; i < 2u * CS; i++) {
      want[i] = 0x5Au;
    }
    zrec = ntfs_create_with_data(&fs, fs.root_record, "packed.bin", want,
                                 2u * CS);
    CHECK(zrec != 0u);
    CHECK(ntfs_attr_load(&fs, zrec, NTFS_AT_DATA, &kat) == 0);
    CHECK(kat.non_resident != 0u);
    CHECK(kat.n_runs >= 1u && kat.runs[0].count >= 2u);
    zlcn = kat.runs[0].lcn;
    kfree(kat.value);
    memset(enc, 0, 2u * CS);
    for (i = 0u; i < 2u; i++) {
      enc[o++] = 0x03u; /* payload length 4 - 1 */
      enc[o++] = 0xB0u; /* compressed chunk, signature 0b011 */
      enc[o++] = 0x02u; /* token 1 literal, token 2 back-reference */
      enc[o++] = 0x5Au; /* the literal */
      enc[o++] = 0xFCu; /* length 4095 - 3 */
      enc[o++] = 0x0Fu; /* distance 1 - 1, inside the chunk */
    }
    CHECK(blkdev_write(&dev, zlcn * fs.sectors_per_cluster,
                       (UINTN)(2u * fs.sectors_per_cluster), enc) == 0);

    CHECK(set_data_encoding(zrec, NTFS_ATTR_F_COMPRESSED, 4u) == 0);
    memset(got, 0, 2u * CS);
    CHECK(ntfs_data_read(&fs, zrec, 0u, got, 2u * CS) == (int)(2u * CS));
    CHECK(memcmp(got, want, 2u * CS) == 0);
    /* A read that starts inside a chunk and crosses the chunk boundary: the
     * unit has to be decoded from its first cluster, not from the offset. */
    memset(got, 0, 2u * CS);
    CHECK(ntfs_data_read(&fs, zrec, 4000u, got, 200u) == 200);
    CHECK(memcmp(got, want + 4000u, 200u) == 0);
    /* And one that runs off the end stops at the file's size. */
    memset(got, 0, 2u * CS);
    CHECK(ntfs_data_read(&fs, zrec, 2u * CS - 1u, got, 64u) == 1);
    CHECK(got[0] == 0x5Au);

    /* ---- L. a stream that does not decode is refused whole ---------------- */
    enc[1] = 0x70u; /* signature bits 0b111: not a chunk header */
    CHECK(blkdev_write(&dev, zlcn * fs.sectors_per_cluster,
                       (UINTN)(2u * fs.sectors_per_cluster), enc) == 0);
    memset(got, 0xEE, 2u * CS);
    CHECK(ntfs_data_read(&fs, zrec, 0u, got, 2u * CS) == -1);
    CHECK(got[0] == 0xEEu && got[2u * CS - 1u] == 0xEEu);
    /* The wording of that refusal is asserted in section B; the counter that
     * caps the log is shared and has reached its limit by now. */
    enc[1] = 0xB0u;
    CHECK(blkdev_write(&dev, zlcn * fs.sectors_per_cluster,
                       (UINTN)(2u * fs.sectors_per_cluster), enc) == 0);
    /* Clearing the flag gives the medium's bytes back: the read path decodes
     * only when the attribute says the stream is encoded. */
    CHECK(set_data_encoding(zrec, 0u, 0u) == 0);
    memset(got, 0, 2u * CS);
    CHECK(ntfs_data_read(&fs, zrec, 0u, got, 2u * CS) == (int)(2u * CS));
    CHECK(memcmp(got, enc, 2u * CS) == 0);

    free(enc);
    free(want);
    free(got);
  }

  /* ---- M. a unit the encoder could not shrink is stored raw -------------- */
  {
    UINT8 *big = (UINT8 *)malloc(4u * CS);
    UINT8 *got = (UINT8 *)malloc(4u * CS);
    UINT32 rrec;

    CHECK(big != NULL && got != NULL);
    for (i = 0u; i < 4u * CS; i++) {
      big[i] = (UINT8)(i * 91u + 17u);
    }
    rrec = ntfs_create_with_data(&fs, fs.root_record, "raw.bin", big, 4u * CS);
    CHECK(rrec != 0u);
    /* Unit exponent 2 = four clusters, so the file fills exactly one unit and
     * every cluster in it is allocated: the unit is raw, and decoding it would
     * turn the data into nonsense. */
    CHECK(set_data_encoding(rrec, NTFS_ATTR_F_COMPRESSED, 2u) == 0);
    memset(got, 0, 4u * CS);
    CHECK(ntfs_data_read(&fs, rrec, 0u, got, 4u * CS) == (int)(4u * CS));
    CHECK(memcmp(got, big, 4u * CS) == 0);
    CHECK(set_data_encoding(rrec, 0u, 0u) == 0);
    free(big);
    free(got);
  }

  /* ---- N. a unit whose clusters are split across two runs still decodes ----
   * Nothing in the format says a compression unit sits in one extent; a file
   * compressed on a fragmented volume simply gets two runs inside its unit.
   * The read path used to insist on one run covering the whole payload from
   * the unit's first VCN and refused everything else as damage, which turned
   * those files into "a compression unit does not decode".
   *
   * The stream here is two literal-only chunks of 300 groups each: 2700 bytes
   * of payload apiece, 4800 bytes of output, and the second chunk starts at
   * offset 2702 so its bytes straddle the 4096-byte cluster boundary. That is
   * the smallest shape that can actually be fragmented, because a chunk is at
   * most 4096 bytes and a payload shorter than one cluster never reaches a
   * second extent. */
  {
    UINT32      cs = (UINT32)fs.cluster_size;
    UINT8      *want = (UINT8 *)malloc(2u * cs);
    UINT8      *got = (UINT8 *)malloc(2u * cs);
    UINT8      *pad = (UINT8 *)malloc(cs);
    UINT8      *enc = (UINT8 *)malloc(2u * cs);
    ntfs_attr_t sat;
    UINT32      zrec2;
    UINT32      srec;
    UINT64      lcn0 = 0u;
    UINT64      lcn1 = 0u;
    UINT64      vcn[2];
    UINT64      lcn[2];
    UINT64      cnt[2];
    UINT32      o2 = 0u;
    UINT32      g;

    CHECK(want != NULL && got != NULL && pad != NULL && enc != NULL);
    memset(want, 0, 2u * cs);
    memset(enc, 0, 2u * cs);
    for (g = 0u; g < 600u; g++) {
      UINT32 c;

      for (c = 0u; c < 8u; c++) {
        want[g * 8u + c] = (UINT8)((g * 7u + c * 13u) & 0xFFu);
      }
    }
    for (g = 0u; g < 2u; g++) {
      UINT32 payload = 9u * 300u; /* 300 groups: one flags byte + 8 literals */
      UINT16 hdr = (UINT16)(0xB000u | (payload - 1u));
      UINT32 k;

      enc[o2++] = (UINT8)(hdr & 0xFFu);
      enc[o2++] = (UINT8)(hdr >> 8);
      for (k = 0u; k < 300u; k++) {
        enc[o2++] = 0x00u; /* every token in this group is a literal */
        memcpy(enc + o2, want + (g * 2400u) + k * 8u, 8u);
        o2 += 8u;
      }
    }
    CHECK(o2 > cs); /* the stream really does cross the cluster boundary */
    for (g = 0u; g < cs; g++) {
      pad[g] = 0x11u;
    }

    zrec2 = ntfs_create_with_data(&fs, fs.root_record, "split.bin", want,
                                  4800u);
    CHECK(zrec2 != 0u);
    CHECK(ntfs_attr_load(&fs, zrec2, NTFS_AT_DATA, &sat) == 0);
    CHECK(sat.non_resident != 0u && sat.n_runs >= 1u);
    lcn0 = sat.runs[0].lcn;
    kfree(sat.value);
    /* The second half of the unit has to live in an unrelated extent. */
    srec = ntfs_create_with_data(&fs, fs.root_record, "spare.bin", pad, cs);
    CHECK(srec != 0u);
    CHECK(ntfs_attr_load(&fs, srec, NTFS_AT_DATA, &sat) == 0);
    lcn1 = sat.runs[0].lcn;
    kfree(sat.value);
    CHECK(lcn1 != lcn0);

    CHECK(blkdev_write(&dev, lcn0 * fs.sectors_per_cluster,
                       (UINTN)fs.sectors_per_cluster, enc) == 0);
    CHECK(blkdev_write(&dev, lcn1 * fs.sectors_per_cluster,
                       (UINTN)fs.sectors_per_cluster, enc + cs) == 0);

    vcn[0] = 0u;
    vcn[1] = 1u;
    lcn[0] = lcn0;
    lcn[1] = lcn1;
    cnt[0] = 1u;
    cnt[1] = 1u;
    CHECK(set_data_encoding(zrec2, NTFS_ATTR_F_COMPRESSED, 4u) == 0);
    CHECK(set_data_runs(zrec2, vcn, lcn, cnt, 2u) == 0);
    memset(got, 0, 4800u);
    CHECK(ntfs_data_read(&fs, zrec2, 0u, got, 4800u) == 4800);
    CHECK(memcmp(got, want, 4800u) == 0);

    /* A hole inside the payload is damage, not a second extent: the bytes
     * behind it would shift, so the read is refused whole. */
    lcn[1] = ~(UINT64)0u; /* sparse run covering the rest of the payload */
    cnt[1] = 1u;
    CHECK(set_data_runs(zrec2, vcn, lcn, cnt, 2u) == 0);
    memset(got, 0xEE, 2u * cs);
    CHECK(ntfs_data_read(&fs, zrec2, 0u, got, 4800u) == -1);
    CHECK(got[0] == 0xEEu && got[4799] == 0xEEu);

    free(want);
    free(got);
    free(pad);
    free(enc);
  }

  free(src);
  free(rd);
  free(small);
  printf("ntfs compressed/encrypted selftest: %u checks, %u failures\n",
         checks, failures);
  return failures == 0u ? 0 : 1;
}
