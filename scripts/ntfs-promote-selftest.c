/* Host-side check for taking a file out of its MFT record when it grows.
 *
 * A file created with up to 700 bytes keeps $DATA resident: the content lives
 * inside the record, with room reserved for the first writes. Past that room
 * ntfs_data_write() answered -1 and the file could never grow again - a
 * 700-byte file could never become 701, `cp` of something larger onto it
 * failed, and an appending program lost everything after the resident limit.
 *
 * The fix converts the attribute to non-resident: clusters are claimed, the
 * resident value and the new bytes laid into them (the rest zeroed, so a hole
 * reads as zeros), and the record rewritten with a runlist last. On failure
 * the clusters are returned and the file keeps its old size and content.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB, 2048 clusters */
#define SECTOR        512u
#define RESIDENT_MAX  700u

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

static UINT64 data_size_of(UINT32 rec) {
  UINT64 s = ~(UINT64)0u;

  (void)ntfs_data_size(&fs, rec, &s);
  return s;
}

/* The $FILE_NAME value inside the record repeats the size (0x28 allocated,
 * 0x30 real); a listing reads that copy, not $DATA. */
static int fn_sizes(UINT32 rec, UINT64 *alloc, UINT64 *real) {
  UINT8  rbuf[NTFS_RECORD_SIZE];
  UINT32 o, used;

  if (ntfs_record_read(&fs, rec, rbuf) != 0) {
    return -1;
  }
  used = ntf_le32(rbuf + 0x18);
  o = ntf_rec_attr_off(rbuf);
  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(rbuf + o);
    UINT32 l = ntf_le32(rbuf + o + 4);
    UINT32 voff, vlen;

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_FILE_NAME && rbuf[o + 8] == 0u) {
      voff = ntf_le16(rbuf + o + 0x14);
      vlen = ntf_le32(rbuf + o + 0x10);
      if (voff < NTFS_ATTR_HDR || voff + 0x38u > l || vlen < 0x38u) {
        return -1;
      }
      *alloc = ntf_le64(rbuf + o + voff + 0x28);
      *real = ntf_le64(rbuf + o + voff + 0x30);
      return 0;
    }
    o += l;
  }
  return -1;
}

static int resident_of(UINT32 rec) {
  ntfs_attr_t at;
  int         r;

  if (ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) != 0) {
    return -1;
  }
  r = at.non_resident ? 0 : 1;
  kfree(at.value);
  return r;
}

/* The unnamed $DATA attribute inside a raw MFT record. */
static UINT8 *raw_data_attr(UINT8 *rbuf) {
  UINT32 used = ntf_le32(rbuf + 0x18);
  UINT32 o = ntf_rec_attr_off(rbuf);

  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(rbuf + o);
    UINT32 l = ntf_le32(rbuf + o + 4);

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_DATA && rbuf[o + 9] == 0u) {
      return rbuf + o;
    }
    o += l;
  }
  return NULL;
}

