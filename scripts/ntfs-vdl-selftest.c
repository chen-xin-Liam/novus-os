/* Host-side check for the valid data length (VDL) of a non-resident NTFS file.
 *
 * `$DATA` carries two sizes: data_size at header 0x30 and the initialized size
 * (VDL) at 0x38. Everything between them belongs to the file but was never
 * written - the clusters hold whatever was on the medium before they were
 * allocated. NTFS defines that range as zeros, and Windows produces it: a
 * download resumed in the middle, SetFileValidData, a stream a writer resized
 * without touching the tail.
 *
 * This driver only ever wrote VDL == data_size, but it never *read* 0x38, so on
 * a volume written by Windows the reserved tail came back as stale cluster
 * contents - a freed file's body or another file's data, handed out as the
 * contents of the file. The read path now stops decoding at the valid length
 * and answers zeros past it, and a write that grows the valid length first
 * zeroes the range it is about to initialize, so the write half cannot publish
 * the stale bytes either.
 *
 * The fixture plants 0xA5 over the second cluster of the file, which is exactly
 * what the old read returned.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB, 2048 clusters of 4 KiB */
#define SECTOR        512u
#define CS            4096u
#define SPB           (CS / SECTOR)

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

/* Byte offset of the file's non-resident $DATA attribute inside its record. */
static UINT32 data_attr_off(const UINT8 *buf) {
  UINT32 used = ntf_le32(buf + 0x18);
  UINT32 o = ntf_rec_attr_off(buf);

  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + o);
    UINT32 l = ntf_le32(buf + o + 4);

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_DATA && buf[o + 8] != 0u) {
      return o;
    }
    o += l;
  }
  return 0u;
}

/* Publish a valid data length the way a Windows volume would carry one. */
static int set_vdl(UINT32 rec, UINT64 vdl) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 off_a;

  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return -1;
  }
  off_a = data_attr_off(buf);
  if (off_a == 0u) {
    fprintf(stderr, "fixture: no non-resident $DATA\n");
    return -1;
  }
  ntf_st64(buf + off_a + 0x38, vdl);
  return ntfs_record_write(&fs, rec, buf);
}

/* LCN of the file's first cluster, so the fixture can dirty the tail. */
static UINT64 first_lcn(UINT32 rec) {
  ntfs_attr_t at;
  UINT64      lcn;

  if (ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) != 0 || at.n_runs == 0u) {
    return ~(UINT64)0u;
  }
  lcn = at.runs[0].lcn;
  kfree(at.value);
  return lcn;
}

static UINT64 size_of(UINT32 rec) {
  UINT64 s = ~(UINT64)0u;

  (void)ntfs_data_size(&fs, rec, &s);
  return s;
}

/* The medium bytes an uninitialized tail would expose. */
static void plant_stale(UINT64 lcn, UINT32 clusters) {
  UINT8 blob[CS];
  UINT32 i;

  for (i = 0u; i < CS; i++) {
    blob[i] = (UINT8)(0xA5u ^ (UINT8)(i * 7u));
  }
  for (i = 0u; i < clusters; i++) {
    (void)blkdev_write(fs.dev, (lcn + i) * SPB, SPB, blob);
  }
}

static int all_zero(const UINT8 *p, UINT32 n) {
  UINT32 i;

  for (i = 0u; i < n; i++) {
    if (p[i] != 0u) {
      fprintf(stderr, "byte %u = %02x (expected 0)\n", i, p[i]);
      return 0;
    }
  }
  return 1;
}

