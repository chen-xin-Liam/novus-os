/* Host-side check for the order in which ntfs_record_free() commits.
 *
 * Freeing a record used to hand every cluster of its $DATA/$INDEX_ALLOCATION
 * back to the cluster bitmap first and clear the record's IN_USE flag last:
 *
 *   (void)ntf_record_release(fs, rec, 0);   validate
 *   if (ntf_record_release(fs, rec, 1) != 0) return -1;  free clusters
 *   ntf_st16(buf + 0x16, 0u);
 *   return ntfs_record_write(fs, rec, buf);  clear IN_USE
 *
 * When that final MFT record write failed, the volume kept an in-use record
 * whose $DATA still named clusters the bitmap had already freed: the next
 * allocation could hand one of them to another file (a cluster owned twice),
 * and chkdsk reports the record as pointing at free space. The fix writes the
 * record free before releasing clusters, so a failure at the commit point
 * leaves both untouched and a later release failure can only leak clusters
 * behind a record that is already free.
 *
 * The test walks one write failure across every write ntfs_unlink() performs
 * (the device lets k writes through, fails one and recovers), remounts to
 * judge only what reached the medium, and checks the invariant:
 *
 *   an MFT record still marked IN_USE must not name clusters that are free
 *   in $Bitmap.
 *
 * The old driver fails this at the write that clears the record flag; the
 * fixed driver must pass at every fault point.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u
#define DISARM        0xFFFFFFFFu

static UINT8     image[TOTAL_SECTORS * SECTOR];
static UINT8     snapshot[TOTAL_SECTORS * SECTOR];
static ntfs_fs_t fs;
static UINT32    checks, failures;
static UINT32    fail_after_writes = DISARM;
static UINT32    writes_seen;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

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
  writes_seen++;
  if (fail_after_writes == 0u) {
    fail_after_writes = DISARM; /* fail once */
    return -1;
  }
  if (fail_after_writes != DISARM) {
    fail_after_writes--;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* ---- record builder: one non-resident $DATA run of `clusters` ---------- */

static UINT32 attr_resident(UINT8 *rec, UINT32 off, UINT32 type, UINT16 id,
                            const UINT8 *value, UINT32 vlen) {
  UINT8 *a = rec + off;
  UINT32 total = (0x18u + vlen + 7u) & ~7u;

  memset(a, 0, total);
  ntf_st32(a, type);
  ntf_st32(a + 4, total);
  ntf_st16(a + 0x0E, id);
  ntf_st32(a + 0x10, vlen);
  ntf_st16(a + 0x14, 0x18u);
  memcpy(a + 0x18, value, vlen);
  return total;
}

static UINT32 attr_nonres_one_run(UINT8 *rec, UINT32 off, UINT32 type,
                                  UINT16 id, UINT64 lcn, UINT64 clusters,
                                  UINT64 cluster_size) {
  UINT8 *a = rec + off;
  UINT32 total = (0x40u + 1u + 1u + 2u + 1u + 7u) & ~7u;
  UINT64 bytes = clusters * cluster_size;
  UINT32 at;

  memset(a, 0, total);
  ntf_st32(a, type);
  ntf_st32(a + 4, total);
  a[8] = 1u;                          /* non-resident */
  ntf_st16(a + 0x0E, id);
  ntf_st32(a + 0x10, 0u);             /* start VCN */
  ntf_st32(a + 0x18, (UINT32)(clusters - 1u)); /* last VCN */
  ntf_st16(a + 0x20, 0x40u);          /* runlist offset */
  ntf_st32(a + 0x28, (UINT32)bytes);  /* allocated size */
  ntf_st32(a + 0x30, (UINT32)bytes);  /* data size */
  ntf_st32(a + 0x38, (UINT32)bytes);  /* initialised size */
  at = 0x41u;
  a[0x40] = 0x21u;                    /* length 1 byte, offset 2 bytes */
  a[at++] = (UINT8)(clusters & 0xFFu);
  a[at++] = (UINT8)(lcn & 0xFFu);
  a[at++] = (UINT8)((lcn >> 8) & 0xFFu);
  a[at] = 0u;                         /* terminator */
  return total;
}

static int build_record(ntfs_fs_t *f, UINT32 recno, const char *name,
                        UINT32 parent, UINT64 lcn, UINT64 clusters) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT8  v[512];
  UINT32 off = 0x38u;
  UINT16 id = 1u;
  UINT32 n = (UINT32)strlen(name);
  UINT32 i;

  memset(rec, 0, sizeof(rec));
  memcpy(rec, "FILE", 4);
  ntf_st16(rec + 4, 0x30u);
  ntf_st16(rec + 6, 3u);
  ntf_st16(rec + 0x10, 1u);
  ntf_st16(rec + 0x12, 1u);
  ntf_st16(rec + 0x14, 0x38u);
  ntf_st16(rec + 0x16, NTFS_REC_IN_USE);
  ntf_st32(rec + 0x1C, NTFS_RECORD_SIZE);
  ntf_st16(rec + 0x28, 4u);
  ntf_st32(rec + 0x2C, recno);

  memset(v, 0, 48u);
  ntf_st32(v, 0x20u);
  off += attr_resident(rec, off, NTFS_AT_STANDARD_INFO, id++, v, 48u);

  memset(v, 0, sizeof(v));
  ntf_st32(v, parent);
  ntf_st32(v + 0x38, 0x20u); /* regular file */
  v[0x40] = (UINT8)n;
  v[0x41] = 1u;
  for (i = 0u; i < n; i++) {
    v[0x42 + i * 2u] = (UINT8)name[i];
    v[0x42 + i * 2u + 1u] = 0u;
  }
  off += attr_resident(rec, off, NTFS_AT_FILE_NAME, id++, v, 0x42u + n * 2u);
  off += attr_nonres_one_run(rec, off, NTFS_AT_DATA, id++, lcn, clusters,
                             f->cluster_size);

  ntf_st32(rec + off, NTFS_AT_END);
  ntf_st32(rec + off + 4, 0u);
  off += 8u;
  ntf_st32(rec + 0x18, off);
  return ntfs_record_write(f, recno, rec);
}

