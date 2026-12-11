/* Host-side check for writing *inside* a hole of a sparse NTFS file.
 *
 * A hole is a run with no location: those VCNs own no cluster and read as
 * zeros, and `ntf_run_write` refuses a sparse run. Every write that touched a
 * hole therefore answered -1 - not just a seek into a punched-out region, but
 * any write in a file whose runlist had one anywhere before the write. So a
 * file Windows left sparse (SetEndOfFile, a punched range, a download resumed
 * in the middle) could not be written where its holes were.
 *
 * The fix backs the holes the write range covers with zeroed clusters, leaves
 * the rest of each hole a hole, and rewrites the runlist with an allocated size
 * that counts only the clusters really owned.
 *
 * Fixtures rewrite $DATA's mapping pairs in place, so the attribute has to keep
 * its length; each layout below is chosen to round up to the same 0x48 bytes as
 * the one-cluster run the file was created with.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB, 2048 clusters of 4 KiB */
#define SECTOR        512u
#define CS            4096u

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

static UINT64 free_clusters(void) {
  UINT64 n = 0u;
  UINT64 i;
  UINT8  b = 0u;

  for (i = 0u; i < fs.cluster_count; i++) {
    if ((i % 8u) == 0u) {
      if (ntf_run_read(&fs, fs.bmp_runs, fs.bmp_n_runs, i / 8u, &b, 1u) != 0) {
        return ~(UINT64)0u;
      }
    }
    if (((b >> (i % 8u)) & 1u) == 0u) {
      n++;
    }
  }
  return n;
}

static UINT32 align8(UINT32 v) { return (v + 7u) & ~7u; }

typedef struct {
  long   lcn;   /* -1 = hole */
  UINT64 count;
} run_spec_t;

/* Replace $DATA's runlist with `spec`, in place. Every run starts at the VCN
 * that adds up before it, like an encoded mapping-pairs list. */
static int set_layout(UINT32 rec, const run_spec_t *spec, UINT32 n,
                      UINT64 data_size) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT8  mp[0x100];
  UINT32 off_a = 0u, alen = 0u, used, o;
  UINT32 nl = 0u;
  UINT32 k;
  UINT64 owned = 0u;
  UINT64 vcns = 0u;
  UINT64 prev_lcn = 0u;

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
    if (t == NTFS_AT_DATA && buf[o + 8] != 0u) {
      off_a = o;
      alen = l;
      break;
    }
    o += l;
  }
  if (off_a == 0u || alen < 0x40u) {
    fprintf(stderr, "fixture: no non-resident $DATA\n");
    return -1;
  }
  memset(mp, 0, sizeof(mp));
  for (k = 0u; k < n; k++) {
    UINT64 count = spec[k].count;
    UINT32 lb = 1u;
    UINT32 ob = 0u;
    UINT64 delta = 0u;
    UINT32 j;

    while (lb < 8u && (count >> (8u * lb)) != 0u) {
      lb++;
    }
    if (spec[k].lcn >= 0) {
      UINT64 lcn = (UINT64)spec[k].lcn;
      INT64  d = (INT64)lcn - (INT64)prev_lcn;

      ob = 1u;
      while (ob < 8u) {
        INT64 lim = (INT64)1 << (8u * ob - 1u);

        if (d >= -lim && d < lim) {
          break;
        }
        ob++;
      }
      delta = (UINT64)d;
      prev_lcn = lcn;
      owned += count;
    }
    mp[nl++] = (UINT8)((lb & 0x0Fu) | ((ob & 0x0Fu) << 4));
    for (j = 0u; j < lb; j++) {
      mp[nl++] = (UINT8)((count >> (8u * j)) & 0xFFu);
    }
    for (j = 0u; j < ob; j++) {
      mp[nl++] = (UINT8)((delta >> (8u * j)) & 0xFFu);
    }
    vcns += count;
  }
  mp[nl++] = 0u;
  if (align8(0x40u + nl) != alen) {
    fprintf(stderr, "fixture: attribute is %u bytes, need %u\n", alen,
            align8(0x40u + nl));
    return -1;
  }
  memcpy(buf + off_a + 0x40, mp, nl);
  memset(buf + off_a + 0x40 + nl, 0, alen - 0x40u - nl);
  ntf_st16(buf + off_a + 0x20, 0x40u);
  ntf_st64(buf + off_a + 0x18, vcns - 1u);
  ntf_st64(buf + off_a + 0x28, owned * CS);
  ntf_st64(buf + off_a + 0x30, data_size);   /* data size */
  ntf_st64(buf + off_a + 0x38, data_size);   /* initialised size */
  return ntfs_record_write(&fs, rec, buf);
}

