/* Host-side check that the size of a file's data stream reaches the places a
 * listing reads it from.
 *
 * $DATA's data_size is what this driver's own reads use, and the previous batch
 * made a write grow it. Two other copies of the same number exist: the record's
 * unnamed $FILE_NAME (offsets +0x28 allocated, +0x30 real) and the FILE_NAME key
 * copied into the parent directory's index entry. Neither followed a write, so a
 * file created with 10 bytes and then written to 300 kept reporting 10 in a
 * listing - and a file created empty and written to 100 read as 0 bytes from
 * Windows, which lists from that copy.
 *
 * The parent index is patched in place (sizes only grow, so the entry keeps its
 * length and the sorted order is untouched); a directory whose tree has more
 * than one INDX record is refused with a warning rather than half-updated.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u
#define RESIDENT_END  300u
#define BIG_START     4100u
#define BIG_END       6000u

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

/* The sizes in the record's own unnamed $FILE_NAME. */
static void fn_sizes(UINT32 rec, UINT64 *alloc, UINT64 *real, UINT32 *parent) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 off;
  UINT32 used;

  *alloc = 0u;
  *real = 0u;
  *parent = 0u;
  memset(buf, 0, sizeof(buf));
  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return;
  }
  off = ntf_le16(buf + 0x14);
  used = ntf_le32(buf + 0x18);
  if (used > NTFS_RECORD_SIZE) {
    return;
  }
  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + off);
    UINT32 len = ntf_le32(buf + off + 4);
    if (t == 0xFFFFFFFFu || len < NTFS_ATTR_HDR) {
      break;
    }
    if (t == 0x30u && buf[off + 9] == 0u) {
      UINT32 voff = off + ntf_le16(buf + off + 0x14);
      *parent = (UINT32)ntf_le64(buf + voff);
      *alloc = ntf_le64(buf + voff + 0x28);
      *real = ntf_le64(buf + voff + 0x30);
      return;
    }
    off += len;
  }
}

typedef struct {
  const char *name;
  UINT64      size;
  UINT32      count;
} probe_t;

static int probe_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                    UINT64 size) {
  probe_t *p = (probe_t *)arg;

  (void)rec;
  (void)is_dir;
  if (strcmp(name, p->name) == 0) {
    p->size = size;
    p->count++;
  }
  return 0;
}

/* The size in the index entry a listing of `dir` would report for `name`. */
static UINT64 index_size(UINT32 dir, const char *name, UINT32 *count) {
  probe_t p;

  p.name = name;
  p.size = 0u;
  p.count = 0u;
  if (ntf_index_walk(&fs, dir, probe_cb, &p) != 0) {
    return 0u;
  }
  if (count != NULL) {
    *count = p.count;
  }
  return p.size;
}

int main(void) {
  blkdev_t dev;
  UINT8   *big;
  UINT8   *rd;
  UINT64   size = 0u;
  UINT64   alloc, real;
  UINT32   rec, parent;
  UINT32   n;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  big = (UINT8 *)malloc(BIG_END);
  rd = (UINT8 *)malloc(BIG_END + 1u);
  CHECK(big != NULL);
  CHECK(rd != NULL);
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(fs.cluster_size > 4096u / 2u); /* 4 KiB clusters: BIG_END spans two */

  /* ---- 1. resident file grown in place -------------------------------- */
  rec = ntfs_create_with_data(&fs, fs.root_record, "r.txt",
                              (const UINT8 *)"0123456789", 10u);
  CHECK(rec != 0u);
  fn_sizes(rec, &alloc, &real, &parent);
  CHECK(parent == fs.root_record);
  CHECK(real == 10u);
  CHECK(index_size(fs.root_record, "r.txt", NULL) == 10u);

  memset(rd, 'x', RESIDENT_END);
  CHECK(ntfs_data_write(&fs, rec, 0u, rd, RESIDENT_END) == (int)RESIDENT_END);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == RESIDENT_END);
  fn_sizes(rec, &alloc, &real, &parent);
  if (real != RESIDENT_END) {
    fprintf(stderr, "resident $FILE_NAME real=%llu\n",
            (unsigned long long)real);
  }
  CHECK(real == RESIDENT_END);
  CHECK(alloc >= RESIDENT_END);
  CHECK(index_size(fs.root_record, "r.txt", NULL) == RESIDENT_END);

  /* A write inside the current length must not shrink either copy. */
  CHECK(ntfs_data_write(&fs, rec, 0u, "0123456789", 10u) == 10);
  fn_sizes(rec, &alloc, &real, &parent);
  CHECK(real == RESIDENT_END);
  CHECK(index_size(fs.root_record, "r.txt", NULL) == RESIDENT_END);

  /* ---- 2. non-resident file grown inside its allocation ---------------- */
  memset(big, 'y', BIG_END);
  rec = ntfs_create_with_data(&fs, fs.root_record, "n.bin", big, BIG_START);
  CHECK(rec != 0u);
  CHECK(ntfs_data_write(&fs, rec, 0u, big, BIG_END) == (int)BIG_END);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == BIG_END);
  fn_sizes(rec, &alloc, &real, &parent);
  if (real != BIG_END) {
    fprintf(stderr, "non-resident $FILE_NAME real=%llu alloc=%llu\n",
            (unsigned long long)real, (unsigned long long)alloc);
  }
  CHECK(real == BIG_END);
  CHECK(alloc == 2u * fs.cluster_size);
  CHECK(index_size(fs.root_record, "n.bin", NULL) == BIG_END);

  /* ---- 3. a file created inside a subdirectory ------------------------ */
  {
    UINT32 sub = ntfs_mkdir(&fs, fs.root_record, "sub");
    UINT32 kid;

    CHECK(sub != 0u);
    kid = ntfs_create_with_data(&fs, sub, "s.bin", (const UINT8 *)"abc", 3u);
    CHECK(kid != 0u);
    CHECK(ntfs_data_write(&fs, kid, 0u, rd, 400u) == 400);
    fn_sizes(kid, &alloc, &real, &parent);
    CHECK(parent == sub);
    CHECK(real == 400u);
    /* The entry lives in the subdirectory, not in the root. */
    CHECK(index_size(sub, "s.bin", &n) == 400u);
    CHECK(n == 1u);
    CHECK(index_size(fs.root_record, "s.bin", &n) == 0u);
    CHECK(n == 0u);
  }

  /* ---- 4. the numbers survive a remount ------------------------------- */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0);
  CHECK(size == BIG_END);
  fn_sizes(rec, &alloc, &real, &parent);
  CHECK(real == BIG_END);
  CHECK(index_size(fs.root_record, "n.bin", NULL) == BIG_END);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, BIG_END) == (int)BIG_END);
  CHECK(rd[0] == 'y');
  CHECK(rd[BIG_END - 1u] == 'y');

  printf("ntfs size sync selftest: %u checks, %u failures\n", checks,
         failures);
  return failures == 0u ? 0 : 1;
}
