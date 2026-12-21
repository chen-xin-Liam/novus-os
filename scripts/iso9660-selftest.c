/* Host-side check for the ISO 9660 / Joliet reader.
 *
 * The reader is the only way to look at a live CD, and until now it had no
 * test at all. Two things it got wrong both end with "the disc looks fine
 * and half the files are missing":
 *
 *   - scan_dir() marked a directory scanned *before* reading it. Any error
 *     half-way (a scratched sector, a truncated download, a record that runs
 *     past the end of its sector) left the flag set, so every later lookup
 *     answered from the partial node table: `ls` exited 0 with fewer names,
 *     and `cat` on a file in the unread part said "no such file".
 *   - the node table simply stopped adding entries when it filled up (128
 *     nodes), with no error. A disc with more names than that - a normal
 *     install image - listed the first ones and looked complete.
 *   - a file bigger than one extent is stored as two or more records with
 *     the same name, all but the last flagged 0x80. Each record became its
 *     own node: `ls` printed the name twice, `lookup` answered with the
 *     first record only, and `cat` returned the first 4 GiB of the file and
 *     called it the whole file.
 *
 * The images below are built byte by byte in memory: a primary volume with a
 * two-sector root, a subdirectory, a file that crosses sectors, an empty
 * file, a file split over two extents, a directory whose only file has more
 * extents than the table holds, a torn multi-extent pair, a 0x80 with no
 * continuation at all, and a directory with more names than the node table;
 * a Joliet volume with spaces, mixed case, a name longer than the VFS allows
 * and a non-ASCII name; and a copy of the primary volume with one record
 * length corrupted. The device stub can fail a chosen sector once so the
 * retry path is checked against a real device error rather than a hand-set
 * flag.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iso9660.h"

#define IMG_SECTORS 4096u /* 2 MiB */
#define SECTOR      512u
#define LBA(x)      ((x) * 2048u)

static UINT8 img_a[IMG_SECTORS * SECTOR]; /* primary volume            */
static UINT8 img_b[IMG_SECTORS * SECTOR]; /* primary, one record corrupt */
static UINT8 img_j[IMG_SECTORS * SECTOR]; /* primary + Joliet          */
static UINT8 img_r[IMG_SECTORS * SECTOR]; /* primary + Rock Ridge      */
static UINT8 img_n[IMG_SECTORS * SECTOR]; /* "NM" entries, no "SP"     */
static UINT8 *cur_img = img_a;
static UINT32 fail_lba = 0xFFFFFFFFu;

static iso9660_fs_t fs_primary;
static iso9660_fs_t fs_corrupt;
static iso9660_fs_t fs_joliet;
static iso9660_fs_t fs_rr;
static iso9660_fs_t fs_nosp;

