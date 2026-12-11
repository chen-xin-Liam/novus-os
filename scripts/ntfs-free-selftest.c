/* Host-side check for NTFS record release.
 *
 * Deleting a file has to hand back every cluster its $DATA attribute owns.
 * An NTFS runlist is a chain of (length, relative-LCN) pairs: each field is
 * as wide as its own header nibble says, and the LCN is a *delta* from the
 * previous run. The release path used to read the offset field as an absolute
 * LCN with the *length* width, and only ever looked at the first run.
 *
 * The consequences, all measured below on a volume from the driver's own
 * formatter:
 *
 *   - a file whose first run sits past cluster 255 (the offset field is two
 *     bytes wide, the length field one) freed clusters named by the low byte
 *     of the offset - 0x2C for cluster 300 - so the wrong clusters went back
 *     to the bitmap while the real ones stayed marked in use;
 *   - a fragmented file (two or more runs) freed only the first run and
 *     leaked the rest, permanently;
 *   - a runlist that could not be decoded was walked anyway, so the same
 *     "low byte" guess could clear the MFT or the bitmap itself.
 *
 * A record whose runs cannot be decoded is now refused before its name is
 * removed, and a directory is refused unless it is empty - removing its name
 * would orphan the whole subtree.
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

/* ---- kernel stubs ----------------------------------------------------- */

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }
void kputs_dec(UINT64 v) { (void)v; }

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

/* One non-resident $DATA whose runlist holds two runs: `lcn_a` clusters at
 * `lcn_a`, then `lcn_b` clusters at `lcn_b`, the second run encoded as a delta
 * from the first exactly as NTFS writes it. Both offset fields are two bytes
 * wide, so the width bug shows up. */
static UINT32 attr_nonres_two_runs(UINT8 *rec, UINT32 off, UINT32 type,
                                   UINT16 id, UINT64 lcn_a, UINT64 lcn_b,
                                   UINT64 clusters_a, UINT64 clusters_b,
                                   UINT64 cluster_size) {
  UINT8 *a = rec + off;
  UINT32 total = (0x40u + 1u + 1u + 2u + 1u + 1u + 2u + 1u + 7u) & ~7u;
  UINT64 total_clusters = clusters_a + clusters_b;
  UINT64 bytes = total_clusters * cluster_size;
  INT64  delta = (INT64)lcn_b - (INT64)lcn_a;
  UINT32 at;

  memset(a, 0, total);
  put32(a, type);
  put32(a + 4, total);
  a[8] = 1u;                          /* non-resident */
  put16(a + 0x0E, id);
  put32(a + 0x10, 0u);                /* start VCN */
  put32(a + 0x18, (UINT32)(total_clusters - 1u)); /* last VCN */
  put16(a + 0x20, 0x40u);             /* runlist offset */
  put32(a + 0x28, (UINT32)bytes);     /* allocated size */
  put32(a + 0x30, (UINT32)bytes);     /* data size */
  put32(a + 0x38, (UINT32)bytes);     /* initialised size */
  at = 0x41u;
  /* run 1: length 1 byte, offset 2 bytes */
  a[0x40] = 0x21u;
  a[at++] = (UINT8)(clusters_a & 0xFFu);
  a[at++] = (UINT8)(lcn_a & 0xFFu);
  a[at++] = (UINT8)((lcn_a >> 8) & 0xFFu);
  /* run 2: same widths, offset is the delta */
  a[at++] = 0x21u;
  a[at++] = (UINT8)(clusters_b & 0xFFu);
  a[at++] = (UINT8)((UINT64)delta & 0xFFu);
  a[at++] = (UINT8)(((UINT64)delta >> 8) & 0xFFu);
  a[at++] = 0u;                       /* terminator */
  return total;
}

/* A record with a runlist this driver cannot decode: the header promises two
 * offset bytes but the attribute ends first. */
static UINT32 attr_nonres_bad(UINT8 *rec, UINT32 off, UINT32 type, UINT16 id,
                              UINT64 clusters, UINT64 cluster_size) {
  UINT8 *a = rec + off;
  UINT32 total = (0x40u + 1u + 1u + 1u + 7u) & ~7u;
  UINT64 bytes = clusters * cluster_size;

  memset(a, 0, total);
  put32(a, type);
  put32(a + 4, total);
  a[8] = 1u;
  put16(a + 0x0E, id);
  put32(a + 0x18, (UINT32)(clusters - 1u));
  put16(a + 0x20, 0x40u);
  put32(a + 0x28, (UINT32)bytes);
  put32(a + 0x30, (UINT32)bytes);
  put32(a + 0x38, (UINT32)bytes);
  a[0x40] = 0x81u; /* length 1 byte, offset 8 bytes ... */
  a[0x41] = (UINT8)clusters;
  /* ... and the attribute ends here: the offset bytes are missing. */
  return total;
}

