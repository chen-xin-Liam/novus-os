/* Host-side check for NTFS directory index geometry.
 *
 * An NTFS directory keeps its names in "index records". The root of the
 * tree lives in the resident $INDEX_ROOT attribute; once the names no longer
 * fit, they move into 4 KiB (or larger) records reached through
 * $INDEX_ALLOCATION, and $BITMAP marks which records are in use.
 *
 * The driver walked that allocation one *cluster* at a time and treated each
 * cluster as exactly one record. That is only true when the cluster size is
 * the index record size, which is the geometry our own formatter writes - so
 * the bug never showed on a Novus-made volume, and every foreign volume with
 * another geometry lost names:
 *
 *   - 64 KiB clusters (Windows allows them): sixteen 4 KiB records share one
 *     cluster, and `ls` printed the names of the first one and stopped;
 *   - 512 B - 2 KiB clusters: a record spans several clusters, was read
 *     half-way and its update-sequence fixup ran over the wrong length, so
 *     names past the first sector came back as garbage;
 *   - the write path counted clusters too, so a sixteen-record directory
 *     looked like a single-record one and an insert rewrote record 0 while
 *     the separators in $INDEX_ROOT still pointed at the old names;
 *   - a record whose fixup did not match (a torn write) was parsed anyway;
 *     the walk then reported success with whatever it happened to decode,
 *     and `ls` silently lost the rest of the directory.
 *
 * Each case below is a directory record built byte by byte on a volume from
 * the driver's own formatter, so there is no fixture to drift: $INDEX_ROOT
 * states the record size, $INDEX_ALLOCATION holds the records at the VCNs
 * $BITMAP marks, exactly as NTFS lays them out.
 *
 * The test also pins the write side: a directory whose index needs more than
 * one record must refuse the insert instead of half-updating the tree.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 8192u /* 4 MiB */
#define SECTOR        512u

static UINT8     image[TOTAL_SECTORS * SECTOR];
static ntfs_fs_t fs;
static UINT32    checks, failures;

/* Non-ideal device: let this many writes through, then fail one and stop.
 * A real disk can drop a sector it already acknowledged, so the driver has to
 * leave the directory consistent when the index write never lands. */
static UINT32 fail_after_writes = 0xFFFFFFFFu;
/* Same for reads: a sector that fails to come back after the write landed. */
static UINT32 fail_after_reads = 0xFFFFFFFFu;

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
  if (fail_after_reads == 0u) {
    fail_after_reads = 0xFFFFFFFFu; /* fail once */
    return -1;
  }
  if (fail_after_reads != 0xFFFFFFFFu) {
    fail_after_reads--;
  }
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
  if (fail_after_writes == 0u) {
    fail_after_writes = 0xFFFFFFFFu; /* fail once */
    return -1;
  }
  if (fail_after_writes != 0xFFFFFFFFu) {
    fail_after_writes--;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* ---- little helpers --------------------------------------------------- */

static void put16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

typedef struct {
  char  names[64][NTFS_NAME_UTF8_MAX];
  UINT32 n;
} ls_ctx_t;

static void ls_cb(void *arg, UINT32 ino, const char *name) {
  ls_ctx_t *c = (ls_ctx_t *)arg;
  (void)ino;
  if (c->n < 64u) {
    snprintf(c->names[c->n], NTFS_NAME_UTF8_MAX, "%s", name);
    c->n++;
  }
}

static int ls_has(const ls_ctx_t *c, const char *want) {
  UINT32 i;
  for (i = 0u; i < c->n; i++) {
    if (strcmp(c->names[i], want) == 0) {
      return 1;
    }
  }
  return 0;
}

static void ls_reset(ls_ctx_t *c) { memset(c, 0, sizeof(*c)); }

/* ---- on-disk pieces --------------------------------------------------- */

/* One index entry: FILE_NAME key with an ASCII name. */
static UINT32 put_entry(UINT8 *b, UINT32 at, const char *name, UINT32 rec,
                        int is_dir) {
  UINT32 n = (UINT32)strlen(name);
  UINT32 elen = (0x10u + 0x42u + n * 2u + 7u) & ~7u;
  UINT32 i;

  memset(b + at, 0, elen);
  /* MFT reference: record number in the low six bytes, sequence 1. */
  b[at + 0] = (UINT8)(rec & 0xFFu);
  b[at + 1] = (UINT8)((rec >> 8) & 0xFFu);
  b[at + 2] = (UINT8)((rec >> 16) & 0xFFu);
  b[at + 6] = 1u;
  put16(b + at + 8, elen);
  put16(b + at + 10, 0x42u + n * 2u);
  put16(b + at + 12, 0u);
  /* key = FILE_NAME value, starting at +0x10 */
  b[at + 0x10 + 0x38] = is_dir ? 0x10u : 0x20u;
  b[at + 0x10 + 0x40] = (UINT8)n;
  b[at + 0x10 + 0x41] = 1u;
  for (i = 0u; i < n; i++) {
    b[at + 0x10 + 0x42 + i * 2u] = (UINT8)name[i];
    b[at + 0x10 + 0x42 + i * 2u + 1u] = 0u;
  }
  return elen;
}

static UINT32 put_last(UINT8 *b, UINT32 at) {
  memset(b + at, 0, 0x10u);
  put16(b + at + 8, 0x10u);
  put16(b + at + 12, NTFS_IDX_LAST);
  return 0x10u;
}

/* Fill an INDX record: header, USA, entries starting at `first_entry`. */
static void indx_record(UINT8 *b, UINT32 rsize, UINT32 vcn, UINT32 first_entry,
                        const char *const *names, UINT32 n) {
  UINT32 at = first_entry;
  UINT32 i;

  memset(b, 0, rsize);
  memcpy(b, "INDX", 4);
  put16(b + 4, 0x28u);
  put16(b + 6, rsize / SECTOR + 1u);
  b[0x08] = 0x10u; /* LSN, unused */
  b[0x10] = (UINT8)vcn;
  b[0x11] = (UINT8)(vcn >> 8);
  b[0x12] = (UINT8)(vcn >> 16);
  b[0x13] = (UINT8)(vcn >> 24);
  /* INDEX_HEADER at 0x18. */
  put32(b + 0x18, first_entry - 0x18u); /* entries offset, from the header */
  put32(b + 0x1C, 0x38u);               /* allocated: header + USA */
  b[0x24] = 0u;                         /* no child of its own */
  for (i = 0u; i < n; i++) {
    at += put_entry(b, at, names[i], 1000u + i, 0u);
  }
  at += put_last(b, at);
  /* INDEX_HEADER: IndexLength and AllocatedSize, both relative to the first
   * entry. Getting IndexLength wrong here is what the first draft of this
   * test did, and the driver then correctly listed one name per record. */
  put32(b + 0x1C, at - first_entry);
  put32(b + 0x20, rsize - first_entry);
}

/* Apply the NTFS update-sequence array to a freshly built record. */
static void indx_encode(UINT8 *b, UINT32 rsize) {
  UINT32 uo = 0x28u;
  UINT32 uc = rsize / SECTOR + 1u;
  UINT32 i;

  put16(b + 4, uo);
  put16(b + 6, uc);
  put16(b + uo, 1u); /* sequence number */
  for (i = 1u; i < uc; i++) {
    UINT32 at = i * SECTOR;
    b[uo + 2u * i] = b[at - 2u];
    b[uo + 2u * i + 1u] = b[at - 1u];
    b[at - 2u] = 1u;
    b[at - 1u] = 0u;
  }
}

static UINT32 attr_resident(UINT8 *rec, UINT32 off, UINT32 type, UINT16 id,
                            const UINT8 *value, UINT32 vlen) {
  UINT8 *a = rec + off;
  UINT32 total = (0x18u + vlen + 7u) & ~7u;

  memset(a, 0, total);
  put32(a, type);
  put32(a + 4, total);
  put16(a + 0x0E, id);
  put32(a + 0x10, vlen);
  put16(a + 0x14, 0x18u);
  memcpy(a + 0x18, value, vlen);
  return total;
}

static UINT32 attr_nonres(UINT8 *rec, UINT32 off, UINT32 type, UINT16 id,
                          UINT64 lcn, UINT64 clusters, UINT64 data_size,
                          UINT64 alloc_size) {
  UINT8 *a = rec + off;
  UINT32 lb = 1u;
  UINT32 ob = 1u;
  UINT32 at;
  UINT32 total;

  while (lb < 8u && (clusters >> (8u * lb)) != 0u) {
    lb++;
  }
  while (ob < 8u && (lcn >> (8u * ob)) != 0u) {
    ob++;
  }
  total = (0x40u + 1u + lb + ob + 1u + 7u) & ~7u;
  memset(a, 0, total);
  put32(a, type);
  put32(a + 4, total);
  a[8] = 1u;
  put16(a + 0x0E, id);
  put32(a + 0x10, 0u);                    /* start VCN */
  put32(a + 0x18, (UINT32)(clusters - 1u)); /* last VCN */
  put16(a + 0x20, 0x40u);                 /* runlist offset */
  put32(a + 0x28, (UINT32)alloc_size);
  put32(a + 0x30, (UINT32)data_size);
  put32(a + 0x38, (UINT32)data_size);
  a[0x40] = (UINT8)((lb & 0x0Fu) | ((ob & 0x0Fu) << 4));
  at = 0x41u;
  {
    UINT32 i;
    for (i = 0u; i < lb; i++) {
      a[at++] = (UINT8)((clusters >> (8u * i)) & 0xFFu);
    }
    for (i = 0u; i < ob; i++) {
      a[at++] = (UINT8)((lcn >> (8u * i)) & 0xFFu);
    }
  }
  a[at] = 0u;
  return total;
}

/* Point at one attribute of a directory record. Returns NULL when the record
 * cannot be read or does not carry it. */
static UINT8 *rec_attr(ntfs_fs_t *fs, UINT32 recno, UINT32 type, UINT8 *rec,
                       UINT32 *len_out) {
  UINT32 off;
  UINT32 used;

  if (ntfs_record_read(fs, recno, rec) != 0) {
    return NULL;
  }
  used = ntf_le32(rec + 0x18);
  off = ntf_le16(rec + 0x14);
  while (off + 0x18u <= used && off + 0x18u <= NTFS_RECORD_SIZE) {
    UINT32 t = ntf_le32(rec + off);
    UINT32 len = ntf_le32(rec + off + 4);

    if (t == NTFS_AT_END || len < 0x18u) {
      break;
    }
    if (t == type) {
      if (len_out != NULL) {
        *len_out = len;
      }
      return rec + off;
    }
    off += len;
  }
  return NULL;
}

/* Shrink a resident attribute's declared value length, the shape a bitmap
 * half-written by a power cut has. */
static int attr_set_vlen(ntfs_fs_t *fs, UINT32 recno, UINT32 type,
                         UINT32 vlen) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT8 *a = rec_attr(fs, recno, type, rec, NULL);

  if (a == NULL) {
    return -1;
  }
  put32(a + 0x10, vlen);
  return ntfs_record_write(fs, recno, rec);
}