/* ---- medium probes ------------------------------------------------------ */

static int bmp_get(ntfs_fs_t *f, UINT64 bit) {
  UINT8 b = 0u;

  if (bit >= f->cluster_count) {
    return -1;
  }
  if (ntf_run_read(f, f->bmp_runs, f->bmp_n_runs, bit / 8u, &b, 1u) != 0) {
    return -1;
  }
  return (b >> (bit % 8u)) & 1u;
}

static int bmp_put(ntfs_fs_t *f, UINT64 bit, int used) {
  UINT8 b = 0u;

  if (bit >= f->cluster_count) {
    return -1;
  }
  if (ntf_run_read(f, f->bmp_runs, f->bmp_n_runs, bit / 8u, &b, 1u) != 0) {
    return -1;
  }
  if (used) {
    b = (UINT8)(b | (1u << (bit % 8u)));
  } else {
    b = (UINT8)(b & ~(1u << (bit % 8u)));
  }
  return ntf_run_write(f, f->bmp_runs, f->bmp_n_runs, bit / 8u, &b, 1u);
}

static int rec_in_use(ntfs_fs_t *f, UINT32 rec) {
  UINT8 buf[NTFS_RECORD_SIZE];

  if (ntfs_record_read(f, rec, buf) != 0) {
    return -1;
  }
  return (ntf_le16(buf + 0x16) & NTFS_REC_IN_USE) != 0u;
}