static int build_record(ntfs_fs_t *fs, UINT32 recno, const char *name,
                        UINT32 parent, int two_runs, UINT64 lcn_a, UINT64 lcn_b,
                        UINT64 clusters_a, UINT64 clusters_b, int bad) {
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

  if (bad) {
    off += attr_nonres_bad(rec, off, NTFS_AT_DATA, id++, clusters_a,
                           fs->cluster_size);
  } else if (two_runs) {
    off += attr_nonres_two_runs(rec, off, NTFS_AT_DATA, id++, lcn_a, lcn_b,
                                clusters_a, clusters_b, fs->cluster_size);
  } else {
    off += attr_nonres_two_runs(rec, off, NTFS_AT_DATA, id++, lcn_a, lcn_a,
                                clusters_a, 0u, fs->cluster_size);
  }

  put32(rec + off, NTFS_AT_END);
  put32(rec + off + 4, 0u);
  off += 8u;
  put32(rec + 0x18, off);
  return ntfs_record_write(fs, recno, rec);
}

/* ---- bitmap probes (the volume's own $Bitmap via its runlist) ---------- */

static int bmp_get(ntfs_fs_t *fs, UINT64 bit) {
  UINT8 b = 0u;

  if (bit >= fs->cluster_count) {
    return -1;
  }
  if (ntf_run_read(fs, fs->bmp_runs, fs->bmp_n_runs, bit / 8u, &b, 1u) != 0) {
    return -1;
  }
  return (b >> (bit % 8u)) & 1u;
}

static int bmp_put(ntfs_fs_t *fs, UINT64 bit, int used) {
  UINT8 b = 0u;

  if (bit >= fs->cluster_count) {
    return -1;
  }
  if (ntf_run_read(fs, fs->bmp_runs, fs->bmp_n_runs, bit / 8u, &b, 1u) != 0) {
    return -1;
  }
  if (used) {
    b = (UINT8)(b | (1u << (bit % 8u)));
  } else {
    b = (UINT8)(b & ~(1u << (bit % 8u)));
  }
  return ntf_run_write(fs, fs->bmp_runs, fs->bmp_n_runs, bit / 8u, &b, 1u);
}

static int rec_in_use(ntfs_fs_t *fs, UINT32 rec) {
  UINT8 buf[NTFS_RECORD_SIZE];

  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  return (ntf_le16(buf + 0x16) & NTFS_REC_IN_USE) != 0u;
}

