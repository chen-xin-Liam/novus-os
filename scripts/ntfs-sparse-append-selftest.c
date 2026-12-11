/* Host-side check for appending to a *sparse* NTFS file.
 *
 * A sparse file covers more clusters than it owns: $DATA's runlist has runs
 * with no location (a hole) next to runs with one. Every write past the last
 * cluster the file owned used to be refused here - "append to a sparse file is
 * not implemented" - so once a sparse file's stored bytes were used up it
 * could not grow at all: `cat >>` failed, and so did any program writing past
 * what it had actually stored, even though the volume had room. Windows makes
 * files sparse whenever a region is punched out or a large file is set to
 * length, so this was every such file on a Novus volume.
 *
 * The fix appends at the end of the *VCN* range (holes count, they are part of
 * the layout) and keeps $DATA's allocated size equal to the clusters actually
 * owned instead of the VCNs covered - claiming the holes as allocated made the
 * next mount report the file as holding space the volume never handed out.
 *
 * Writing *inside* an existing hole is the other half of the same bug: a hole
 * has no cluster behind it and `ntf_run_write` refuses a sparse run, so a write
 * that landed in one failed. Those holes are now backed with zeroed clusters
 * first (see ntfs-sparse-hole-selftest for the layouts that exercise it), which
 * is what section 3 here checks from the append side.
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

/* Free clusters, straight from the mounted bitmap. */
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

static UINT64 data_size_of(UINT32 rec) {
  UINT64 s = ~(UINT64)0u;

  (void)ntfs_data_size(&fs, rec, &s);
  return s;
}

static UINT32 align8(UINT32 v) { return (v + 7u) & ~7u; }

/* Turn a one-cluster file into a sparse one that still says it is 8192 bytes
 * long: VCN 0 is the cluster it owns, VCN 1 is a hole. That is the layout
 * Windows leaves behind after punching a range out of a two-cluster file.
 *
 * The attribute keeps its length: one run of one cluster takes four or five
 * bytes of mapping pairs, one run plus a hole takes six or seven, and both
 * round up to the same 0x48-byte attribute. */
static int make_sparse(UINT32 rec, UINT64 lcn) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 off_a = 0u, alen = 0u, used, o;
  UINT32 ob, nl, nattr;
  UINT8 *mp;
  UINT32 k;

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
  if (off_a == 0u) {
    fprintf(stderr, "fixture: no non-resident $DATA\n");
    return -1;
  }
  ob = (lcn < 0x80u) ? 1u : ((lcn < 0x8000u) ? 2u : 4u);
  nl = 5u + ob;
  nattr = align8(0x40u + nl);
  if (nattr != alen) {
    fprintf(stderr, "fixture: attribute is %u bytes, need %u\n", alen, nattr);
    return -1;
  }
  mp = buf + off_a + 0x40;
  memset(mp, 0, alen - 0x40u);
  mp[0] = (UINT8)(0x01u | (ob << 4));
  mp[1] = 1u; /* one cluster at VCN 0 */
  for (k = 0u; k < ob; k++) {
    mp[2 + k] = (UINT8)((lcn >> (8u * k)) & 0xFFu);
  }
  mp[2 + ob] = 0x01u; /* one cluster at VCN 1, no location: a hole */
  mp[3 + ob] = 1u;
  mp[4 + ob] = 0u; /* terminator */
  ntf_st16(buf + off_a + 0x20, 0x40u);          /* mapping pairs offset */
  ntf_st64(buf + off_a + 0x18, 1u);             /* last VCN: 0 and the hole */
  ntf_st64(buf + off_a + 0x28, CS);             /* one cluster owned */
  ntf_st64(buf + off_a + 0x30, 2u * CS);        /* data size */
  ntf_st64(buf + off_a + 0x38, 2u * CS);        /* initialised size */
  return ntfs_record_write(&fs, rec, buf);
}