/* Build one directory record whose index lives in `nrec` records of `rsize`
 * bytes at `lcn`. `bm_nonres` puts $BITMAP in its own cluster, and
 * `root_names` gives $INDEX_ROOT its separators - the last name of each child
 * record, which is how a real tree looks. One separator per child record. */
static int build_dir_n(ntfs_fs_t *fs, UINT32 recno, const char *name,
                       UINT32 parent, UINT32 rsize, UINT64 lcn, UINT64 clusters,
                       UINT32 nrec, int bm_nonres, UINT8 bits, UINT64 bm_lcn,
                       const char *const *root_names, UINT32 nroot) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT8  v[512];
  UINT32 off = 0x38u;
  UINT16 id = 1u;
  UINT32 n = (UINT32)strlen(name);
  UINT32 i;

  memset(rec, 0, sizeof(rec));
  memcpy(rec, "FILE", 4);
  put16(rec + 4, 0x30u);
  put16(rec + 6, 3u);
  put16(rec + 0x10, 1u);
  put16(rec + 0x12, 1u);
  put16(rec + 0x14, 0x38u);
  put16(rec + 0x16, (UINT32)(NTFS_REC_IN_USE | NTFS_REC_DIR));
  put32(rec + 0x1C, NTFS_RECORD_SIZE);
  put16(rec + 0x28, 4u);
  put32(rec + 0x2C, recno);

  memset(v, 0, 48u);
  put32(v, 0x20u);
  off += attr_resident(rec, off, NTFS_AT_STANDARD_INFO, id++, v, 48u);

  memset(v, 0, sizeof(v));
  put32(v, parent);
  put32(v + 0x38, 0x10u); /* directory */
  v[0x40] = (UINT8)n;
  v[0x41] = 1u;
  for (i = 0u; i < n; i++) {
    v[0x42 + i * 2u] = (UINT8)name[i];
    v[0x42 + i * 2u + 1u] = 0u;
  }
  off += attr_resident(rec, off, NTFS_AT_FILE_NAME, id++, v, 0x42u + n * 2u);

  /* INDEX_ROOT: declares the record size and, for a real tree, keeps one
   * named separator per child record, each pointing at its own VCN. */
  memset(v, 0, sizeof(v));
  put32(v, NTFS_AT_FILE_NAME);
  put32(v + 4, 1u);                  /* COLLATION_FILE_NAME */
  put32(v + 8, rsize);               /* index record size */
  v[0x0C] = (UINT8)clusters;
  put32(v + 0x10, 0x10u);            /* entries offset */
  if (root_names == NULL || nroot == 0u) {
    put32(v + 0x14, 0x28u);          /* total */
    put32(v + 0x18, 0x28u);          /* allocated */
    v[0x1C] = 1u;                    /* has index allocation */
    put16(v + 0x20 + 8u, 0x18u);
    put16(v + 0x20 + 12u, NTFS_IDX_HAS_CHILD | NTFS_IDX_LAST);
    off += attr_resident(rec, off, NTFS_AT_INDEX_ROOT, id++, v, 0x38u);
  } else {
    UINT32 at = 0x20u;
    UINT32 k;

    for (k = 0u; k < nroot; k++) {
      UINT32 elen = put_entry(v, at, root_names[k], 1000u, 0u);
      UINT32 keylen = 0x42u + (UINT32)strlen(root_names[k]) * 2u;

      put16(v + at + 12u, NTFS_IDX_HAS_CHILD); /* entry points at record k */
      put32(v + at + 0x10u + keylen, k);       /* child VCN */
      put32(v + at + 0x10u + keylen + 4u, 0u);
      at += elen;
    }
    at += put_last(v, at);
    put32(v + 0x14, at);             /* total */
    put32(v + 0x18, at);             /* allocated */
    v[0x1C] = 1u;
    off += attr_resident(rec, off, NTFS_AT_INDEX_ROOT, id++, v, at);
  }

  off += attr_nonres(rec, off, NTFS_AT_INDEX_ALLOC, id++, lcn, clusters,
                     (UINT64)nrec * rsize, clusters * fs->cluster_size);

  if (!bm_nonres) {
    memset(v, 0, 8u);
    v[0] = bits;
    off += attr_resident(rec, off, NTFS_AT_BITMAP, id++, v, 8u);
  } else {
    off += attr_nonres(rec, off, NTFS_AT_BITMAP, id++, bm_lcn, 1u, 1u,
                       fs->cluster_size);
  }

  put32(rec + off, NTFS_AT_END);
  put32(rec + off + 4, 0u);
  off += 8u;
  put32(rec + 0x18, off);
  return ntfs_record_write(fs, recno, rec);
}