int main(void) {
  blkdev_t dev;
  UINT8   *src;
  UINT8   *rd;
  UINT8   *t;
  UINT32   rec;
  UINT32   i;
  UINT64   lcn;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(2u * CS);
  rd = (UINT8 *)malloc(4u * CS);
  t = (UINT8 *)malloc(64u);
  CHECK(src != NULL && rd != NULL && t != NULL);
  if (src == NULL || rd == NULL || t == NULL) {
    return 1;
  }
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  for (i = 0u; i < 2u * CS; i++) {
    src[i] = (UINT8)((i * 13u + 5u) & 0xFFu);
  }
  for (i = 0u; i < 64u; i++) {
    t[i] = (UINT8)(0x3Cu ^ (UINT8)i);
  }

  /* ---- A. a reserved tail reads as zeros, not as the medium ------------- */
  rec = ntfs_create_with_data(&fs, fs.root_record, "v1.bin", src, 2u * CS);
  CHECK(rec != 0u);
  CHECK(size_of(rec) == 2u * CS);
  lcn = first_lcn(rec);
  CHECK(lcn != ~(UINT64)0u);
  plant_stale(lcn + 1u, 1u);          /* what the second cluster held before */
  CHECK(set_vdl(rec, CS) == 0);       /* the file owns 2 clusters, 1 written */
  CHECK(size_of(rec) == 2u * CS);     /* the size does not move: only VDL */

  memset(rd, 0xEE, 2u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS) == (int)(2u * CS));
  CHECK(memcmp(rd, src, CS) == 0);    /* written half is untouched */
  CHECK(all_zero(rd + CS, CS));       /* tail is zeros, not 0xA5 */

  /* A read that straddles the boundary splits at it. */
  memset(rd, 0xEE, 16u);
  CHECK(ntfs_data_read(&fs, rec, CS - 4u, rd, 8u) == 8);
  CHECK(memcmp(rd, src + CS - 4u, 4u) == 0);
  CHECK(all_zero(rd + 4u, 4u));

  /* A read entirely past the valid length answers zeros, not a refusal. */
  memset(rd, 0xEE, 32u);
  CHECK(ntfs_data_read(&fs, rec, CS + 100u, rd, 16u) == 16);
  CHECK(all_zero(rd, 16u));

  /* Past data_size there is still nothing: the size clamp keeps its meaning. */
  memset(rd, 0xEE, 16u);
  CHECK(ntfs_data_read(&fs, rec, 2u * CS, rd, 16u) == 0);

  /* ---- B. VDL 0: allocated but nothing written at all ------------------- */
  CHECK(set_vdl(rec, 0u) == 0);
  memset(rd, 0xEE, 2u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS) == (int)(2u * CS));
  CHECK(all_zero(rd, 2u * CS));

  /* ---- C. a corrupt VDL larger than data_size is clamped, not trusted --- */
  {
    UINT32 rec2 = ntfs_create_with_data(&fs, fs.root_record, "v2.bin", src,
                                        2u * CS);

    CHECK(rec2 != 0u);
    CHECK(set_vdl(rec2, 3u * CS) == 0);   /* 3 clusters "initialized", 2 stored */
    memset(rd, 0xEE, 2u * CS);
    CHECK(ntfs_data_read(&fs, rec2, 0u, rd, 2u * CS) == (int)(2u * CS));
    CHECK(memcmp(rd, src, 2u * CS) == 0); /* still the file's own bytes */
  }

  /* ---- D. a write into the reserved tail zeroes what it initializes ----- */
  CHECK(set_vdl(rec, CS) == 0);
  CHECK(ntfs_data_write(&fs, rec, CS + 8u, t, 4u) == 4);
  memset(rd, 0xEE, 2u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS) == (int)(2u * CS));
  CHECK(memcmp(rd, src, CS) == 0);
  CHECK(all_zero(rd + CS, 8u));            /* the gap before the write */
  CHECK(memcmp(rd + CS + 8u, t, 4u) == 0); /* the bytes just written */
  CHECK(all_zero(rd + CS + 12u, CS - 12u));/* still past the valid length */

  /* ---- E. the valid length survives a remount --------------------------- */
  CHECK(ntfs_sync(&fs) == 0);
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  rec = ntfs_lookup(&fs, fs.root_record, "v1.bin");
  CHECK(rec != 0u);
  {
    ntfs_attr_t at;

    CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
    CHECK(at.init_size == CS + 12u);  /* the write grew it by exactly 4 */
    CHECK(at.data_size == 2u * CS);
    kfree(at.value);
  }
  memset(rd, 0xEE, 2u * CS);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 2u * CS) == (int)(2u * CS));
  CHECK(memcmp(rd + CS + 8u, t, 4u) == 0);
  CHECK(all_zero(rd + CS + 12u, CS - 12u));

  printf("ntfs vdl selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