int main(void) {
  blkdev_t dev;
  UINT32   rec = 0u;
  UINT64   base;
  UINT64   victim;

  memset(&dev, 0, sizeof(dev));
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_count > 1200u);

  /* The neighbour: its number is the low byte of the first run, which is the
   * cluster the width bug frees instead. Whatever state it starts in is
   * restored to "in use" below, so the check is "still in use afterwards". */
  victim = 8u;

  /* Runs chosen past cluster 255, so both offset fields need two bytes. */
  base = (fs.cluster_count * 3u) / 4u;
  while (base > 400u &&
         (base + 302u >= fs.cluster_count || bmp_get(&fs, base) != 0 ||
          bmp_get(&fs, base + 300u) != 0)) {
    base -= 256u;
  }
  victim = base & 0xFFu;
  CHECK(base > 255u);
  CHECK(base + 302u < fs.cluster_count);
  CHECK(victim + 1u < 256u);
  CHECK(bmp_get(&fs, base) == 0);
  CHECK(bmp_get(&fs, base + 1u) == 0);
  CHECK(bmp_get(&fs, base + 300u) == 0);

  /* ---- 1. a two-run file: both runs come back, the neighbour does not -- */
  CHECK(ntfs_record_alloc(&fs, &rec) == 0);
  CHECK(rec != 0u);
  CHECK(build_record(&fs, rec, "frag.bin", fs.root_record, 1, base,
                     base + 300u, 2u, 3u, 0) == 0);
  CHECK(ntf_index_add(&fs, fs.root_record, rec, "frag.bin", 0u, 0u) == 0);
  CHECK(bmp_get(&fs, base) == 0);
  CHECK(bmp_get(&fs, base + 300u) == 0);
  CHECK(bmp_put(&fs, base, 1) == 0);
  CHECK(bmp_put(&fs, base + 1u, 1) == 0);
  CHECK(bmp_put(&fs, base + 300u, 1) == 0);
  CHECK(bmp_put(&fs, base + 301u, 1) == 0);
  CHECK(bmp_put(&fs, base + 302u, 1) == 0);
  CHECK(bmp_put(&fs, victim, 1) == 0);
  CHECK(bmp_put(&fs, victim + 1u, 1) == 0);
  CHECK(bmp_get(&fs, base + 302u) == 1);

  CHECK(ntfs_unlink(&fs, fs.root_record, "frag.bin") == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "frag.bin") == 0u);
  CHECK(rec_in_use(&fs, rec) == 0);
  CHECK(bmp_get(&fs, base) == 0);
  CHECK(bmp_get(&fs, base + 1u) == 0);
  CHECK(bmp_get(&fs, base + 300u) == 0);
  CHECK(bmp_get(&fs, base + 301u) == 0);
  CHECK(bmp_get(&fs, base + 302u) == 0);
  CHECK(bmp_get(&fs, victim) == 1);
  CHECK(bmp_get(&fs, victim + 1u) == 1);

  /* ---- 2. an undecodable runlist: refused, nothing moves -------------- */
  {
    UINT64 b2 = 8u;

    while (b2 + 1u < base &&
           (bmp_get(&fs, b2) != 0 || bmp_get(&fs, b2 + 1u) != 0)) {
      b2++;
    }
    CHECK(b2 + 1u < base);
    CHECK(bmp_get(&fs, b2) == 0);
    rec = 0u;
    CHECK(ntfs_record_alloc(&fs, &rec) == 0);
    CHECK(build_record(&fs, rec, "bad.bin", fs.root_record, 0, b2, 0u, 2u, 0u,
                       1) == 0);
    CHECK(ntf_index_add(&fs, fs.root_record, rec, "bad.bin", 0u, 0u) == 0);
    CHECK(bmp_put(&fs, b2, 1) == 0);
    CHECK(bmp_put(&fs, b2 + 1u, 1) == 0);
    CHECK(ntfs_unlink(&fs, fs.root_record, "bad.bin") != 0);
    CHECK(ntfs_lookup(&fs, fs.root_record, "bad.bin") == rec);
    CHECK(rec_in_use(&fs, rec) == 1);
    CHECK(bmp_get(&fs, b2) == 1);
    CHECK(bmp_get(&fs, b2 + 1u) == 1);
    /* Clean up the name and the record by hand, so the rest of the run does
     * not see a record whose only problem was the crafted runlist. */
    CHECK(ntf_index_remove(&fs, fs.root_record, "bad.bin") == 0);
    CHECK(bmp_put(&fs, b2, 0) == 0);
    CHECK(bmp_put(&fs, b2 + 1u, 0) == 0);
  }

  /* ---- 3. a directory: refused while it has children ------------------ */
  {
    UINT32 d = ntfs_mkdir(&fs, fs.root_record, "tree");
    UINT32 kid;

    CHECK(d != 0u);
    CHECK(ntfs_create_with_data(&fs, d, "kid.txt", (const UINT8 *)"x", 1u) != 0u);
    kid = ntfs_lookup(&fs, d, "kid.txt");
    CHECK(kid != 0u);
    CHECK(ntfs_unlink(&fs, fs.root_record, "tree") != 0);
    CHECK(ntfs_lookup(&fs, fs.root_record, "tree") == d);
    CHECK(ntfs_lookup(&fs, d, "kid.txt") == kid);

    /* Empty it and the same call must succeed and leave nothing behind. */
    CHECK(ntfs_unlink(&fs, d, "kid.txt") == 0);
    CHECK(ntfs_unlink(&fs, fs.root_record, "tree") == 0);
    CHECK(ntfs_lookup(&fs, fs.root_record, "tree") == 0u);
  }

  /* ---- 4. a plain empty directory still goes away --------------------- */
  {
    UINT32 e = ntfs_mkdir(&fs, fs.root_record, "solo");

    CHECK(e != 0u);
    CHECK(ntfs_readdir(&fs, e, NULL, NULL) != 0); /* NULL cb is refused */
    CHECK(ntfs_unlink(&fs, fs.root_record, "solo") == 0);
    CHECK(ntfs_lookup(&fs, fs.root_record, "solo") == 0u);
  }

  printf("ntfs free selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