/* The same with at most one separator, which is what every older case uses. */
static int build_dir(ntfs_fs_t *fs, UINT32 recno, const char *name,
                     UINT32 parent, UINT32 rsize, UINT64 lcn, UINT64 clusters,
                     UINT32 nrec, int bm_nonres, UINT8 bits, UINT64 bm_lcn,
                     const char *root_name) {
  const char *one[1];

  if (root_name == NULL) {
    return build_dir_n(fs, recno, name, parent, rsize, lcn, clusters, nrec,
                       bm_nonres, bits, bm_lcn, NULL, 0u);
  }
  one[0] = root_name;
  return build_dir_n(fs, recno, name, parent, rsize, lcn, clusters, nrec,
                     bm_nonres, bits, bm_lcn, one, 1u);
}

/* Does the UTF-16 form of `name` appear in index record `vcn` on the medium? */
static int record_has_name(ntfs_fs_t *fs, UINT64 lcn, UINT32 rsize, UINT32 vcn,
                           const char *name) {
  UINT8  buf[8192];
  UINT8  want[2u * 256u];
  UINT32 n = (UINT32)strlen(name);
  UINT32 i;

  if (n == 0u || n > 255u || rsize > sizeof(buf)) {
    return 0;
  }
  if (blkdev_read(fs->dev, lcn * fs->sectors_per_cluster +
                              (UINT64)vcn * rsize / SECTOR,
                  rsize / SECTOR, buf) != 0) {
    return 0;
  }
  for (i = 0u; i < n; i++) {
    want[i * 2u] = (UINT8)name[i];
    want[i * 2u + 1u] = 0u;
  }
  for (i = 0u; i + n * 2u <= rsize; i++) {
    if (memcmp(buf + i, want, n * 2u) == 0) {
      return 1;
    }
  }
  return 0;
}

/* Does the little-endian 64-bit `value` appear in index record `vcn`? */
static int record_has_u64(ntfs_fs_t *fs, UINT64 lcn, UINT32 rsize, UINT32 vcn,
                          UINT64 value) {
  UINT8  buf[8192];
  UINT8  want[8];
  UINT32 i;

  if (rsize > sizeof(buf)) {
    return 0;
  }
  if (blkdev_read(fs->dev, lcn * fs->sectors_per_cluster +
                              (UINT64)vcn * rsize / SECTOR,
                  rsize / SECTOR, buf) != 0) {
    return 0;
  }
  for (i = 0u; i < 8u; i++) {
    want[i] = (UINT8)((value >> (8u * i)) & 0xFFu);
  }
  for (i = 0u; i + 8u <= rsize; i++) {
    if (memcmp(buf + i, want, 8u) == 0) {
      return 1;
    }
  }
  return 0;
}

/* One file record whose $DATA is non-resident: `clusters` clusters at `lcn`,
 * with `data_size` bytes already accounted for. The rest of the record is the
 * same shape the driver writes, so the data path accepts it. */
static int build_file(ntfs_fs_t *fs, UINT32 recno, const char *name,
                      UINT32 parent, UINT64 lcn, UINT64 clusters,
                      UINT64 data_size) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT8  v[512];
  UINT32 off = 0x38u;
  UINT16 id = 1u;
  UINT32 n = (UINT32)strlen(name);
  UINT32 i;

  memset(rec, 0, sizeof(rec));
  memcpy(rec, "FILE", 4);
  put16(rec + 4, 0x30u);
  put16(rec + 6, 3u);
  put16(rec + 0x10, 1u);
  put16(rec + 0x12, 1u);
  put16(rec + 0x14, 0x38u);
  put16(rec + 0x16, NTFS_REC_IN_USE);
  put32(rec + 0x1C, NTFS_RECORD_SIZE);
  put16(rec + 0x28, 4u);
  put32(rec + 0x2C, recno);

  memset(v, 0, 48u);
  put32(v, 0x20u);
  off += attr_resident(rec, off, NTFS_AT_STANDARD_INFO, id++, v, 48u);

  memset(v, 0, sizeof(v));
  put32(v, parent);
  put32(v + 0x38, 0x20u); /* regular file */
  v[0x40] = (UINT8)n;
  v[0x41] = 1u;
  for (i = 0u; i < n; i++) {
    v[0x42 + i * 2u] = (UINT8)name[i];
    v[0x42 + i * 2u + 1u] = 0u;
  }
  off += attr_resident(rec, off, NTFS_AT_FILE_NAME, id++, v, 0x42u + n * 2u);

  off += attr_nonres(rec, off, NTFS_AT_DATA, id++, lcn, clusters, data_size,
                     clusters * fs->cluster_size);

  put32(rec + off, NTFS_AT_END);
  put32(rec + off + 4, 0u);
  off += 8u;
  put32(rec + 0x18, off);
  return ntfs_record_write(fs, recno, rec);
}

/* Damage shapes for a resident index, one per geometry field that a crashed
 * writer or a bad sector can leave behind. */
enum {
  SMALL_OK = 0,    /* healthy */
  SMALL_LEN0,      /* an entry claims zero bytes */
  SMALL_UNALIGNED, /* an entry length is not a multiple of 8 */
  SMALL_SHORT_KEY, /* key length does not cover the FILE_NAME header */
  SMALL_OVERLONG,  /* an entry runs past the index root's value */
  SMALL_EMPTY_NAME, /* a name-bearing entry with a zero-length name */
  SMALL_KEY_PAST_ENTRY /* an entry is shorter than the key it declares */
};

/* A directory whose whole index sits in $INDEX_ROOT - what Windows writes for
 * a directory with a handful of children, and a shape our own formatter never
 * produces (it always allocates one index record), so it had no coverage. */
