/* Host-side check for appending to a non-resident NTFS file.
 *
 * ntfs_data_write() answered -1 for any write past $DATA's alloc_size, so a
 * file could be created with content but never appended to: `cp` of something
 * larger, `cat >> file`, or a program growing its own output all failed once
 * the last allocated cluster was full, with the data already on disk for the
 * part that fit.
 *
 * The fix claims clusters, rewrites the record's runlist with the new extent
 * (zeroing it first so the gap between the old end and the write reads as
 * zeros), and only then writes the bytes. If the record cannot hold the
 * longer runlist, or the volume has no contiguous room, the clusters are
 * given back and the write fails without changing the file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB, 2048 clusters */
#define SECTOR        512u
#define START_LEN     5000u
#define ONE_CLUSTER   8192u
#define TAIL          100u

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

int main(void) {
  blkdev_t dev;
  UINT8   *src;
  UINT8   *rd;
  UINT8   *huge;
  UINT64   free0, free1, free2, free3;
  UINT32   a, b;
  UINT32   i;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(65536u);
  rd = (UINT8 *)malloc(65536u);
  huge = (UINT8 *)malloc(16u * 1024u * 1024u);
  CHECK(src != NULL && rd != NULL && huge != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_size == 4096u);
  free0 = free_clusters();
  CHECK(free0 > 100u && free0 < fs.cluster_count);

  for (i = 0u; i < 65536u; i++) {
    src[i] = (UINT8)((i * 13u + 5u) & 0xFFu);
  }

  /* ---- 1. append right after the last allocated cluster ---------------- */
  a = ntfs_create_with_data(&fs, fs.root_record, "a.bin", src, START_LEN);
  CHECK(a != 0u);
  free1 = free_clusters();
  CHECK(free1 == free0 - 2u); /* 5000 bytes: two clusters */
  CHECK(data_size_of(a) == START_LEN);

  CHECK(ntfs_data_write(&fs, a, ONE_CLUSTER, src + ONE_CLUSTER, TAIL) ==
        (int)TAIL);
  CHECK(data_size_of(a) == ONE_CLUSTER + TAIL);
  free2 = free_clusters();
  if (free2 != free1 - 1u) {
    fprintf(stderr, "clusters: free1=%llu free2=%llu\n",
            (unsigned long long)free1, (unsigned long long)free2);
  }
  CHECK(free2 == free1 - 1u);
  {
    ntfs_attr_t at;

    CHECK(ntfs_attr_load(&fs, a, NTFS_AT_DATA, &at) == 0);
    CHECK(at.alloc_size == 3u * fs.cluster_size);
    CHECK(at.n_runs >= 1u);
    kfree(at.value);
  }
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, a, 0u, rd, ONE_CLUSTER + TAIL) ==
        (int)(ONE_CLUSTER + TAIL));
  CHECK(memcmp(rd, src, START_LEN) == 0);
  for (i = START_LEN; i < ONE_CLUSTER; i++) {
    if (rd[i] != 0u) {
      fprintf(stderr, "hole byte %u = %02x\n", i, rd[i]);
      break;
    }
  }
  CHECK(i == ONE_CLUSTER); /* the gap reads as zeros, not as old disk data */
  CHECK(memcmp(rd + ONE_CLUSTER, src + ONE_CLUSTER, TAIL) == 0);

  /* ---- 2. one write that needs several new clusters -------------------- */
  b = ntfs_create_with_data(&fs, fs.root_record, "b.bin", src, 1000u);
  CHECK(b != 0u);
  CHECK(ntfs_data_write(&fs, b, 0u, src, 20000u) == 20000);
  CHECK(data_size_of(b) == 20000u);
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, b, 0u, rd, 20000u) == 20000);
  CHECK(memcmp(rd, src, 20000u) == 0);

  /* ---- 3. deleting the grown file gives every cluster back ------------- */
  free3 = free_clusters();
  CHECK(ntfs_unlink(&fs, fs.root_record, "b.bin") == 0);
  CHECK(free_clusters() == free3 + 5u); /* 20000 bytes: five clusters */
  CHECK(free_clusters() == free0 - 3u);

  /* ---- 4. a write the volume cannot hold changes nothing --------------- */
  {
    UINT64 before = data_size_of(a);
    UINT64 freeb = free_clusters();

    /* 16 MiB into an 8 MiB volume: no contiguous run can satisfy it. */
    CHECK(ntfs_data_write(&fs, a, 0u, huge, 16u * 1024u * 1024u) == -1);
    CHECK(data_size_of(a) == before);
    CHECK(free_clusters() == freeb);
  }

  /* ---- 5. appending into a fragmented volume ---------------------------
   * The allocator is only ever asked for one contiguous run by the old code,
   * so a volume whose free space is single clusters said "no free clusters"
   * while the bytes still fit. Fill the volume around two isolated holes and
   * append across both. */
  {
    UINT32 t2, pad1, pad2, hole1, hole2, fill;
    UINT64 cs = fs.cluster_size;
    UINT64 freec, before;

    freec = free_clusters();
    CHECK(freec > 8u && cs == 4096u);
    /* t2 takes the first free cluster; the small files after it take theirs,
     * so the clusters handed out here are consecutive. */
    t2 = ntfs_create_with_data(&fs, fs.root_record, "t2.bin", src, 1000u);
    CHECK(t2 != 0u);
    CHECK(ntfs_data_write(&fs, t2, 0u, src, (UINT32)cs) == (int)cs);
    pad1 = ntfs_create_with_data(&fs, fs.root_record, "pad1.bin", src, 1000u);
    hole1 = ntfs_create_with_data(&fs, fs.root_record, "hole1.bin", src, 1000u);
    pad2 = ntfs_create_with_data(&fs, fs.root_record, "pad2.bin", src, 1000u);
    hole2 = ntfs_create_with_data(&fs, fs.root_record, "hole2.bin", src, 1000u);
    CHECK(pad1 != 0u && hole1 != 0u && pad2 != 0u && hole2 != 0u);
    CHECK(free_clusters() == freec - 5u);

    /* Everything that is left goes into one file, so the only holes left on
     * the volume are the two we punch next. */
    fill = ntfs_creat(&fs, fs.root_record, "fill.bin");
    CHECK(fill != 0u);
    freec = free_clusters();
    CHECK(freec > 4u);
    CHECK(ntfs_data_write(&fs, fill, 0u, huge, (UINT32)(freec * cs)) ==
          (int)(freec * cs));
    CHECK(free_clusters() == 0u);
    CHECK(ntfs_unlink(&fs, fs.root_record, "hole1.bin") == 0);
    CHECK(ntfs_unlink(&fs, fs.root_record, "hole2.bin") == 0);
    CHECK(free_clusters() == 2u); /* two single clusters, nothing contiguous */

    before = data_size_of(t2);
    CHECK(before == cs);
    /* Two more clusters cannot come from one run any more. */
    CHECK(ntfs_data_write(&fs, t2, cs, src, (UINT32)(cs + 500u)) ==
          (int)(cs + 500u));
    CHECK(data_size_of(t2) == 2u * cs + 500u);
    CHECK(free_clusters() == 0u);
    {
      ntfs_attr_t at2;

      CHECK(ntfs_attr_load(&fs, t2, NTFS_AT_DATA, &at2) == 0);
      CHECK(at2.alloc_size == 3u * cs);
      CHECK(at2.n_runs >= 3u); /* one run per cluster, none contiguous */
      kfree(at2.value);
    }
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, t2, 0u, rd, (UINT32)(2u * cs + 500u)) ==
          (int)(2u * cs + 500u));
    CHECK(memcmp(rd, src, (size_t)cs) == 0);
    CHECK(memcmp(rd + cs, src, (size_t)(cs + 500u)) == 0);

    /* Surviving a remount proves the multi-run runlist landed in the record. */
    ntfs_unmount(&fs);
    CHECK(ntfs_mount(&fs, &dev) == 0);
    CHECK(data_size_of(t2) == 2u * cs + 500u);
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, t2, 0u, rd, (UINT32)(2u * cs + 500u)) ==
          (int)(2u * cs + 500u));
    CHECK(memcmp(rd + cs, src, (size_t)(cs + 500u)) == 0);
    /* Unlinking gives all three clusters back. */
    CHECK(ntfs_unlink(&fs, fs.root_record, "t2.bin") == 0);
    CHECK(free_clusters() == 3u);

    /* A grow the volume cannot cover must hand back the clusters it did take
     * and leave the file alone - with three single holes and a four-cluster
     * gap needed, the run has to be rolled back half way. */
    {
      UINT64 sizeb = data_size_of(pad2);
      ntfs_attr_t atb;

      CHECK(ntfs_attr_load(&fs, pad2, NTFS_AT_DATA, &atb) == 0);
      CHECK(atb.n_runs == 1u);
      kfree(atb.value);
      CHECK(ntfs_data_write(&fs, pad2, cs, src, (UINT32)(4u * cs)) == -1);
      CHECK(data_size_of(pad2) == sizeb);
      CHECK(free_clusters() == 3u); /* nothing leaked, nothing taken */
      CHECK(ntfs_attr_load(&fs, pad2, NTFS_AT_DATA, &atb) == 0);
      CHECK(atb.n_runs == 1u);
      CHECK(atb.alloc_size == cs);
      kfree(atb.value);
    }
  }

  /* ---- 6. the grown file survives a remount ---------------------------- */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(data_size_of(a) == ONE_CLUSTER + TAIL);
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, a, 0u, rd, ONE_CLUSTER + TAIL) ==
        (int)(ONE_CLUSTER + TAIL));
  CHECK(memcmp(rd, src, START_LEN) == 0);
  CHECK(memcmp(rd + ONE_CLUSTER, src + ONE_CLUSTER, TAIL) == 0);
  CHECK(rd[START_LEN] == 0u);

  printf("ntfs append selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