static UINT64 data_size_of(UINT32 rec) {
  UINT64 s = ~(UINT64)0u;

  (void)ntfs_data_size(&fs, rec, &s);
  return s;
}

int main(void) {
  blkdev_t dev;
  UINT8   *src;
  UINT8   *rd;
  UINT8   *t;
  UINT32   rec;
  UINT64   free0;
  UINT32   i;
  ntfs_attr_t at;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(CS);
  rd = (UINT8 *)malloc(64u * 1024u);
  t = (UINT8 *)malloc(256u);
  CHECK(src != NULL && rd != NULL && t != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  for (i = 0u; i < CS; i++) {
    src[i] = (UINT8)((i * 5u + 11u) & 0xFFu);
  }
  for (i = 0u; i < 256u; i++) {
    t[i] = (UINT8)(0x5Au ^ (UINT8)i);
  }

  /* ---- A. [hole VCN0][stored VCN1]: a write at the front of the file ---- */
  {
    run_spec_t spec[2];
    UINT64 lcn;

    rec = ntfs_create_with_data(&fs, fs.root_record, "h1.bin", src, CS);
    CHECK(rec != 0u);
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs == 1u);
    lcn = at.runs[0].lcn;
    kfree(at.value);
    spec[0].lcn = -1;
    spec[0].count = 1u;
    spec[1].lcn = (long)lcn;
    spec[1].count = 1u;
    CHECK(set_layout(rec, spec, 2u, 2u * CS) == 0);
    CHECK(data_size_of(rec) == 2u * CS);
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs == 2u);
    CHECK(at.runs[0].sparse != 0u);
    CHECK(at.alloc_size == CS);
    kfree(at.value);
    free0 = free_clusters();

    /* The hole is at the front, so the first cluster of the file is not on the
     * volume at all: this used to answer -1. */
    CHECK(ntfs_data_write(&fs, rec, 100u, t, 10u) == 10);
    CHECK(data_size_of(rec) == 2u * CS);      /* inside the file: no growth */
    CHECK(free_clusters() == free0 - 1u);     /* one cluster backs the hole */
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs == 2u);
    CHECK(at.runs[0].sparse == 0u);
    CHECK(at.runs[1].sparse == 0u);
    CHECK(at.alloc_size == 2u * CS);
    kfree(at.value);

    memset(rd, 0xEE, 2u * CS);
    CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS) == (int)(2u * CS));
    for (i = 0u; i < 100u; i++) {
      if (rd[i] != 0u) {
        fprintf(stderr, "h1 front byte %u = %02x\n", i, rd[i]);
        break;
      }
    }
    CHECK(i == 100u);
    CHECK(memcmp(rd + 100u, t, 10u) == 0);
    for (i = 110u; i < CS; i++) {
      if (rd[i] != 0u) {
        fprintf(stderr, "h1 tail-of-hole byte %u = %02x\n", i, rd[i]);
        break;
      }
    }
    CHECK(i == CS);
    CHECK(memcmp(rd + CS, src, CS) == 0);     /* stored cluster untouched */
  }

  /* ---- B. [stored][hole][hole]: only the covered VCNs are backed --------- */
  {
    run_spec_t spec[2];
    UINT64 lcn;

    rec = ntfs_create_with_data(&fs, fs.root_record, "h2.bin", src, CS);
    CHECK(rec != 0u);
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    lcn = at.runs[0].lcn;
    kfree(at.value);
    spec[0].lcn = (long)lcn;
    spec[0].count = 1u;
    spec[1].lcn = -1;
    spec[1].count = 2u;
    CHECK(set_layout(rec, spec, 2u, 3u * CS) == 0);
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs == 2u);
    CHECK(at.alloc_size == CS);
    kfree(at.value);
    free0 = free_clusters();

    CHECK(ntfs_data_write(&fs, rec, CS + 100u, t, 10u) == 10);
    CHECK(free_clusters() == free0 - 1u);     /* one VCN of two, not both */
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs == 3u);
    CHECK(at.runs[0].sparse == 0u);
    CHECK(at.runs[1].sparse == 0u);           /* backed */
    CHECK(at.runs[2].sparse != 0u);           /* untouched tail stays a hole */
    CHECK(at.runs[2].count == 1u);
    CHECK(at.alloc_size == 2u * CS);
    kfree(at.value);
    CHECK(data_size_of(rec) == 3u * CS);

    memset(rd, 0xEE, 4u * CS);
    CHECK(ntfs_data_read(&fs, rec, 0u, rd, 3u * CS) == (int)(3u * CS));
    CHECK(memcmp(rd, src, CS) == 0);
    CHECK(rd[CS] == 0u);
    CHECK(memcmp(rd + CS + 100u, t, 10u) == 0);
    for (i = CS + 110u; i < 2u * CS; i++) {
      if (rd[i] != 0u) {
        fprintf(stderr, "h2 backed-hole byte %u = %02x\n", i, rd[i]);
        break;
      }
    }
    CHECK(i == 2u * CS);
    for (i = 2u * CS; i < 3u * CS; i++) {
      if (rd[i] != 0u) {
        fprintf(stderr, "h2 tail hole byte %u = %02x\n", i, rd[i]);
        break;
      }
    }
    CHECK(i == 3u * CS);

    /* The remaining hole is backed the same way when a later write lands in
     * it, and the file then owns every VCN it covers. */
    CHECK(ntfs_data_write(&fs, rec, 2u * CS + 7u, t + 32u, 4u) == 4);
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.n_runs == 3u);
    CHECK(at.runs[2].sparse == 0u);
    CHECK(at.alloc_size == 3u * CS);
    kfree(at.value);
    CHECK(ntfs_data_read(&fs, rec, 2u * CS + 4u, rd, 12u) == 12);
    CHECK(rd[0] == 0u && rd[1] == 0u && rd[2] == 0u);
    CHECK(memcmp(rd + 3u, t + 32u, 4u) == 0);
  }

  /* ---- C. the layout and the bytes survive a remount -------------------- */
  CHECK(ntfs_sync(&fs) == 0);
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  rec = ntfs_lookup(&fs, fs.root_record, "h1.bin");
  CHECK(rec != 0u);
  CHECK(data_size_of(rec) == 2u * CS);
  CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
  CHECK(at.n_runs == 2u);
  CHECK(at.alloc_size == 2u * CS);
  CHECK(at.runs[0].sparse == 0u);
  kfree(at.value);
  memset(rd, 0xEE, 2u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS) == (int)(2u * CS));
  CHECK(memcmp(rd + 100u, t, 10u) == 0);
  CHECK(memcmp(rd + CS, src, CS) == 0);

  /* ---- D. unlinking gives back exactly the clusters now owned ----------- */
  {
    UINT64 frees = free_clusters();

    CHECK(ntfs_unlink(&fs, fs.root_record, "h1.bin") == 0);
    CHECK(free_clusters() == frees + 2u);
    rec = ntfs_lookup(&fs, fs.root_record, "h2.bin");
    CHECK(rec != 0u);
    CHECK(ntfs_unlink(&fs, fs.root_record, "h2.bin") == 0);
    CHECK(free_clusters() == frees + 2u + 3u);
  }

  printf("ntfs sparse hole selftest: %u checks, %u failures\n", checks,
         failures);
  return failures == 0u ? 0 : 1;
}