int main(void) {
  blkdev_t dev;
  UINT8   *src;
  UINT8   *rd;
  UINT64   free0, free1, free2, free3;
  UINT64   al = 0u, re = 0u;
  UINT32   a, b, c, d;
  UINT32   i;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(65536u);
  rd = (UINT8 *)malloc(65536u);
  CHECK(src != NULL && rd != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_size == 4096u);
  free0 = free_clusters();
  CHECK(free0 > 100u && free0 < fs.cluster_count);

  for (i = 0u; i < 65536u; i++) {
    src[i] = (UINT8)((i * 17u + 3u) & 0xFFu);
  }

  /* ---- 1. a 700-byte file grows past the record ------------------------ */
  a = ntfs_create_with_data(&fs, fs.root_record, "a.txt", src, RESIDENT_MAX);
  CHECK(a != 0u);
  CHECK(resident_of(a) == 1); /* still inside the record */
  free1 = free_clusters();
  CHECK(free1 == free0); /* a resident value costs no clusters */
  CHECK(data_size_of(a) == RESIDENT_MAX);

  CHECK(ntfs_data_write(&fs, a, RESIDENT_MAX, src + RESIDENT_MAX, 300u) == 300);
  CHECK(data_size_of(a) == 1000u);
  CHECK(resident_of(a) == 0); /* out of the record now */
  free2 = free_clusters();
  if (free2 != free1 - 1u) {
    fprintf(stderr, "clusters: free1=%llu free2=%llu\n",
            (unsigned long long)free1, (unsigned long long)free2);
  }
  CHECK(free2 == free1 - 1u); /* 1000 bytes: one cluster */
  {
    ntfs_attr_t at;

    CHECK(ntfs_attr_load(&fs, a, NTFS_AT_DATA, &at) == 0);
    CHECK(at.non_resident);
    CHECK(at.alloc_size == fs.cluster_size);
    CHECK(at.n_runs == 1u);
    kfree(at.value);
  }
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, a, 0u, rd, 1000u) == 1000);
  CHECK(memcmp(rd, src, 1000u) == 0);
  /* The copy a listing reads must say 1000, not the 700 it was created with. */
  CHECK(fn_sizes(a, &al, &re) == 0);
  CHECK(re == 1000u);
  CHECK(al >= 1000u);

  /* ---- 2. the converted file keeps growing through the normal path ----- */
  CHECK(ntfs_data_write(&fs, a, 5000u, src + 5000u, 100u) == 100);
  CHECK(data_size_of(a) == 5100u);
  CHECK(free_clusters() == free2 - 1u); /* second cluster */
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, a, 0u, rd, 5100u) == 5100);
  CHECK(memcmp(rd, src, 1000u) == 0);
  for (i = 1000u; i < 5000u; i++) {
    if (rd[i] != 0u) {
      fprintf(stderr, "hole byte %u = %02x\n", i, rd[i]);
      break;
    }
  }
  CHECK(i == 5000u); /* gap between the old end and the write reads zero */
  CHECK(memcmp(rd + 5000u, src + 5000u, 100u) == 0);

  /* ---- 3. convert a 10-byte file with a write far past its end --------- */
  b = ntfs_create_with_data(&fs, fs.root_record, "b.txt", src, 10u);
  CHECK(b != 0u);
  CHECK(ntfs_data_write(&fs, b, 4000u, src + 4000u, 50u) == 50);
  CHECK(data_size_of(b) == 4050u);
  CHECK(resident_of(b) == 0);
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, b, 0u, rd, 4050u) == 4050);
  CHECK(memcmp(rd, src, 10u) == 0);
  for (i = 10u; i < 4000u; i++) {
    if (rd[i] != 0u) {
      fprintf(stderr, "hole2 byte %u = %02x\n", i, rd[i]);
      break;
    }
  }
  CHECK(i == 4000u);
  CHECK(memcmp(rd + 4000u, src + 4000u, 50u) == 0);

  /* ---- 4. a write the volume cannot hold leaves the file alone --------- */
  c = ntfs_create_with_data(&fs, fs.root_record, "c.txt", src, RESIDENT_MAX);
  CHECK(c != 0u);
  {
    UINT64 freeb = free_clusters();

    /* Twenty megabytes of clusters on an 8 MiB volume: allocation refuses, and
     * nothing about the resident file may change. */
    CHECK(ntfs_data_write(&fs, c, 20u * 1024u * 1024u, src, 1u) == -1);
    CHECK(data_size_of(c) == RESIDENT_MAX);
    CHECK(resident_of(c) == 1);
    CHECK(free_clusters() == freeb);
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, c, 0u, rd, RESIDENT_MAX) == (int)RESIDENT_MAX);
    CHECK(memcmp(rd, src, RESIDENT_MAX) == 0);
  }

  /* ---- 5. a write that still fits the record does not convert ---------- */
  d = ntfs_create_with_data(&fs, fs.root_record, "d.txt", src, 10u);
  CHECK(d != 0u);
  CHECK(ntfs_data_write(&fs, d, 10u, src + 10u, 400u) == 400);
  CHECK(resident_of(d) == 1); /* 410 bytes still fit the reserved room */
  CHECK(data_size_of(d) == 410u);
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, d, 0u, rd, 410u) == 410);
  CHECK(memcmp(rd, src, 410u) == 0);

  /* ---- 6. deleting a converted file gives its cluster back ------------- */
  free3 = free_clusters();
  CHECK(ntfs_unlink(&fs, fs.root_record, "b.txt") == 0);
  CHECK(free_clusters() == free3 + 1u);
  /* free2 counted one cluster for a; the append in step 2 and the conversion
   * of b took one each. */
  CHECK(free3 == free2 - 2u);

  /* ---- 7. the converted files survive a remount ------------------------ */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(resident_of(a) == 0);
  CHECK(data_size_of(a) == 5100u);
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, a, 0u, rd, 5100u) == 5100);
  CHECK(memcmp(rd, src, 1000u) == 0);
  CHECK(memcmp(rd + 5000u, src + 5000u, 100u) == 0);
  CHECK(rd[1000] == 0u);
  CHECK(rd[4000] == 0u);
  CHECK(data_size_of(c) == RESIDENT_MAX);
  memset(rd, 0xEE, 65536u);
  CHECK(ntfs_data_read(&fs, c, 0u, rd, RESIDENT_MAX) == (int)RESIDENT_MAX);
  CHECK(memcmp(rd, src, RESIDENT_MAX) == 0);

  /* ---- 8. a file created empty leaves the record on its first write ---- */
  {
    UINT64 freeb = free_clusters();
    UINT32 e = ntfs_create_with_data(&fs, fs.root_record, "e.txt", NULL, 0u);

    CHECK(e != 0u);
    CHECK(data_size_of(e) == 0u);
    CHECK(resident_of(e) == 1); /* an empty value lives in the record */
    CHECK(ntfs_data_write(&fs, e, 0u, src, 5000u) == 5000);
    CHECK(data_size_of(e) == 5000u);
    CHECK(resident_of(e) == 0);
    CHECK(free_clusters() == freeb - 2u); /* 5000 bytes: two clusters */
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, e, 0u, rd, 5000u) == 5000);
    CHECK(memcmp(rd, src, 5000u) == 0);
    ntfs_unmount(&fs);
    CHECK(ntfs_mount(&fs, &dev) == 0);
    CHECK(data_size_of(e) == 5000u);
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, e, 0u, rd, 5000u) == 5000);
    CHECK(memcmp(rd, src, 5000u) == 0);
  }

  /* ---- 9. a write past the end zeroes the resident record slack -------- */
  {
    UINT32 g = ntfs_create_with_data(&fs, fs.root_record, "gap.txt", src, 10u);
    UINT8  rbuf[NTFS_RECORD_SIZE];
    UINT8 *ap;
    UINT32 vlen, voff, alen;

    CHECK(g != 0u);
    CHECK(ntfs_record_read(&fs, g, rbuf) == 0);
    ap = raw_data_attr(rbuf);
    CHECK(ap != NULL && ap[8] == 0u && ap[9] == 0u);
    vlen = ntf_le32(ap + 0x10);
    voff = ntf_le16(ap + 0x14);
    alen = ntf_le32(ap + 4);
    CHECK(vlen == 10u);
    CHECK(voff >= NTFS_ATTR_HDR && voff < alen);
    CHECK(alen - voff > 320u);
    /* What an MFT entry reused from an older file can still hold in slack. */
    memset(ap + voff + vlen, 0xA5, alen - voff - vlen);
    CHECK(ntfs_record_write(&fs, g, rbuf) == 0);
    CHECK(ntfs_data_write(&fs, g, 300u, src + 300u, 20u) == 20);
    CHECK(data_size_of(g) == 320u);
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, g, 0u, rd, 320u) == 320);
    CHECK(memcmp(rd, src, 10u) == 0);
    for (i = 10u; i < 300u; i++) {
      if (rd[i] != 0u) {
        fprintf(stderr, "resident gap byte %u = %02x\n", i, rd[i]);
        break;
      }
    }
    CHECK(i == 300u);
    CHECK(memcmp(rd + 300u, src + 300u, 20u) == 0);
  }

  /* ---- 10. the same hole inside already allocated clusters reads zero -- */
  {
    UINT32 h = ntfs_create_with_data(&fs, fs.root_record, "gap2.txt", src,
                                     5000u);
    UINT8  rbuf[NTFS_RECORD_SIZE];
    UINT8 *ap;

    CHECK(h != 0u);
    CHECK(resident_of(h) == 0);
    CHECK(ntfs_record_read(&fs, h, rbuf) == 0);
    ap = raw_data_attr(rbuf);
    CHECK(ap != NULL && ap[8] != 0u && ap[9] == 0u);
    CHECK(ntf_le64(ap + 0x28) == 8192u); /* two clusters allocated */
    /* A preallocated tail: data_size says 1000 while the clusters still hold
     * the bytes the file had before.  The next write jumps past that tail. */
    ntf_st64(ap + 0x30, 1000u);
    ntf_st64(ap + 0x38, 1000u);
    CHECK(ntfs_record_write(&fs, h, rbuf) == 0);
    CHECK(ntfs_data_write(&fs, h, 9000u, src + 9000u, 16u) == 16);
    CHECK(data_size_of(h) == 9016u);
    memset(rd, 0xEE, 65536u);
    CHECK(ntfs_data_read(&fs, h, 0u, rd, 9016u) == 9016);
    CHECK(memcmp(rd, src, 1000u) == 0);
    for (i = 1000u; i < 9000u; i++) {
      if (rd[i] != 0u) {
        fprintf(stderr, "allocated gap byte %u = %02x\n", i, rd[i]);
        break;
      }
    }
    CHECK(i == 9000u);
    CHECK(memcmp(rd + 9000u, src + 9000u, 16u) == 0);
  }

  printf("ntfs promote selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