static int build_small_dir(ntfs_fs_t *fs, UINT32 recno, const char *name,
                           const char *const *names, UINT32 n, int damage) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT8  v[512];
  UINT32 off = 0x38u;
  UINT32 at;
  UINT16 id = 1u;
  UINT32 nl = (UINT32)strlen(name);
  UINT32 i;

  memset(rec, 0, sizeof(rec));
  memcpy(rec, "FILE", 4);
  put16(rec + 4, 0x30u);
  put16(rec + 6, 3u);
  put16(rec + 0x10, 1u);
  put16(rec + 0x12, 1u);
  put16(rec + 0x14, 0x38u);
  put16(rec + 0x16, NTFS_REC_IN_USE | NTFS_REC_DIR);
  put32(rec + 0x1C, NTFS_RECORD_SIZE);
  put16(rec + 0x28, 4u);
  put32(rec + 0x2C, recno);

  memset(v, 0, 48u);
  put32(v, 0x20u);
  off += attr_resident(rec, off, NTFS_AT_STANDARD_INFO, id++, v, 48u);

  memset(v, 0, sizeof(v));
  put32(v, fs->root_record);
  put32(v + 0x38, 0x10u);
  v[0x40] = (UINT8)nl;
  v[0x41] = 1u;
  for (i = 0u; i < nl; i++) {
    v[0x42 + i * 2u] = (UINT8)name[i];
    v[0x42 + i * 2u + 1u] = 0u;
  }
  off += attr_resident(rec, off, NTFS_AT_FILE_NAME, id++, v, 0x42u + nl * 2u);

  /* $INDEX_ROOT: collation and record size, then the index header at 0x10. */
  memset(v, 0, sizeof(v));
  put32(v, NTFS_AT_FILE_NAME);
  put32(v + 4, 1u);
  put32(v + 8, 1024u);
  v[0x0C] = 1u;
  put32(v + 0x10, 0x10u); /* entries start past the index header */
  at = 0x20u;
  for (i = 0u; i < n; i++) {
    at += put_entry(v, at, names[i], 1000u + i, 0u);
  }
  at += put_last(v, at);
  put32(v + 0x14, at); /* total */
  put32(v + 0x18, at); /* allocated */
  v[0x1C] = 0u;        /* no $INDEX_ALLOCATION: the index is resident */

  switch (damage) {
  case SMALL_LEN0:
    put16(v + 0x20 + 8u, 0x00u);
    break;
  case SMALL_UNALIGNED:
    put16(v + 0x20 + 8u, (UINT32)(ntf_le16(v + 0x20 + 8u) + 1u));
    break;
  case SMALL_SHORT_KEY:
    put16(v + 0x20 + 10u, 0x20u);
    break;
  case SMALL_OVERLONG:
    put16(v + 0x20 + 8u, 0x2000u);
    break;
  case SMALL_EMPTY_NAME:
    v[0x20 + 0x10 + 0x40] = 0u;
    break;
  case SMALL_KEY_PAST_ENTRY:
    /* The entry is 0x58 bytes but declares a 0x200-byte key, so the name it
     * decodes comes from whatever the next entry happens to hold. */
    put16(v + 0x20 + 10u, 0x200u);
    break;
  default:
    break;
  }
  off += attr_resident(rec, off, NTFS_AT_INDEX_ROOT, id++, v, at);

  put32(rec + off, NTFS_AT_END);
  put32(rec + off + 4, 0u);
  off += 8u;
  put32(rec + 0x18, off);
  return ntfs_record_write(fs, recno, rec);
}

/* Write `nrec` INDX records of `rsize` bytes at `lcn`, one record list each. */
static void write_records(ntfs_fs_t *fs, UINT64 lcn, UINT32 rsize, UINT32 nrec,
                          const char *const *names, UINT32 per) {
  UINT8 *buf = (UINT8 *)malloc((size_t)nrec * rsize);
  UINT32 i;
  UINT64 cl = lcn;

  memset(buf, 0, (size_t)nrec * rsize);
  for (i = 0u; i < nrec; i++) {
    indx_record(buf + (size_t)i * rsize, rsize, i, 0x40u, names + i * per,
                per);
    indx_encode(buf + (size_t)i * rsize, rsize);
  }
  (void)blkdev_write(fs->dev, cl * fs->sectors_per_cluster,
                     (UINTN)((UINT64)nrec * rsize / SECTOR), buf);
  free(buf);
}