int main(void) {
  blkdev_t dev;
  UINT8   *src;
  UINT8   *rd;
  UINT8   *tail;
  UINT32   rec;
  UINT64   free0, free1, free2;
  UINT32   i;
  ntfs_attr_t at;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(CS);
  rd = (UINT8 *)malloc(32u * 1024u);
  tail = (UINT8 *)malloc(512u);
  CHECK(src != NULL && rd != NULL && tail != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_size == CS);
  for (i = 0u; i < CS; i++) {
    src[i] = (UINT8)((i * 7u + 3u) & 0xFFu);
  }
  for (i = 0u; i < 512u; i++) {
    tail[i] = (UINT8)(0xC0u ^ (UINT8)i);
  }

  /* ---- 1. a two-VCN file that only owns its first cluster ------------- */
  rec = ntfs_create_with_data(&fs, fs.root_record, "sp.bin", src, CS);
  CHECK(rec != 0u);
  CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
  CHECK(at.n_runs == 1u);
  CHECK(at.runs[0].count == 1u);
  CHECK(at.runs[0].sparse == 0u);
  CHECK(make_sparse(rec, at.runs[0].lcn) == 0);
  kfree(at.value);
  CHECK(data_size_of(rec) == 2u * CS);
  CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
  CHECK(at.n_runs == 2u);
  CHECK(at.runs[1].sparse != 0u);
  CHECK(at.alloc_size == CS);
  kfree(at.value);
  free0 = free_clusters();

  /* ---- 2. appending past the hole used to be refused outright --------- */
  CHECK(ntfs_data_write(&fs, rec, 2u * CS, tail, 100u) == 100);
  CHECK(data_size_of(rec) == 2u * CS + 100u);
  free1 = free_clusters();
  CHECK(free1 == free0 - 1u); /* one more cluster, the hole stays a hole */
  CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
  CHECK(at.n_runs == 3u);              /* stored, hole, stored */
  CHECK(at.runs[1].sparse != 0u);      /* the hole was not filled in */
  CHECK(at.alloc_size == 2u * CS);     /* two clusters owned, not three VCNs */
  kfree(at.value);

  /* The bytes land where they were written, the hole still reads as zeros and
   * the original content is untouched. */
  memset(rd, 0xEE, 32768u);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS + 100u) ==
        (int)(2u * CS + 100u));
  CHECK(memcmp(rd, src, CS) == 0);
  for (i = CS; i < 2u * CS; i++) {
    if (rd[i] != 0u) {
      fprintf(stderr, "hole byte %u = %02x\n", i, rd[i]);
      break;
    }
  }
  CHECK(i == 2u * CS);
  CHECK(memcmp(rd + 2u * CS, tail, 100u) == 0);

  /* ---- 3. a write that starts inside the hole is backed, not refused ---- */
  {
    UINT64 before = data_size_of(rec);
    UINT64 frees = free_clusters();

    CHECK(ntfs_data_write(&fs, rec, CS + 100u, tail, 50u) == 50);
    CHECK(data_size_of(rec) == before);   /* inside the file: it does not grow */
    CHECK(free_clusters() == frees - 1u); /* one cluster backs the hole */
    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.alloc_size == 3u * CS);
    CHECK(at.n_runs == 3u);
    CHECK(at.runs[0].sparse == 0u);
    CHECK(at.runs[1].sparse == 0u);       /* the hole is gone */
    CHECK(at.runs[2].sparse == 0u);
    kfree(at.value);
    memset(rd, 0xEE, 32768u);
    CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS + 100u) ==
          (int)(2u * CS + 100u));
    CHECK(rd[CS] == 0u);                  /* the part of the hole not written */
    CHECK(memcmp(rd + CS + 100u, tail, 50u) == 0);
    CHECK(rd[CS + 150u] == 0u);
    CHECK(memcmp(rd, src, CS) == 0);
    CHECK(memcmp(rd + 2u * CS, tail, 100u) == 0);
  }

  /* ---- 4. everything survives a remount -------------------------------- */
  CHECK(ntfs_sync(&fs) == 0);
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(data_size_of(rec) == 2u * CS + 100u);
  CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
  CHECK(at.alloc_size == 3u * CS);
  CHECK(at.n_runs == 3u);
  CHECK(at.runs[0].sparse == 0u);
  CHECK(at.runs[1].sparse == 0u);
  kfree(at.value);
  memset(rd, 0xEE, 32768u);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS + 100u) ==
        (int)(2u * CS + 100u));
  CHECK(memcmp(rd + CS + 100u, tail, 50u) == 0);
  CHECK(memcmp(rd + 2u * CS, tail, 100u) == 0);
  CHECK(rd[CS] == 0u);

  /* ---- 5. unlinking gives back the clusters it owns, not the hole ------ */
  free2 = free_clusters();
  CHECK(ntfs_unlink(&fs, fs.root_record, "sp.bin") == 0);
  CHECK(free_clusters() == free2 + 3u);

  printf("ntfs sparse append selftest: %u checks, %u failures\n", checks,
         failures);
  return failures == 0u ? 0 : 1;
}