static UINT32 checks, failures;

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

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > IMG_SECTORS) {
    return -1;
  }
  if (fail_lba != 0xFFFFFFFFu && sector <= fail_lba &&
      fail_lba < sector + count) {
    return -1;
  }
  memcpy(buf, cur_img + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

/* ---- image builder ---------------------------------------------------- */

static void put16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static void put32le(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static void put32be(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)((v >> 24) & 0xFFu);
  p[1] = (UINT8)((v >> 16) & 0xFFu);
  p[2] = (UINT8)((v >> 8) & 0xFFu);
  p[3] = (UINT8)(v & 0xFFu);
}

/* One directory record. Both-endian numbers, 7-byte date, name at 33. */
static UINT32 rec_build(UINT8 *dst, UINT32 lba, UINT32 size, UINT8 flags,
                        const UINT8 *name, UINT32 nlen) {
  UINT32 len = 33u + nlen;

  if ((len & 1u) != 0u) {
    len++;
  }
  memset(dst, 0, len);
  dst[0] = (UINT8)len;
  dst[1] = 0;
  put32le(dst + 2, lba);
  put32be(dst + 6, lba);
  put32le(dst + 10, size);
  put32be(dst + 14, size);
  memset(dst + 18, 0x70, 7);
  dst[25] = flags;
  put16(dst + 28, 1);
  dst[30] = 0;
  dst[31] = 1;
  dst[32] = (UINT8)nlen;
  memcpy(dst + 33, name, nlen);
  return len;
}

static UINT32 rec_ascii(UINT8 *dst, const char *name, UINT32 lba, UINT32 size,
                        UINT8 flags) {
  return rec_build(dst, lba, size, flags, (const UINT8 *)name,
                   (UINT32)strlen(name));
}

/* UCS-2BE name text, as Joliet stores it. */
static UINT32 ucs2(UINT8 *dst, const char *ascii) {
  UINT32 i;

  for (i = 0; ascii[i] != '\0'; i++) {
    dst[i * 2u] = 0;
    dst[i * 2u + 1u] = (UINT8)ascii[i];
  }
  return i * 2u;
}

/* A directory record name for Joliet: the tail of the VFS name plus ".txt"
 * from the argument, so callers keep mixing ASCII and UCS-2 as they like. */
static UINT32 rec_ucs2(UINT8 *dst, const char *name, UINT32 lba, UINT32 size,
                       UINT8 flags) {
  UINT8 buf[256];
  UINT32 n = ucs2(buf, name);

  return rec_build(dst, lba, size, flags, buf, n);
}

static UINT8 *sector_ptr(UINT8 *img, UINT32 lba) {
  return img + (size_t)lba * 2048u;
}

static void vol_descriptor(UINT8 *img, UINT32 lba, UINT8 type, UINT32 root_lba,
                           UINT32 root_size, const char *escape) {
  UINT8 *s = sector_ptr(img, lba);
  UINT8  name = 0x00u;

  memset(s, 0, 2048);
  s[0] = type;
  memcpy(s + 1, "CD001", 5);
  s[6] = 1;
  memset(s + 8, ' ', 32);
  memset(s + 40, ' ', 32);
  memset(s + 80, ' ', 128);
  memset(s + 190, ' ', 128);
  /* Volume Space Size (80/84) and Logical Block Size (128/130), both-endian.
   * The reader checks both now, and a real mastering tool writes them instead
   * of leaving the fields as the space fill above. */
  {
    UINT32 vol = (IMG_SECTORS * SECTOR) / 2048u;
    UINT32 k;

    for (k = 0u; k < 4u; k++) {
      s[80u + k] = (UINT8)(vol >> (8u * k));
      s[84u + k] = (UINT8)(vol >> (8u * (3u - k)));
    }
  }
  s[128] = 0x00u; /* 2048 little-endian */
  s[129] = 0x08u;
  s[130] = 0x08u; /* 2048 big-endian */
  s[131] = 0x00u;
  if (escape != NULL) {
    memcpy(s + 88, escape, 3);
  }
  rec_build(s + 156, root_lba, root_size, 0x02u, &name, 1);
}

/* Fill a directory extent with the records of one sector's worth of names;
 * records never cross a sector boundary, the rest of the sector is padding. */
static void dir_add(UINT8 *img, UINT32 *lba, UINT32 *off, const char *name,
                    UINT32 extent, UINT32 size, UINT8 flags, int joliet) {
  UINT8  tmp[280];
  UINT32 len;
  UINT8 *s;

  if (*off + 280u > 2048u) {
    /* next sector: records may not straddle one */
    (*lba)++;
    *off = 0;
  }
  s = sector_ptr(img, *lba);
  len = joliet ? rec_ucs2(tmp, name, extent, size, flags)
               : rec_ascii(tmp, name, extent, size, flags);
  memcpy(s + *off, tmp, len);
  *off += len;
}

/* The primary volume. Every directory rebuilt from a zeroed image. */
static void build_primary(UINT8 *img, int with_joliet) {
  UINT32 off;
  UINT8 *s;
  UINT32 i;

  memset(img, 0, (size_t)IMG_SECTORS * SECTOR);
  vol_descriptor(img, 16, 1, 20, 4096, NULL);
  if (with_joliet) {
    vol_descriptor(img, 17, 2, 40, 2048, "%/E");
    vol_descriptor(img, 18, 255, 0, 0, NULL);
  } else {
    vol_descriptor(img, 17, 255, 0, 0, NULL);
  }

  /* root: two sectors, the second one starts after the padding of the first */
  s = sector_ptr(img, 20);
  off = 0;
  off += rec_build(s + off, 20, 4096, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 20, 4096, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 rlba = 20;

    dir_add(img, &rlba, &off, "A.TXT;1", 30, 5000, 0x00, 0);
  }
  off = 0;
  {
    UINT32 rlba = 21;

    dir_add(img, &rlba, &off, "SUB;1", 24, 2048, 0x02, 0);
    dir_add(img, &rlba, &off, "EMPTY;1", 0, 0, 0x00, 0);
    dir_add(img, &rlba, &off, "MANY;1", 60, 10240, 0x02, 0);
    dir_add(img, &rlba, &off, "README.;1", 0, 0, 0x00, 0);
    dir_add(img, &rlba, &off, "BIG.BIN;1", 100, 3000, 0x80, 0);
    dir_add(img, &rlba, &off, "BIG.BIN;1", 120, 1000, 0x00, 0);
    dir_add(img, &rlba, &off, "SPLIT;1", 70, 2048, 0x02, 0);
    dir_add(img, &rlba, &off, "TORN;1", 72, 2048, 0x02, 0);
    dir_add(img, &rlba, &off, "TAIL;1", 74, 2048, 0x02, 0);
  }

  /* SUB: one file */
  s = sector_ptr(img, 24);
  off = 0;
  off += rec_build(s + off, 24, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 24, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 slba = 24;

    dir_add(img, &slba, &off, "C.DAT;1", 34, 5, 0x00, 0);
  }

  /* MANY: more names than the node table holds (five sectors) */
  off = 0;
  {
    UINT32 mlba = 60;

    for (i = 0; i < 200u; i++) {
      char name[16];

      snprintf(name, sizeof(name), "F%03u.TXT;1", (unsigned)i);
      dir_add(img, &mlba, &off, name, 0, 0, 0x00, 0);
    }
  }

  /* SPLIT: one file, five extents - one more than the extent table holds */
  s = sector_ptr(img, 70);
  off = 0;
  off += rec_build(s + off, 70, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 70, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 slba = 70;

    for (i = 0; i < 5u; i++) {
      dir_add(img, &slba, &off, "BIG5.BIN;1", 130u + i, 100,
              (UINT8)(i == 4u ? 0x00u : 0x80u), 0);
    }
  }

  /* TORN: the 0x80 record is followed by a different name */
  s = sector_ptr(img, 72);
  off = 0;
  off += rec_build(s + off, 72, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 72, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 tlba = 72;

    dir_add(img, &tlba, &off, "TORN.BIN;1", 140, 200, 0x80, 0);
    dir_add(img, &tlba, &off, "OTHER.BIN;1", 142, 100, 0x00, 0);
  }

  /* TAIL: 0x80 on the last record of the directory, nothing follows */
  s = sector_ptr(img, 74);
  off = 0;
  off += rec_build(s + off, 74, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 74, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 llba = 74;

    dir_add(img, &llba, &off, "TAIL.BIN;1", 144, 100, 0x80, 0);
  }

  for (i = 0; i < 5000u; i++) {
    sector_ptr(img, 30)[i] = (UINT8)((i * 7u + 3u) & 0xFFu);
  }
  /* BIG.BIN: offsets 0..2999 in one extent, 3000..3999 in another; the
   * pattern is a function of the offset in the file, so reading an extent
   * at the wrong place in the stream shows up immediately */
  for (i = 0; i < 4000u; i++) {
    UINT32 at = (i < 3000u) ? 100u : 120u;
    UINT32 rel = (i < 3000u) ? i : (i - 3000u);

    sector_ptr(img, at)[rel] = (UINT8)((i * 11u + 5u) & 0xFFu);
  }
  memcpy(sector_ptr(img, 34), "HELLO", 5);
}

/* One more file record in the Joliet root, built from raw UCS-2BE bytes. */
static void joliet_add_raw(UINT8 *img, UINT32 *off, const UINT8 *raw,
                           UINT32 n) {
  UINT8  tmp[280];
  UINT32 len = rec_build(tmp, 0, 0, 0x00, raw, n);

  memcpy(sector_ptr(img, 40) + *off, tmp, len);
  *off += len;
}

/* The Joliet volume: spaces, mixed case, an over-long name, a non-ASCII one. */
static void build_joliet(UINT8 *img) {
  UINT32 off;
  UINT8 *s;
  char   longname[80];
  UINT32 i;

  build_primary(img, 1);

  s = sector_ptr(img, 40);
  off = 0;
  off += rec_build(s + off, 40, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 40, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 jlba = 40;

    dir_add(img, &jlba, &off, "Hello World.txt", 50, 12, 0x00, 1);
    dir_add(img, &jlba, &off, "Sub Dir", 44, 2048, 0x02, 1);
    for (i = 0; i < 66u; i++) {
      longname[i] = 'L';
    }
    longname[66] = '\0';
    dir_add(img, &jlba, &off, longname, 0, 0, 0x00, 1);
  }
  {
    /* U+4E2D U+6587 then an ASCII tail: must list as UTF-8 "中文.txt" */
    UINT8 raw[2 * 8];
    UINT32 n = 0;

    raw[n++] = 0x4E; raw[n++] = 0x2D;
    raw[n++] = 0x65; raw[n++] = 0x87;
    raw[n++] = 0x00; raw[n++] = '.';
    raw[n++] = 0x00; raw[n++] = 't';
    raw[n++] = 0x00; raw[n++] = 'x';
    raw[n++] = 0x00; raw[n++] = 't';
    joliet_add_raw(img, &off, raw, n);
  }
  {
    /* U+1F600 as a surrogate pair (D83D DE00): a four-byte UTF-8 name */
    UINT8 raw[2 * 8];
    UINT32 n = 0;

    raw[n++] = 0xD8; raw[n++] = 0x3D;
    raw[n++] = 0xDE; raw[n++] = 0x00;
    raw[n++] = 0x00; raw[n++] = '.';
    raw[n++] = 0x00; raw[n++] = 't';
    raw[n++] = 0x00; raw[n++] = 'x';
    raw[n++] = 0x00; raw[n++] = 't';
    joliet_add_raw(img, &off, raw, n);
  }
  {
    /* 30 x U+4E2D = 90 UTF-8 bytes: too long for one VFS name, and the cut
     * must land between code points, never inside one */
    UINT8 raw[2 * 32];
    UINT32 n = 0;
    UINT32 i;

    for (i = 0; i < 30u; i++) {
      raw[n++] = 0x4E; raw[n++] = 0x2D;
    }
    joliet_add_raw(img, &off, raw, n);
  }

  s = sector_ptr(img, 44);
  off = 0;
  off += rec_build(s + off, 44, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 44, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  {
    UINT32 dlba = 44;

    dir_add(img, &dlba, &off, "Inner.txt", 0, 0, 0x00, 1);
  }

  memcpy(sector_ptr(img, 50), "JOLIET-12345", 12);
}

/* ---- Rock Ridge (SUSP) fixtures --------------------------------------- */

/* "NM" with a flags byte in front of the name text. */
static UINT32 rr_nm(UINT8 *dst, UINT8 flags, const char *text) {
  UINT32 n = (UINT32)strlen(text);

  dst[0] = (UINT8)(5u + n);
  dst[1] = 1;
  dst[2] = 'N';
  dst[3] = 'M';
  dst[4] = flags;
  memcpy(dst + 5, text, n);
  return 5u + n;
}

/* "CE": where the rest of the name lives - continuation block, offset in it,
 * and how many bytes of it belong to this record. */
static UINT32 rr_ce(UINT8 *dst, UINT32 lba, UINT32 off, UINT32 len) {
  dst[0] = 28;
  dst[1] = 1;
  dst[2] = 'C';
  dst[3] = 'E';
  put32le(dst + 4, lba);
  put32be(dst + 8, lba);
  put32le(dst + 12, off);
  put32be(dst + 16, off);
  put32le(dst + 20, len);
  put32be(dst + 24, len);
  return 28u;
}

/* A directory record with a System Use Area appended (the record may now be
 * longer than the bare 33 + name form, which is what the reader has to skip
 * past to find the entries). */
static UINT32 rec_sua(UINT8 *dst, UINT32 lba, UINT32 size, UINT8 flags,
                      const UINT8 *name, UINT32 nlen, const UINT8 *sua,
                      UINT32 sualen) {
  UINT32 len = rec_build(dst, lba, size, flags, name, nlen);

  memcpy(dst + len, sua, sualen);
  len += sualen;
  dst[0] = (UINT8)len;
  return len;
}

static UINT32 rec_ascii_sua(UINT8 *dst, const char *name, UINT32 lba,
                            UINT32 size, UINT8 flags, const UINT8 *sua,
                            UINT32 sualen) {
  return rec_sua(dst, lba, size, flags, (const UINT8 *)name,
                 (UINT32)strlen(name), sua, sualen);
}

/* Primary descriptor whose root record carries the SUSP "SP" entry. */
static void vol_descriptor_rr(UINT8 *img, UINT32 lba, UINT32 root_lba,
                              UINT32 root_size, int declare) {
  UINT8 *s = sector_ptr(img, lba);
  UINT8  name = 0x00u;
  UINT8  sp[8];
  UINT32 n = 0;

  memset(s, 0, 2048);
  s[0] = 1;
  memcpy(s + 1, "CD001", 5);
  s[6] = 1;
  memset(s + 8, ' ', 32);
  memset(s + 40, ' ', 32);
  memset(s + 80, ' ', 128);
  memset(s + 190, ' ', 128);
  /* Volume Space Size and Logical Block Size, as vol_descriptor() writes them:
   * the reader rejects a block size it cannot address. */
  {
    UINT32 vol = (IMG_SECTORS * SECTOR) / 2048u;
    UINT32 k;

    for (k = 0u; k < 4u; k++) {
      s[80u + k] = (UINT8)(vol >> (8u * k));
      s[84u + k] = (UINT8)(vol >> (8u * (3u - k)));
    }
  }
  s[128] = 0x00u; /* 2048 little-endian */
  s[129] = 0x08u;
  s[130] = 0x08u; /* 2048 big-endian */
  s[131] = 0x00u;
  if (declare) {
    sp[0] = 7;
    sp[1] = 1;
    sp[2] = 'S';
    sp[3] = 'P';
    sp[4] = 0xBE;
    sp[5] = 0xEF;
    sp[6] = 0;
    n = 7;
  }
  rec_sua(s + 156, root_lba, root_size, 0x02u, &name, 1, sp, n);
}

/* The Rock Ridge volume: names the ISO identifiers cannot carry, a directory,
 * a name in two "NM" pieces, a plain record, a damaged System Use Area, and an
 * "NM" that says "continued" with no continuation. When `declare` is 0 the
 * same records are written without the "SP" entry. */
static void build_rr(UINT8 *img, int declare) {
  UINT8  tmp[280];
  UINT8  sua[256];
  UINT32 off;
  UINT32 len;
  UINT8 *s;

  memset(img, 0, (size_t)IMG_SECTORS * SECTOR);
  vol_descriptor_rr(img, 16, 20, 2048, declare);
  vol_descriptor(img, 17, 255, 0, 0, NULL);

  s = sector_ptr(img, 20);
  off = 0;
  off += rec_build(s + off, 20, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 20, 2048, 0x02u, (const UINT8 *)"\x01", 1);

  len = rr_nm(tmp, 0x00, "Read Me.txt");
  off += rec_ascii_sua(s + off, "READ_ME.TXT;1", 30, 10, 0x00, tmp, len);

  len = 0;
  len += rr_nm(tmp + len, 0x01, "Long ");
  len += rr_nm(tmp + len, 0x00, "Name With Spaces.txt");
  off += rec_ascii_sua(s + off, "LONG.TXT;1", 32, 6, 0x00, tmp, len);

  len = rr_nm(tmp, 0x00, "src");
  off += rec_ascii_sua(s + off, "SUB;1", 24, 2048, 0x02, tmp, len);

  len = rr_nm(tmp, 0x00, "Makefile");
  off += rec_ascii_sua(s + off, "NOEXT;1", 34, 3, 0x00, tmp, len);

  /* A System Use Area whose first entry length is 2: not an entry, and
   * nothing after it can be trusted. The record must still list by its ISO
   * identifier, not take the whole directory down. */
  memset(sua, 0, sizeof(sua));
  sua[0] = 2u;
  sua[2] = 'N';
  sua[3] = 'M';
  off += rec_ascii_sua(s + off, "BROKEN.TXT;1", 0, 0, 0x00, sua, 8u);

  /* "continued" with nothing following: the name is a prefix, not a name. */
  len = rr_nm(sua, 0x01, "Half");
  off += rec_ascii_sua(s + off, "HALF.TXT;1", 0, 0, 0x00, sua, len);

  /* No System Use Area at all: the ISO identifier stays, version removed. */
  off += rec_ascii(s + off, "PLAIN.TXT;1", 0, 0, 0x00);

  /* "NM" that names its record "." would shadow the directory on lookup. */
  len = rr_nm(tmp, 0x00, ".");
  off += rec_ascii_sua(s + off, "DOT.TXT;1", 0, 0, 0x00, tmp, len);

  /* An ordinary long name does not fit a directory record next to "PX"/"TF":
   * the disc splits it, the record keeps only the first piece and a "CE"
   * pointer, and the rest of the name lives in sector 36. */
  {
    UINT8 *c = sector_ptr(img, 36);
    UINT32 cl = 0;

    cl += rr_nm(c + cl, 0x01, "2026 ");
    cl += rr_nm(c + cl, 0x00, "final.pdf");
    len = 0;
    len += rr_nm(tmp + len, 0x01, "Quarterly report ");
    len += rr_ce(tmp + len, 36, 0, cl);
    off += rec_ascii_sua(s + off, "REPORT.TXT;1", 38, 4, 0x00, tmp, len);
  }

  /* A continuation that points at itself: the chain has to stop, and the
   * record keeps its identifier rather than half a name. */
  {
    UINT8 *c = sector_ptr(img, 37);
    UINT32 cl = 0;

    cl += rr_nm(c + cl, 0x01, "Loop ");
    cl += rr_ce(c + cl, 37, 0, 38); /* 10-byte "NM" + 28-byte "CE" */
    CHECK(cl == 38u);
    len = 0;
    len += rr_nm(tmp + len, 0x01, "Loop ");
    len += rr_ce(tmp + len, 37, 0, cl);
    off += rec_ascii_sua(s + off, "CELOOP.TXT;1", 0, 0, 0x00, tmp, len);
  }

  /* A continuation past the end of the medium: the read fails, the name
   * falls back to the identifier instead of taking the directory down. */
  len = 0;
  len += rr_nm(tmp + len, 0x01, "Gone ");
  len += rr_ce(tmp + len, 9999, 0, 38);
  off += rec_ascii_sua(s + off, "CEBAD.TXT;1", 0, 0, 0x00, tmp, len);

  /* SUB/src: one file with a Rock Ridge name */
  s = sector_ptr(img, 24);
  off = 0;
  off += rec_build(s + off, 24, 2048, 0x02u, (const UINT8 *)"\x00", 1);
  off += rec_build(s + off, 24, 2048, 0x02u, (const UINT8 *)"\x01", 1);
  len = rr_nm(tmp, 0x00, "main.c");
  off += rec_ascii_sua(s + off, "MAIN.C;1", 26, 7, 0x00, tmp, len);

  memcpy(sector_ptr(img, 30), "RR-README\n", 10);
  memcpy(sector_ptr(img, 32), "LONGER", 6);
  memcpy(sector_ptr(img, 34), "MK\n", 3);
  memcpy(sector_ptr(img, 38), "RPT\n", 4);
  memcpy(sector_ptr(img, 26), "#include", 7);
}

/* ---- listing helper --------------------------------------------------- */
typedef struct {
  char   name[16][64];
  UINT32 n;
  UINT32 total;
} ls_t;

static void ls_cb(void *arg, UINT32 ino, const char *name) {
  ls_t *c = (ls_t *)arg;

  (void)ino;
  if (c->total < 16u) {
    snprintf(c->name[c->total], sizeof(c->name[0]), "%s", name);
  }
  c->total++;
  c->n++;
}

static int list_dir(iso9660_fs_t *fs, UINT32 dir, ls_t *out) {
  memset(out, 0, sizeof(*out));
  return iso9660_readdir(fs, dir, ls_cb, out);
}

static int has_name(const ls_t *l, const char *name) {
  UINT32 i;

  for (i = 0; i < l->total && i < 16u; i++) {
    if (strcmp(l->name[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

int main(void) {
  blkdev_t dev;
  ls_t     ls;
  UINT8    buf[6000];
  UINT32   i;
  UINT32   ino_a, ino_sub, ino_sub2;
  UINT64   size;
  UINT16   mode;
  iso9660_fs_t fs_bad;

  build_primary(img_a, 0);
  build_joliet(img_j);
  build_rr(img_r, 1);
  build_rr(img_n, 0);
  memcpy(img_b, img_a, sizeof(img_b));

  memset(&dev, 0, sizeof(dev));
  dev.name = "isoimg";
  dev.block_size = 2048;
  dev.sector_count = IMG_SECTORS;
  dev.read = NULL; /* iso9660.c calls blkdev_read(), stubbed above */

  /* ---- mount + descriptor scan ------------------------------------- */
  cur_img = img_a;
  CHECK(iso9660_mount(&fs_primary, &dev) == 0);
  CHECK(fs_primary.joliet == 0u);
  CHECK(fs_primary.root_lba == 20u);
  CHECK(fs_primary.root_size == 4096u);
  CHECK(fs_primary.used_nodes == 2u);

  /* An unreadable sector must be reported, not turned into a short listing. */
  fail_lba = LBA(21) / SECTOR; /* first sector of the second root half */
  CHECK(list_dir(&fs_primary, ISO9660_ROOT_INO, &ls) == -1);
  CHECK(fs_primary.nodes[ISO9660_ROOT_INO].scanned == 0u);
  CHECK(fs_primary.used_nodes == 2u); /* nothing was left behind */
  fail_lba = 0xFFFFFFFFu;
  /* ... and the retry has to read the disc again, not answer from a cache */
  CHECK(list_dir(&fs_primary, ISO9660_ROOT_INO, &ls) == 0);
  CHECK(ls.total == 9u);
  CHECK(has_name(&ls, "A.TXT"));
  CHECK(has_name(&ls, "SUB"));
  CHECK(has_name(&ls, "EMPTY"));
  CHECK(has_name(&ls, "MANY"));
  CHECK(has_name(&ls, "BIG.BIN"));
  CHECK(!has_name(&ls, "A.TXT;1"));
  /* "README.;1" is how a disc stores a file with no extension: the version
   * suffix goes, and so does the dot that is left in front of it */
  CHECK(has_name(&ls, "README"));
  CHECK(!has_name(&ls, "README."));

  /* ---- files -------------------------------------------------------- */
  ino_a = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "A.TXT");
  CHECK(ino_a != 0u);
  CHECK(iso9660_stat(&fs_primary, ino_a, &size, &mode) == 0);
  CHECK(size == 5000u);
  CHECK(mode == VFS_MODE_FILE);

  memset(buf, 0, sizeof(buf));
  CHECK(iso9660_read(&fs_primary, ino_a, 0, buf, 5000) == 5000);
  for (i = 0; i < 5000u; i++) {
    if (buf[i] != (UINT8)((i * 7u + 3u) & 0xFFu)) {
      break;
    }
  }
  CHECK(i == 5000u);

  /* a read that starts inside one 512-byte sector and leaves the 2048-byte
   * extent sector, then one that starts near EOF */
  memset(buf, 0, sizeof(buf));
  CHECK(iso9660_read(&fs_primary, ino_a, 2040, buf, 100) == 100);
  for (i = 0; i < 100u; i++) {
    if (buf[i] != (UINT8)(((2040u + i) * 7u + 3u) & 0xFFu)) {
      break;
    }
  }
  CHECK(i == 100u);
  memset(buf, 0, sizeof(buf));
  CHECK(iso9660_read(&fs_primary, ino_a, 4990, buf, 100) == 10);
  CHECK(iso9660_read(&fs_primary, ino_a, 5000, buf, 100) == 0);

  ino_sub = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "EMPTY");
  CHECK(ino_sub != 0u);
  CHECK(iso9660_stat(&fs_primary, ino_sub, &size, &mode) == 0);
  CHECK(size == 0u);
  CHECK(iso9660_read(&fs_primary, ino_sub, 0, buf, 100) == 0);

  /* ---- a file split over several extents (record flag 0x80) ---------- */
  {
    UINT32 ino_big = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "BIG.BIN");
    UINT32 k;

    CHECK(ino_big != 0u);
    CHECK(iso9660_stat(&fs_primary, ino_big, &size, &mode) == 0);
    /* the size is the whole file, not the first extent's 3000 bytes */
    CHECK(size == 4000u);
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_primary, ino_big, 0, buf, 4000) == 4000);
    for (i = 0; i < 4000u; i++) {
      if (buf[i] != (UINT8)((i * 11u + 5u) & 0xFFu)) {
        break;
      }
    }
    CHECK(i == 4000u);
    /* a read that starts in the first extent and ends in the second */
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_primary, ino_big, 2900, buf, 300) == 300);
    for (i = 0; i < 300u; i++) {
      if (buf[i] != (UINT8)(((2900u + i) * 11u + 5u) & 0xFFu)) {
        break;
      }
    }
    CHECK(i == 300u);
    /* one that lives entirely in the second extent, and EOF */
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_primary, ino_big, 3500, buf, 600) == 500);
    CHECK(buf[0] == (UINT8)((3500u * 11u + 5u) & 0xFFu));
    CHECK(iso9660_read(&fs_primary, ino_big, 4000, buf, 10) == 0);
    /* two records, one name: the listing shows it once */
    {
      UINT32 seen = 0u;

      for (k = 0; k < ls.total && k < 16u; k++) {
        if (strcmp(ls.name[k], "BIG.BIN") == 0) {
          seen++;
        }
      }
      CHECK(seen == 1u);
    }
  }

  /* ---- subdirectory ------------------------------------------------- */
  ino_sub = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "SUB");
  CHECK(ino_sub != 0u);
  CHECK(iso9660_stat(&fs_primary, ino_sub, &size, &mode) == 0);
  CHECK(mode == VFS_MODE_DIR);
  CHECK(list_dir(&fs_primary, ino_sub, &ls) == 0);
  CHECK(ls.total == 1u);
  CHECK(has_name(&ls, "C.DAT"));
  {
    UINT32 ino_c = iso9660_lookup(&fs_primary, ino_sub, "C.DAT");

    CHECK(ino_c != 0u);
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_primary, ino_c, 0, buf, 16) == 5);
    CHECK(memcmp(buf, "HELLO", 5) == 0);
  }
  /* a second lookup answers from the same node; the table must not grow */
  {
    UINT32 before = fs_primary.used_nodes;

    ino_sub2 = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "SUB");
    CHECK(ino_sub2 == ino_sub);
    CHECK(fs_primary.used_nodes == before);
  }
  CHECK(iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "NOPE") == 0u);

  /* ---- a directory bigger than the node table ----------------------- */
  {
    UINT32 ino_many = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "MANY");
    UINT32 before;

    CHECK(ino_many != 0u);
    before = fs_primary.used_nodes;
    CHECK(list_dir(&fs_primary, ino_many, &ls) == -1);
    CHECK(fs_primary.used_nodes == before);
    CHECK(fs_primary.nodes[ino_many].scanned == 0u);
    /* the rest of the volume still works after the refusal */
    CHECK(list_dir(&fs_primary, ISO9660_ROOT_INO, &ls) == 0);
    CHECK(ls.total == 9u);
  }

  /* ---- broken multi-extent chains ------------------------------------ */
  {
    /* five extents, the table holds four: refusing is the only answer that
     * does not hand back a file with a chunk missing */
    UINT32 ino_sp = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "SPLIT");
    UINT32 before;

    CHECK(ino_sp != 0u);
    before = fs_primary.used_nodes;
    CHECK(list_dir(&fs_primary, ino_sp, &ls) == -1);
    CHECK(fs_primary.used_nodes == before);
    CHECK(fs_primary.nodes[ino_sp].scanned == 0u);
  }
  {
    /* a 0x80 record followed by a different name: the pair was torn */
    UINT32 ino_t = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "TORN");
    UINT32 before;

    CHECK(ino_t != 0u);
    before = fs_primary.used_nodes;
    CHECK(list_dir(&fs_primary, ino_t, &ls) == -1);
    CHECK(fs_primary.used_nodes == before);
  }
  {
    /* 0x80 on the last record of the directory, with no continuation */
    UINT32 ino_tl = iso9660_lookup(&fs_primary, ISO9660_ROOT_INO, "TAIL");
    UINT32 before;

    CHECK(ino_tl != 0u);
    before = fs_primary.used_nodes;
    CHECK(list_dir(&fs_primary, ino_tl, &ls) == -1);
    CHECK(fs_primary.used_nodes == before);
  }

  /* ---- a record whose length runs past its sector -------------------- */
  cur_img = img_b;
  /* second record of the root's first sector (the "." record is 34 bytes) */
  sector_ptr(img_b, 20)[34] = 5u;
  CHECK(iso9660_mount(&fs_corrupt, &dev) == 0);
  CHECK(list_dir(&fs_corrupt, ISO9660_ROOT_INO, &ls) == -1);
  CHECK(fs_corrupt.used_nodes == 2u);
  /* repairing the image makes the same mount read it, i.e. the failure was
   * not cached */
  sector_ptr(img_b, 20)[34] = 34u; /* ".." record: 33 + one name byte */
  CHECK(list_dir(&fs_corrupt, ISO9660_ROOT_INO, &ls) == 0);
  CHECK(ls.total == 9u);

  /* ---- a device whose block is one 512-byte sector ------------------- */
  {
    blkdev_t small;

    memset(&small, 0, sizeof(small));
    small.block_size = 512;
    small.sector_count = IMG_SECTORS;
    cur_img = img_a;
    CHECK(iso9660_mount(&fs_bad, &small) == 0);
    CHECK(fs_bad.spb == 1u);
    {
      UINT32 ino = iso9660_lookup(&fs_bad, ISO9660_ROOT_INO, "A.TXT");

      CHECK(ino != 0u);
      memset(buf, 0, sizeof(buf));
      CHECK(iso9660_read(&fs_bad, ino, 0, buf, 5000) == 5000);
      for (i = 0; i < 5000u; i++) {
        if (buf[i] != (UINT8)((i * 7u + 3u) & 0xFFu)) {
          break;
        }
      }
      CHECK(i == 5000u);
    }
  }

  /* ---- Joliet ------------------------------------------------------- */
  cur_img = img_j;
  CHECK(iso9660_mount(&fs_joliet, &dev) == 0);
  CHECK(fs_joliet.joliet == 1u);
  CHECK(fs_joliet.root_lba == 40u);
  CHECK(list_dir(&fs_joliet, ISO9660_ROOT_INO, &ls) == 0);
  CHECK(ls.total == 6u);
  CHECK(has_name(&ls, "Hello World.txt"));
  CHECK(has_name(&ls, "Sub Dir"));
  /* Joliet UCS-2BE used to decode to "??.txt": the name could not be typed
   * and a lookup for the real name missed the file. Both directions of the
   * UTF-8 round trip are checked here (the literal is 中文.txt). */
  CHECK(has_name(&ls, "\xE4\xB8\xAD\xE6\x96\x87.txt"));
  CHECK(iso9660_lookup(&fs_joliet, ISO9660_ROOT_INO,
                       "\xE4\xB8\xAD\xE6\x96\x87.txt") != 0u);
  CHECK(has_name(&ls, "\xF0\x9F\x98\x80.txt")); /* U+1F600 via a surrogate pair */
  CHECK(iso9660_lookup(&fs_joliet, ISO9660_ROOT_INO,
                       "\xF0\x9F\x98\x80.txt") != 0u);
  {
    /* 30 x U+4E2D is 90 bytes: truncate to whole code points, so 18 chars
     * (54 bytes) and every third byte starts a new sequence */
    UINT32 k;
    UINT32 hit = 0u;

    for (k = 0; k < ls.total && k < 16u; k++) {
      if ((UINT8)ls.name[k][0] == 0xE4u && (UINT8)ls.name[k][1] == 0xB8u &&
          (UINT8)ls.name[k][2] == 0xADu && (UINT8)ls.name[k][3] == 0xE4u) {
        UINTN m;

        hit = 1u;
        CHECK(strlen(ls.name[k]) == 54u);
        for (m = 0; m < 54u; m += 3u) {
          CHECK((UINT8)ls.name[k][m] == 0xE4u);
          CHECK((UINT8)ls.name[k][m + 1u] == 0xB8u);
          CHECK((UINT8)ls.name[k][m + 2u] == 0xADu);
        }
        CHECK(iso9660_lookup(&fs_joliet, ISO9660_ROOT_INO, ls.name[k]) != 0u);
      }
    }
    CHECK(hit == 1u);
  }
  {
    UINT32 ino_h = iso9660_lookup(&fs_joliet, ISO9660_ROOT_INO,
                                  "Hello World.txt");

    CHECK(ino_h != 0u);
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_joliet, ino_h, 0, buf, 64) == 12);
    CHECK(memcmp(buf, "JOLIET-12345", 12) == 0);
  }
  {
    UINT32 ino_d = iso9660_lookup(&fs_joliet, ISO9660_ROOT_INO, "Sub Dir");

    CHECK(ino_d != 0u);
    CHECK(list_dir(&fs_joliet, ino_d, &ls) == 0);
    CHECK(ls.total == 1u);
    CHECK(has_name(&ls, "Inner.txt"));
  }
  {
    /* a name longer than VFS_NAME_MAX is truncated, never overflowed, and
     * the truncated name is what lookup answers to */
    UINT32 found = 0u;
    UINT32 k;

    CHECK(list_dir(&fs_joliet, ISO9660_ROOT_INO, &ls) == 0);
    for (k = 0; k < ls.total && k < 16u; k++) {
      if (strlen(ls.name[k]) > 0u && ls.name[k][0] == 'L') {
        found = 1u;
        CHECK(strlen(ls.name[k]) <= VFS_NAME_MAX);
        CHECK(iso9660_lookup(&fs_joliet, ISO9660_ROOT_INO, ls.name[k]) != 0u);
      }
    }
    CHECK(found == 1u);
  }

  /* ---- Rock Ridge names (SUSP "NM") ---------------------------------- */
  cur_img = img_r;
  CHECK(iso9660_mount(&fs_rr, &dev) == 0);
  CHECK(fs_rr.joliet == 0u);
  CHECK(fs_rr.rr == 1u); /* root record declares "SP" */
  CHECK(list_dir(&fs_rr, ISO9660_ROOT_INO, &ls) == 0);
  CHECK(ls.total == 11u);
  CHECK(has_name(&ls, "Read Me.txt"));
  CHECK(!has_name(&ls, "READ_ME.TXT"));
  /* two "NM" entries, the first flagged "continued" */
  CHECK(has_name(&ls, "Long Name With Spaces.txt"));
  CHECK(has_name(&ls, "src"));
  CHECK(has_name(&ls, "Makefile"));
  /* the name continues in a "CE" area: the pieces before and inside it are
   * one name, not the 8.3 identifier the disc also carries */
  CHECK(has_name(&ls, "Quarterly report 2026 final.pdf"));
  CHECK(!has_name(&ls, "REPORT.TXT"));
  /* a "CE" chain that loops, and one that points past the medium: both keep
   * the identifier instead of half a name */
  CHECK(has_name(&ls, "CELOOP.TXT"));
  CHECK(has_name(&ls, "CEBAD.TXT"));
  /* no System Use Area: the ISO identifier, version suffix removed */
  CHECK(has_name(&ls, "PLAIN.TXT"));
  /* a damaged entry must cost that one name, not the directory */
  CHECK(has_name(&ls, "BROKEN.TXT"));
  /* "continued" with nothing after it is a prefix, not a name */
  CHECK(has_name(&ls, "HALF.TXT"));
  CHECK(!has_name(&ls, "Half"));
  /* a record whose "NM" is "." keeps its identifier instead */
  CHECK(has_name(&ls, "DOT.TXT"));
  {
    UINT32 ino_r = iso9660_lookup(&fs_rr, ISO9660_ROOT_INO, "Read Me.txt");

    CHECK(ino_r != 0u);
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_rr, ino_r, 0, buf, 64) == 10);
    CHECK(memcmp(buf, "RR-README\n", 10) == 0);
    /* the 8.3 identifier is not the file's name any more */
    CHECK(iso9660_lookup(&fs_rr, ISO9660_ROOT_INO, "READ_ME.TXT") == 0u);
  }
  {
    UINT32 ino_s = iso9660_lookup(&fs_rr, ISO9660_ROOT_INO, "src");

    CHECK(ino_s != 0u);
    CHECK(iso9660_stat(&fs_rr, ino_s, &size, &mode) == 0);
    CHECK(mode == VFS_MODE_DIR);
    CHECK(list_dir(&fs_rr, ino_s, &ls) == 0);
    CHECK(ls.total == 1u);
    CHECK(has_name(&ls, "main.c"));
    {
      UINT32 ino_m = iso9660_lookup(&fs_rr, ino_s, "main.c");

      CHECK(ino_m != 0u);
      memset(buf, 0, sizeof(buf));
      CHECK(iso9660_read(&fs_rr, ino_m, 0, buf, 16) == 7);
      CHECK(memcmp(buf, "#include", 7) == 0);
    }
  }
  {
    UINT32 ino_n = iso9660_lookup(&fs_rr, ISO9660_ROOT_INO, "Makefile");

    CHECK(ino_n != 0u);
    memset(buf, 0, sizeof(buf));
    CHECK(iso9660_read(&fs_rr, ino_n, 0, buf, 8) == 3);
    CHECK(memcmp(buf, "MK\n", 3) == 0);
  }
  /* The same records without "SP": an "NM" in the area is then just bytes,
   * and the ISO identifiers are what the volume lists. */
  cur_img = img_n;
  CHECK(iso9660_mount(&fs_nosp, &dev) == 0);
  CHECK(fs_nosp.rr == 0u);
  CHECK(list_dir(&fs_nosp, ISO9660_ROOT_INO, &ls) == 0);
  CHECK(ls.total == 11u);
  CHECK(has_name(&ls, "READ_ME.TXT"));
  CHECK(!has_name(&ls, "Read Me.txt"));
  CHECK(iso9660_lookup(&fs_nosp, ISO9660_ROOT_INO, "READ_ME.TXT") != 0u);
  CHECK(iso9660_lookup(&fs_nosp, ISO9660_ROOT_INO, "Read Me.txt") == 0u);

  /* ---- a device whose block is not a power of two ------------------- */
  {
    blkdev_t odd;

    memset(&odd, 0, sizeof(odd));
    odd.block_size = 1536; /* three 512-byte sectors per block */
    odd.sector_count = IMG_SECTORS;
    CHECK(iso9660_mount(&fs_bad, &odd) == -1);
  }

  printf("[ISO9660-TEST] %u checks, %u failures\n", (unsigned)checks,
         (unsigned)failures);
  return failures == 0u ? 0 : 1;
}