int main(void) {
  blkdev_t dev;
  UINT32   i;
  UINT32   dir;
  UINT32   plain = 0u;
  UINT32   small_rw = 0u;
  UINT64   lcn = 0u;
  UINT64   bm_lcn = 0u;
  ls_ctx_t ls;

  memset(&dev, 0, sizeof(dev));
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);

  /* --- 1. the geometry our formatter writes still works --------------- */
  dir = ntfs_mkdir(&fs, fs.root_record, "plain");
  CHECK(dir != 0u);
  plain = dir;
  CHECK(ntfs_create_with_data(&fs, dir, "one.txt", (const UINT8 *)"1", 1u) != 0u);
  CHECK(ntfs_create_with_data(&fs, dir, "two.txt", (const UINT8 *)"2", 1u) != 0u);
  ls_reset(&ls);
  CHECK(ntfs_readdir(&fs, dir, ls_cb, &ls) == 0);
  CHECK(ls.n == 4u); /* ".", "..", one, two */
  CHECK(ls_has(&ls, "one.txt"));
  CHECK(ls_has(&ls, "two.txt"));

  /* --- 2. four 1 KiB records inside one 4 KiB cluster ----------------- */
  /* 64 KiB-cluster volumes are the same shape at a larger scale. */
  {
    static const char *const names[8] = {"n0a", "n0b", "n1a", "n1b",
                                        "n2a", "n2b", "n3a", "n3b"};

    dir = 0u;
    CHECK(ntfs_record_alloc(&fs, &dir) == 0);
    CHECK(dir != 0u);
    CHECK(ntf_cluster_alloc(&fs, 1u, &lcn) == 0);
    write_records(&fs, lcn, 1024u, 4u, names, 2u);
    CHECK(build_dir(&fs, dir, "quad", fs.root_record, 1024u, lcn, 1u, 4u, 0,
                    0x0Fu, 0u, NULL) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, dir, ls_cb, &ls) == 0);
    CHECK(ls.n == 8u);
    for (i = 0u; i < 8u; i++) {
      CHECK(ls_has(&ls, names[i]));
    }
    CHECK(ntfs_lookup(&fs, dir, "n3b") != 0u);
    CHECK(ntfs_lookup(&fs, dir, "n0a") != 0u);
  }

  /* --- 3. $BITMAP decides which records are read ---------------------- */
  /* Records 1 and 3 are allocated but free; their bytes are zeroed, which is
   * what a preallocated tail looks like. Reading them would be damage. */
  {
    static const char *const names[4] = {"q0", "unused", "q2", "unused2"};
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
    write_records(&fs, lcn, 1024u, 4u, names, 1u);
    /* Zero the two free records exactly as NTFS leaves them. */
    memset(image + lcn * fs.cluster_size + 1024u, 0, 1024u);
    memset(image + lcn * fs.cluster_size + 3072u, 0, 1024u);
    CHECK(build_dir(&fs, d, "sparse-bits", fs.root_record, 1024u, lcn, 2u, 4u,
                    0, 0x05u, 0u, NULL) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 2u);
    CHECK(ls_has(&ls, "q0"));
    CHECK(ls_has(&ls, "q2"));
    CHECK(ntfs_lookup(&fs, d, "unused") == 0u);
  }

  /* --- 4. the same, with $BITMAP in its own cluster ------------------- */
  {
    static const char *const names[4] = {"m0", "zzz1", "m2", "zzz3"};
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 3u, &lcn) == 0);
    bm_lcn = lcn + 2u;
    write_records(&fs, lcn, 1024u, 2u, names, 2u);
    image[bm_lcn * fs.cluster_size] = 0x03u; /* both records in use */
    CHECK(build_dir(&fs, d, "bm-nonres", fs.root_record, 1024u, lcn, 2u, 2u,
                    1, 0u, bm_lcn, NULL) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 4u);
    CHECK(ls_has(&ls, "m0"));
    CHECK(ls_has(&ls, "zzz1"));
    CHECK(ls_has(&ls, "m2"));
    CHECK(ls_has(&ls, "zzz3"));
  }

  /* --- 5. an 8 KiB record spanning two 4 KiB clusters ----------------- */
  /* The long name starts before the 4 KiB boundary and ends after it; the
   * short one lives entirely past it. */
  {
    char big[201];
    UINT32 d = 0u;
    UINT8 *blk = (UINT8 *)malloc(8192u);
    const char *const names[2] = {big, "cc"};
    UINT32 at = 3840u;

    memset(big, 'b', 200u);
    big[200] = '\0';
    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
    indx_record(blk, 8192u, 0u, at, names, 2u);
    indx_encode(blk, 8192u);
    CHECK(blkdev_write(&dev, lcn * fs.sectors_per_cluster, 8192u / SECTOR,
                       blk) == 0);
    free(blk);
    CHECK(build_dir(&fs, d, "wide", fs.root_record, 8192u, lcn, 2u, 1u, 0,
                    0x01u, 0u, NULL) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 2u);
    CHECK(ls_has(&ls, big));
    CHECK(ls_has(&ls, "cc"));
    CHECK(ntfs_lookup(&fs, d, "cc") != 0u);
  }

  /* --- 6. a torn record fails the walk instead of truncating the list - */
  {
    static const char *const names[4] = {"t0", "t1", "t2", "t3"};
    UINT32 d = 0u;
    UINT64 base;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
    write_records(&fs, lcn, 4096u, 2u, names, 2u);
    /* Break the update-sequence check of record 1, as a power cut can. */
    base = lcn * fs.cluster_size + 4096u;
    image[base + 1022u] = 0x5Au;
    image[base + 1023u] = 0xA5u;
    CHECK(build_dir(&fs, d, "torn", fs.root_record, 4096u, lcn, 2u, 2u, 0,
                    0x03u, 0u, NULL) == 0);
    ls_reset(&ls);
    /* Half a directory list is not a directory list: the caller gets an
     * error it can report, not a success with two names missing. */
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
    /* And a create must not treat "could not read" as "does not exist". */
    CHECK(ntfs_creat(&fs, d, "t1") == 0u);
  }

  /* --- 7. the write path refuses a multi-record index ---------------- */
  /* "quad" above has four records; inserting into it would rewrite record 0
   * only, leaving $INDEX_ROOT's separators pointing at names it no longer
   * holds. */
  {
    static const char *const names[8] = {"n0a", "n0b", "n1a", "n1b",
                                        "n2a", "n2b", "n3a", "n3b"};
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 1u, &lcn) == 0);
    write_records(&fs, lcn, 1024u, 4u, names, 2u);
    CHECK(build_dir(&fs, d, "norw", fs.root_record, 1024u, lcn, 1u, 4u, 0,
                    0x0Fu, 0u, NULL) == 0);
    CHECK(ntfs_creat(&fs, d, "newfile") == 0u);
    CHECK(ntfs_lookup(&fs, d, "newfile") == 0u);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 8u); /* nothing clobbered */
    for (i = 0u; i < 8u; i++) {
      CHECK(ls_has(&ls, names[i]));
    }
  }

  /* --- 8. an 8 KiB record directory is refused by the writer too ------ */
  {
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 1u, &lcn) == 0);
    /* Record 0 sized 8192 with no entries at all: enough to reach the size
     * check before any name is parsed. Its entries start at 0x50, past the
     * update-sequence array (17 sectors keep their last two bytes at
     * 0x28 + 2 * 17 = 0x4a); a record whose entries overlapped the USA is not
     * a shape any writer produces, and the reader now says so. */
    {
      UINT8 *blk = (UINT8 *)malloc(8192u);

      indx_record(blk, 8192u, 0u, 0x50u, NULL, 0u);
      indx_encode(blk, 8192u);
      (void)blkdev_write(&dev, lcn * fs.sectors_per_cluster, 8192u / SECTOR,
                         blk);
      free(blk);
    }
    CHECK(build_dir(&fs, d, "wide-rw", fs.root_record, 8192u, lcn, 2u, 1u, 0,
                    0x01u, 0u, NULL) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 0u);
    CHECK(ntfs_creat(&fs, d, "x") == 0u);
  }

  /* --- 9. a torn MFT record is an error, not a silent reuse ----------- */
  /* The index entries above exercise the INDX fixup. The same sequence
   * check guards every MFT record, and it used to compare the wrong field,
   * so it never fired: a directory record torn by a power cut was decoded
   * from half-written bytes and `ls` printed whatever fell out. */
  {
    UINT8 *p = NULL;
    UINT32 at;
    UINT8  saved;
    UINT32 u;
    static const UINT8 plain_u16[10] = {'p', 0u, 'l', 0u, 'a', 0u,
                                        'i', 0u, 'n', 0u};

    /* Locate the FILE record that carries "plain" as its own name. */
    for (u = 0u; u + 1024u + 12u <= sizeof(image); u += 2u) {
      /* Ten bytes: "plain" in UTF-16LE. Comparing a longer span read past
       * the end of the literal, so whether the record was found depended on
       * the byte the compiler happened to place after it. */
      if (memcmp(image + u, plain_u16, sizeof(plain_u16)) == 0) {
        UINT32 base = u & ~1023u;
        if (memcmp(image + base, "FILE", 4) == 0 &&
            image[base + 0x1D] == 0x04u && image[base + 0x1E] == 0x00u) {
          p = image + base;
          break;
        }
      }
    }
    CHECK(p != NULL);
    if (p != NULL) {
      at = (UINT32)(p - image);
      saved = p[1022];
      p[1022] = (UINT8)(saved ^ 0xFFu); /* last sector's sequence number */
      CHECK(ntfs_readdir(&fs, plain, ls_cb, &ls) == -1);
      p[1022] = saved;
      ls_reset(&ls);
      CHECK(ntfs_readdir(&fs, plain, ls_cb, &ls) == 0);
      CHECK(ls.n == 4u);
      (void)at;
    }
  }

  /* --- 10. an index write that never lands leaves nothing behind ------ */
  /* The record is written first, the index entry second. If the second write
   * fails the name must not appear, the directory must still list what it
   * did, and a retry must succeed. */
  {
    UINT32 rec = 0u;

    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, plain, ls_cb, &ls) == 0);
    CHECK(ls.n == 4u);
    fail_after_writes = 1u; /* the MFT record lands, the INDX record does not */
    CHECK(ntfs_creat(&fs, plain, "boom") == 0u);
    fail_after_writes = 0xFFFFFFFFu;
    CHECK(ntfs_lookup(&fs, plain, "boom") == 0u);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, plain, ls_cb, &ls) == 0);
    CHECK(ls.n == 4u);
    CHECK(!ls_has(&ls, "boom"));
    rec = ntfs_creat(&fs, plain, "boom");
    CHECK(rec != 0u);
    CHECK(ntfs_lookup(&fs, plain, "boom") == rec);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, plain, ls_cb, &ls) == 0);
    CHECK(ls.n == 5u);
  }

  /* --- 12. "$INDEX_ALLOCATION allocated, $BITMAP all zero" ------------ */
  /* Two very different volumes look like this: a directory whose children
   * were all removed (empty root, and an empty listing is the truth), and a
   * volume whose bitmap was zeroed by a crash (root still keeps the last
   * name of every child record). The old walk fell through to the root for
   * both, so the second shape answered with one separator per record and
   * reported a complete directory. */
  {
    static const char *const names[4] = {"z0", "z1", "z2", "z3"};
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
    write_records(&fs, lcn, 1024u, 4u, names, 1u);
    CHECK(build_dir(&fs, d, "all-free", fs.root_record, 1024u, lcn, 2u, 4u,
                    0, 0x00u, 0u, NULL) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0); /* empty is an answer */
    CHECK(ls.n == 0u);
  }
  {
    static const char *const names[4] = {"y0", "y1", "y2", "y3"};
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
    write_records(&fs, lcn, 1024u, 4u, names, 1u);
    CHECK(build_dir(&fs, d, "zeroed-bm", fs.root_record, 1024u, lcn, 2u, 4u,
                    0, 0x00u, 0u, "y3") == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
    CHECK(!ls_has(&ls, "y3"));
    /* A create must not read "could not list" as "not there". */
    CHECK(ntfs_creat(&fs, d, "y3") == 0u);
  }

  /* --- 13. a bitmap shorter than the records it describes ------------- */
  /* One byte of $BITMAP covers eight records. A directory with twelve index
   * records whose bitmap declares a single byte has four records nobody can
   * account for; the old code read those bits as "free", dropped every name
   * in them and still returned a successful listing. */
  {
    char        names[12][NTFS_NAME_UTF8_MAX];
    const char *list[12];
    UINT32      d = 0u;
    UINT32      k;

    for (k = 0u; k < 12u; k++) {
      snprintf(names[k], sizeof(names[k]), "s%02u", k);
      list[k] = names[k];
    }
    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 3u, &lcn) == 0);
    write_records(&fs, lcn, 1024u, 12u, list, 1u);
    CHECK(build_dir(&fs, d, "short-bm", fs.root_record, 1024u, lcn, 3u, 12u,
                    0, 0x0Fu, 0u, NULL) == 0);
    CHECK(attr_set_vlen(&fs, d, NTFS_AT_BITMAP, 1u) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
    CHECK(ntfs_creat(&fs, d, "s11") == 0u);
  }

  /* --- 14. a small directory whose index lives in $INDEX_ROOT ---------- */
  /* Windows keeps the whole index resident until the names outgrow the
   * attribute; this driver never wrote that shape, so the resident read path
   * had no test at all. Each `damage` below is one geometry field a crashed
   * writer or a bad sector leaves behind. All of them used to end the walk
   * with a success code and whatever names came before the damage - a short
   * listing that reads exactly like a complete one. */
  {
    static const char *const two[2] = {"r0", "r1"};
    static const char *const one[1] = {"q0"};
    static const char *const *sets[7] = {two, two, two, two, two, one, two};
    int    damage;

    for (damage = 0; damage <= 6; damage++) {
      UINT32 d = 0u;
      UINT32 n = (damage == 5) ? 1u : 2u;

      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(build_small_dir(&fs, d, "small", sets[damage], n, damage) == 0);
      ls_reset(&ls);
      if (damage == 0) {
        /* The healthy shape still reads: both names, no error. */
        CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
        CHECK(ls.n == 2u);
        CHECK(ls_has(&ls, "r0"));
        CHECK(ls_has(&ls, "r1"));
        CHECK(ntfs_lookup(&fs, d, "r1") == 1001u);
      } else {
        CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
        CHECK(ls.n == 0u); /* no half list handed to `ls` */
      }
    }
    /* A create must not run on a directory whose index cannot be read. */
    {
      UINT32 d = 0u;

      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(build_small_dir(&fs, d, "small-bad", two, 2u, 2) == 0);
      CHECK(ntfs_creat(&fs, d, "r9") == 0u);
    }
  }

  /* --- 15. index records whose geometry points outside the entries ----- */
  /* $INDEX_ALLOCATION holds the records, and each one states where its
   * entries start. An offset inside the record's own header, or an entry
   * length of zero, made the walk decode header bytes as an entry, find
   * nothing and answer "this directory is empty" - with a success code. */
  {
    static const char *const names[2] = {"g0", "g1"};
    UINT8 *buf = (UINT8 *)malloc(1024u);

    CHECK(buf != NULL);
    if (buf != NULL) {
      UINT32 d = 0u;

      /* entries offset points into the index header */
      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
      indx_record(buf, 1024u, 0u, 0x40u, names, 2u);
      put32(buf + 0x18, 0x08u);
      indx_encode(buf, 1024u);
      CHECK(blkdev_write(&dev, lcn * fs.sectors_per_cluster, 2u, buf) == 0);
      CHECK(build_dir(&fs, d, "off-in-hdr", fs.root_record, 1024u, lcn, 2u, 1u,
                      0, 0x01u, 0u, NULL) == 0);
      ls_reset(&ls);
      CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
      CHECK(ls.n == 0u);

      /* the first entry claims to be zero bytes long */
      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
      indx_record(buf, 1024u, 0u, 0x40u, names, 2u);
      put16(buf + 0x40 + 8u, 0x00u);
      indx_encode(buf, 1024u);
      CHECK(blkdev_write(&dev, lcn * fs.sectors_per_cluster, 2u, buf) == 0);
      CHECK(build_dir(&fs, d, "zero-len", fs.root_record, 1024u, lcn, 2u, 1u,
                      0, 0x01u, 0u, NULL) == 0);
      ls_reset(&ls);
      CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
      CHECK(ls.n == 0u);
      free(buf);
    }
  }

  /* --- 16. a rebuild refuses a root whose entries it cannot parse ------ */
  /* The index writer rebuilt the entry list from whatever it could parse in
   * front of the damage and wrote that back: a create or a delete behind one
   * torn entry silently removed every name after it. Both writers now check
   * the geometry first and refuse, leaving the record byte for byte as it
   * was. */
  {
    static const char *const two[2] = {"r0", "r1"};
    UINT8  before[NTFS_RECORD_SIZE];
    UINT8  after[NTFS_RECORD_SIZE];
    UINT32 d = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(build_small_dir(&fs, d, "nowr", two, 2u, SMALL_LEN0) == 0);
    CHECK(ntfs_record_read(&fs, d, before) == 0);
    /* Called straight, so the refusal has to come from the writer itself and
     * not from the lookup that a creat or an unlink does first. */
    CHECK(ntf_index_remove(&fs, d, "r0") != 0);
    CHECK(ntf_index_add(&fs, d, 1000u, "r9", 0u, 0u) != 0);
    CHECK(ntfs_record_read(&fs, d, after) == 0);
    CHECK(memcmp(before, after, NTFS_RECORD_SIZE) == 0);
  }

  /* --- 17. the same for an index record -------------------------------- */
  /* The block states where its entries start; a start inside its own header
   * made the rebuild copy the header as an entry and write the block back. */
  {
    static const char *const names[2] = {"h0", "h1"};
    UINT8 *blk = (UINT8 *)malloc(1024u);
    UINT8 *was = (UINT8 *)malloc(1024u);
    UINT8 *now = (UINT8 *)malloc(1024u);
    UINT32 d = 0u;

    CHECK(blk != NULL && was != NULL && now != NULL);
    if (blk != NULL && was != NULL && now != NULL) {
      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
      indx_record(blk, 1024u, 0u, 0x40u, names, 2u);
      put32(blk + 0x18, 0x08u);
      indx_encode(blk, 1024u);
      CHECK(blkdev_write(&dev, lcn * fs.sectors_per_cluster, 2u, blk) == 0);
      CHECK(build_dir(&fs, d, "hdr-nowr", fs.root_record, 1024u, lcn, 2u, 1u,
                      0, 0x01u, 0u, NULL) == 0);
      CHECK(blkdev_read(&dev, lcn * fs.sectors_per_cluster, 2u, was) == 0);
      CHECK(ntf_index_add(&fs, d, 1000u, "h9", 0u, 0u) != 0);
      CHECK(blkdev_read(&dev, lcn * fs.sectors_per_cluster, 2u, now) == 0);
      CHECK(memcmp(was, now, 1024u) == 0);
      ls_reset(&ls);
      CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
    }
    free(blk);
    free(was);
    free(now);
  }

  /* --- 18. a healthy resident index still takes a create --------------- */
  /* The resident write path had no test at all, so the off-by-one-header it
   * wrote into IndexLength went unnoticed. */
  {
    static const char *const two[2] = {"w0", "w1"};

    CHECK(ntfs_record_alloc(&fs, &small_rw) == 0);
    CHECK(build_small_dir(&fs, small_rw, "small-rw", two, 2u, SMALL_OK) == 0);
    CHECK(ntfs_creat(&fs, small_rw, "w2") != 0u);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, small_rw, ls_cb, &ls) == 0);
    CHECK(ls.n == 3u);
    CHECK(ls_has(&ls, "w0"));
    CHECK(ls_has(&ls, "w1"));
    CHECK(ls_has(&ls, "w2"));
    CHECK(ntfs_lookup(&fs, small_rw, "w2") != 0u);
  }

  /* --- 19. a live record that holds no names, root keeps a separator --- */
  /* Every name deleted from a record leaves the record in use, and the root
   * still keeps the last name it held as a separator. A tree in that state
   * used to be walked, found to hold nothing, and reported as an empty
   * directory - `ls` printed nothing while the names were still on disk. */
  {
    static const char *const names[2] = {"g0", "g1"};
    UINT8 *buf = (UINT8 *)malloc(1024u);
    UINT32 d = 0u;

    CHECK(buf != NULL);
    if (buf != NULL) {
      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
      indx_record(buf, 1024u, 0u, 0x40u, NULL, 0u);
      indx_encode(buf, 1024u);
      CHECK(blkdev_write(&dev, lcn * fs.sectors_per_cluster, 2u, buf) == 0);
      CHECK(build_dir(&fs, d, "ghost", fs.root_record, 1024u, lcn, 2u, 1u, 0,
                      0x01u, 0u, "ghost1") == 0);
      ls_reset(&ls);
      CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == -1);
      CHECK(ls.n == 0u);
      /* And a create must not read "could not list" as "not there". */
      CHECK(ntfs_creat(&fs, d, "ghost2") == 0u);

      /* Control: the same tree with names in the record lists them, with the
       * root still holding a separator. */
      CHECK(ntfs_record_alloc(&fs, &d) == 0);
      CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
      indx_record(buf, 1024u, 0u, 0x40u, names, 2u);
      indx_encode(buf, 1024u);
      CHECK(blkdev_write(&dev, lcn * fs.sectors_per_cluster, 2u, buf) == 0);
      CHECK(build_dir(&fs, d, "live", fs.root_record, 1024u, lcn, 2u, 1u, 0,
                      0x01u, 0u, "g1") == 0);
      ls_reset(&ls);
      CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
      CHECK(ls.n == 2u);
      CHECK(ls_has(&ls, "g0"));
      CHECK(ls_has(&ls, "g1"));
      free(buf);
    }
  }

  /* --- 20. a bitmap write that fails half way gives the clusters back -- */
  /* ntf_cluster_alloc marks the run one bit at a time. When one of those
   * writes failed it returned -1 having already marked the clusters in front
   * of it: the allocation reported failure, the caller retried, and the
   * volume had lost that space until chkdsk. */
  {
    UINT64 span;
    UINT64 probe = 0u;
    UINT64 again = 0u;
    UINT8 *was;
    UINT8 *now;

    CHECK(fs.bmp_n_runs >= 1u);
    CHECK(fs.bmp_runs[0].sparse == 0u);
    span = fs.bmp_runs[0].count * fs.cluster_size;
    was = (UINT8 *)malloc((size_t)span);
    now = (UINT8 *)malloc((size_t)span);
    CHECK(was != NULL && now != NULL);
    if (was != NULL && now != NULL) {
      /* Establish where a three-cluster run lands, then hand it back so the
       * failing attempt starts from the same place. */
      CHECK(ntf_cluster_alloc(&fs, 3u, &probe) == 0);
      CHECK(ntf_cluster_free(&fs, probe, 3u) == 0);
      memcpy(was, image + fs.bmp_runs[0].lcn * fs.cluster_size, (size_t)span);
      /* Two bits land, the third write does not. */
      fail_after_writes = 2u;
      CHECK(ntf_cluster_alloc(&fs, 3u, &again) == -1);
      fail_after_writes = 0xFFFFFFFFu;
      memcpy(now, image + fs.bmp_runs[0].lcn * fs.cluster_size, (size_t)span);
      CHECK(memcmp(was, now, (size_t)span) == 0);
      /* And the space is usable again: the same run comes back. */
      CHECK(ntf_cluster_alloc(&fs, 3u, &again) == 0);
      CHECK(again == probe);
      CHECK(ntf_cluster_free(&fs, again, 3u) == 0);
      free(was);
      free(now);
    }
  }

  /* --- 21. a write the disk cannot finish is not reported as done ------ */
  /* The bytes land, then the $DATA size update fails. The old tail fell
   * through to `return len`: the write looked successful while the file stayed
   * at its old length, so everything past it was unreadable and nobody knew. */
  {
    UINT8  buf[4096];
    UINT32 f = 0u;
    UINT64 size = ~(UINT64)0u;

    memset(buf, 0xA5, sizeof(buf));
    CHECK(ntfs_record_alloc(&fs, &f) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
    CHECK(build_file(&fs, f, "grow.txt", fs.root_record, lcn, 2u, 512u) == 0);
    CHECK(ntfs_data_size(&fs, f, &size) == 0);
    CHECK(size == 512u);
    if (size == 512u) {
      /* First write: the data. Second: the record that would record the new
       * length. The device drops the second one. */
      fail_after_writes = 1u;
      CHECK(ntfs_data_write(&fs, f, 0u, buf, sizeof(buf)) == -1);
      fail_after_writes = 0xFFFFFFFFu;
      CHECK(ntfs_data_size(&fs, f, &size) == 0);
      CHECK(size == 512u);
      /* The same write, with the disk behaving: the size follows the data. */
      CHECK(ntfs_data_write(&fs, f, 0u, buf, sizeof(buf)) == (int)sizeof(buf));
      CHECK(ntfs_data_size(&fs, f, &size) == 0);
      CHECK(size == sizeof(buf));
    }

    /* Second file: the data lands, then the record cannot be read back to
     * record the new length. The old tail only handled a failed *write* and
     * returned `len` here, so the caller kept a length the volume never got. */
    {
      UINT32 g = 0u;
      UINT64 gsize = ~(UINT64)0u;

      CHECK(ntfs_record_alloc(&fs, &g) == 0);
      CHECK(ntf_cluster_alloc(&fs, 2u, &lcn) == 0);
      CHECK(build_file(&fs, g, "half.txt", fs.root_record, lcn, 2u, 512u) == 0);
      CHECK(ntfs_data_size(&fs, g, &gsize) == 0);
      CHECK(gsize == 512u);
      if (gsize == 512u) {
        /* Read 1: $DATA while loading the runs. Read 2: the record that
         * would have taken the new length. The device drops read 2. */
        fail_after_reads = 1u;
        CHECK(ntfs_data_write(&fs, g, 0u, buf, sizeof(buf)) == -1);
        fail_after_reads = 0xFFFFFFFFu;
        CHECK(ntfs_data_size(&fs, g, &gsize) == 0);
        CHECK(gsize == 512u);
      }
    }
  }

  /* --- 22. a write into a two-record tree lands in the record that owns it */
  /* Windows grows a directory past one INDX record and keeps one named
   * separator per child in $INDEX_ROOT. Every write used to be refused on that
   * shape ("the tree editor is not implemented"), so a folder Windows had
   * filled could not be written to at all. A one-level tree is now routed: the
   * create belongs to exactly one record, and only that record is rebuilt. */
  {
    static const char *const rec_names[4] = {"a1", "b2", "n1", "y1"};
    static const char *const seps[2] = {"m", "z"};
    UINT32 d = 0u;
    UINT32 made = 0u;
    UINT64 idx_lcn = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 2u, &idx_lcn) == 0);
    write_records(&fs, idx_lcn, 4096u, 2u, rec_names, 2u);
    CHECK(build_dir_n(&fs, d, "tree", fs.root_record, 4096u, idx_lcn, 2u, 2u,
                      0, 0x03u, 0u, seps, 2u) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 4u);

    /* "c3" sorts between "b2" and the first separator: record 0 owns it. */
    made = ntfs_create_with_data(&fs, d, "c3", (const UINT8 *)"x", 1u);
    CHECK(made != 0u);
    CHECK(record_has_name(&fs, idx_lcn, 4096u, 0u, "c3"));
    CHECK(!record_has_name(&fs, idx_lcn, 4096u, 1u, "c3"));

    /* "x9" sorts between the two separators: record 1 owns it. */
    made = ntfs_create_with_data(&fs, d, "x9", (const UINT8 *)"x", 1u);
    CHECK(made != 0u);
    CHECK(record_has_name(&fs, idx_lcn, 4096u, 1u, "x9"));
    CHECK(!record_has_name(&fs, idx_lcn, 4096u, 0u, "x9"));

    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 6u);
    CHECK(ls_has(&ls, "c3"));
    CHECK(ls_has(&ls, "x9"));
    CHECK(ls_has(&ls, "a1")); /* record 0 still whole */
    CHECK(ls_has(&ls, "y1")); /* record 1 still whole */

    /* Past the last separator no child owns the name. Appending it to the last
     * record would put a name behind the separator that bounds it, so the
     * create must fail instead. */
    CHECK(ntfs_creat(&fs, d, "zz9") == 0u);
    /* A separator is an entry of the root, not of a leaf. */
    CHECK(ntfs_creat(&fs, d, "m") == 0u);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 6u);

    /* A size update has to find the entry in record 1: only record 0 used to
     * be patched, so a file past the first record reported its creation size
     * for ever. */
    CHECK(ntfs_size_sync(&fs, made, 8192u, 9000u) == 0);
    CHECK(record_has_u64(&fs, idx_lcn, 4096u, 1u, 9000u));
    CHECK(!record_has_u64(&fs, idx_lcn, 4096u, 0u, 9000u));

    /* Deleting one name from each record leaves the rest in place. */
    CHECK(ntfs_unlink(&fs, d, "a1") == 0);
    CHECK(ntfs_unlink(&fs, d, "n1") == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 4u);
    CHECK(!ls_has(&ls, "a1"));
    CHECK(!ls_has(&ls, "n1"));
    CHECK(ls_has(&ls, "b2"));
    CHECK(ls_has(&ls, "y1"));
    CHECK(ls_has(&ls, "c3"));
    CHECK(ls_has(&ls, "x9"));
  }

  /* --- 23. a full leaf is refused instead of overflowing it ------------- */
  /* The routed record is the only record the name may go into, so a record
   * with no room has to fail the create. Spilling into the next record would
   * put a name behind the separator that bounds it, and the root would then
   * point at a record whose names are outside its range. */
  {
    static const char *const list[18] = {
        "a0f00001", "a0f00002", "a0f00003", "a0f00004",
        "a0f00005", "a0f00006", "a0f00007", "a0f00008",
        "a0f00009", "n5",       "n6",       "n7",
        "n8",       "n9",       "n10",      "n11",
        "n12",      "n13"};
    static const char *const seps[2] = {"m", "z"};
    UINT32 d = 0u;
    UINT64 idx_lcn = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 1u, &idx_lcn) == 0); /* two 1 KiB records */
    /* Nine 8-character names take 936 of the 944 bytes a 1 KiB record has for
     * entries, so the tenth is what the create below tries to add. */
    write_records(&fs, idx_lcn, 1024u, 2u, list, 9u);
    CHECK(build_dir_n(&fs, d, "full", fs.root_record, 1024u, idx_lcn, 1u, 2u,
                      0, 0x03u, 0u, seps, 2u) == 0);
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 18u);
    CHECK(ntfs_creat(&fs, d, "a0f00000") == 0u); /* sorts into the full one */
    CHECK(!record_has_name(&fs, idx_lcn, 1024u, 0u, "a0f00000"));
    CHECK(!record_has_name(&fs, idx_lcn, 1024u, 1u, "a0f00000"));
    ls_reset(&ls);
    CHECK(ntfs_readdir(&fs, d, ls_cb, &ls) == 0);
    CHECK(ls.n == 18u);
  }

  /* --- 24. a leaf whose names fall outside its range is not rewritten --- */
  /* The separator says "everything in this record sorts before m". A record
   * that also holds "p9" is a tree this driver does not understand, and
   * rebuilding it would spread the inconsistency over a write that reports
   * success. */
  {
    static const char *const bad[4] = {"a1", "p9", "a1", "p9"}; /* p9 > m */
    static const char *const seps[2] = {"m", "z"};
    UINT32 d = 0u;
    UINT64 idx_lcn = 0u;

    CHECK(ntfs_record_alloc(&fs, &d) == 0);
    CHECK(ntf_cluster_alloc(&fs, 1u, &idx_lcn) == 0);
    write_records(&fs, idx_lcn, 1024u, 2u, bad, 2u);
    CHECK(build_dir_n(&fs, d, "outrange", fs.root_record, 1024u, idx_lcn, 1u,
                      2u, 0, 0x03u, 0u, seps, 2u) == 0);
    CHECK(ntfs_creat(&fs, d, "c0") == 0u);
    CHECK(!record_has_name(&fs, idx_lcn, 1024u, 0u, "c0"));
  }

  /* --- 25. everything reads the same after a remount ------------------ */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  ls_reset(&ls);
  CHECK(ntfs_readdir(&fs, dir, ls_cb, &ls) == 0);
  CHECK(ls.n == 8u);
  CHECK(ls_has(&ls, "n3b"));
  /* The resident directory written through by case 18 keeps all three names,
   * which also proves the IndexLength it now writes is the one it reads. */
  ls_reset(&ls);
  CHECK(ntfs_readdir(&fs, small_rw, ls_cb, &ls) == 0);
  CHECK(ls.n == 3u);
  CHECK(ls_has(&ls, "w2"));
  ntfs_unmount(&fs);

  fprintf(stderr, "[NTFS-INDEX-TEST] %u checks, %u failures\n", checks,
          failures);
  return failures == 0u ? 0 : 1;
}