int main(void) {
  blkdev_t dev;
  UINT32   rec = 0u;
  UINT64   base;
  UINT32   base_writes;
  UINT32   k;
  UINT32   success = 0u, failed = 0u, in_use_left = 0u, freed_partial = 0u;
  UINT32   violations = 0u;

  memset(&dev, 0, sizeof(dev));
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);

  /* Two free clusters for the victim's $DATA run. */
  base = 32u;
  while (base + 1u < fs.cluster_count &&
         (bmp_get(&fs, base) != 0 || bmp_get(&fs, base + 1u) != 0)) {
    base++;
  }
  CHECK(base + 1u < fs.cluster_count);
  CHECK(bmp_get(&fs, base) == 0);
  CHECK(bmp_get(&fs, base + 1u) == 0);

  CHECK(ntfs_record_alloc(&fs, &rec) == 0);
  CHECK(rec != 0u);
  CHECK(build_record(&fs, rec, "victim.bin", fs.root_record, base, 2u) == 0);
  CHECK(ntf_index_add(&fs, fs.root_record, rec, "victim.bin", 0u, 0u) == 0);
  CHECK(bmp_put(&fs, base, 1) == 0);
  CHECK(bmp_put(&fs, base + 1u, 1) == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "victim.bin") == rec);
  CHECK(rec_in_use(&fs, rec) == 1);
  CHECK(bmp_get(&fs, base) == 1);
  CHECK(bmp_get(&fs, base + 1u) == 1);

  memcpy(snapshot, image, sizeof(image));

  /* Baseline: with no fault the unlink succeeds and leaves nothing behind. */
  writes_seen = 0u;
  fail_after_writes = DISARM;
  CHECK(ntfs_unlink(&fs, fs.root_record, "victim.bin") == 0);
  base_writes = writes_seen;
  CHECK(base_writes >= 3u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "victim.bin") == 0u);
  CHECK(rec_in_use(&fs, rec) == 0);
  CHECK(bmp_get(&fs, base) == 0);
  CHECK(bmp_get(&fs, base + 1u) == 0);
  fprintf(stderr, "baseline: %u writes for one unlink\n",
          (unsigned)base_writes);

  /* One fault per write of the unlink, including the writes past the end. */
  for (k = 0u; k <= base_writes + 1u; k++) {
    int rc;
    int look;
    int in_use;
    int b0, b1;

    memcpy(image, snapshot, sizeof(image));
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) == 0);

    fail_after_writes = k;
    rc = ntfs_unlink(&fs, fs.root_record, "victim.bin");
    fail_after_writes = DISARM;

    /* Judge only what reached the medium. */
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) == 0);
    look = (int)ntfs_lookup(&fs, fs.root_record, "victim.bin");
    in_use = rec_in_use(&fs, rec);
    b0 = bmp_get(&fs, base);
    b1 = bmp_get(&fs, base + 1u);
    if (in_use < 0 || b0 < 0 || b1 < 0) {
      violations++;
      CHECK(0);
      continue;
    }
    if (rc == 0) {
      success++;
      CHECK(look == 0);
      CHECK(in_use == 0);
      CHECK(b0 == 0 && b1 == 0);
    } else {
      failed++;
      if (in_use != 0) {
        in_use_left++;
      } else {
        freed_partial++;
      }
    }
    /* The invariant under test: a record still marked in use may not name
     * clusters the bitmap has already handed back. */
    if (in_use != 0 && (b0 == 0 || b1 == 0)) {
      violations++;
      fprintf(stderr, "violation at fault %u: record in use, bitmap %d/%d\n",
              (unsigned)k, b0, b1);
    }
  }

  fprintf(stderr, "faults walked: %u success, %u failed (%u record left in "
                  "use, %u freed partial), violations %u\n",
          (unsigned)success, (unsigned)failed, (unsigned)in_use_left,
          (unsigned)freed_partial, (unsigned)violations);
  CHECK(success >= 2u);
  CHECK(failed >= 2u);
  CHECK(in_use_left >= 1u);
  CHECK(violations == 0u);
  printf("ntfs record free order selftest: %u checks, %u failures "
         "(success=%u failed=%u in_use=%u partial=%u violations=%u)\n",
         checks, failures, (unsigned)success, (unsigned)failed,
         (unsigned)in_use_left, (unsigned)freed_partial, (unsigned)violations);
  return failures == 0u ? 0 : 1;
}
