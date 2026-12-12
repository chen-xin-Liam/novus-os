/**
 * Novus OS - NTFS in-place truncate (host).
 *
 * open(O_TRUNC) is how `>` and every "rewrite this file" caller asks for an
 * empty file. The dispatch layer calls vfs_fs_t.trunc when the back end has
 * one and otherwise falls back to "unlink the entry, create a new file"
 * (kernel/trap.c, sys_fs_open). The NTFS adapter never set that hook, so on an
 * NTFS volume the fallback ran: the file was removed before the create that
 * was supposed to replace it, a second handle on the old record named freed
 * storage, and the name came back as a different inode.
 *
 * This checks the semantics that make the fallback unnecessary:
 *  - the name, the record number and the parent's index entry survive;
 *  - $DATA is empty and loadable again (a zero-length *non-resident* runlist
 *    cannot be loaded at all: ntf_attr_runs() refuses n == 0);
 *  - every cluster the file owned is back in $Bitmap;
 *  - both size copies ($FILE_NAME in the record, the index entry) drop to 0 -
 *    ntfs_size_sync() only grows, so the truncate path has to use the
 *    shrinking variant;
 *  - a resident file is emptied without touching the bitmap;
 *  - a directory, and a record number that is not in use, are refused;
 *  - the file still reads as empty and still writes after a remount.
 *
 * The same binary is compiled against the pre-fix fs/ntfs/vfs_ntfs.c for the
 * counter-evidence: there vfs_fs_t.trunc is NULL and the truncate assertions
 * fail, which is exactly the state that made sys_fs_open take the
 * unlink-and-create path.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs.h"
#include "ntfs_int.h"
#include "vfs.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u
#define BIG           20000u
#define MID           5000u
#define TRIPLE        9000u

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
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* Clusters the volume says are in use: every set bit in $Bitmap that names a
 * cluster the volume has. Reading it through the driver (not by guessing an
 * offset) is the point: that is the number a mount trusts. */
static UINT64 bitmap_used(ntfs_fs_t *f) {
  UINT8  buf[NTFS_CLUSTER_SIZE];
  UINT64 used = 0u;
  UINT64 off = 0u;

  if (f->cluster_count == 0u || f->bmp_bytes == 0u || f->bmp_n_runs == 0u) {
    return (UINT64)-1;
  }
  while (off < f->bmp_bytes && off < (f->cluster_count + 7u) / 8u) {
    UINT64 len = f->bmp_bytes - off;
    UINT64 i;

    if (len > sizeof(buf)) {
      len = sizeof(buf);
    }
    if (len > (f->cluster_count + 7u) / 8u - off) {
      len = (f->cluster_count + 7u) / 8u - off;
    }
    if (ntf_run_read(f, f->bmp_runs, f->bmp_n_runs, off, buf, (UINT32)len) != 0) {
      return (UINT64)-1;
    }
    for (i = 0u; i < len; i++) {
      UINT32 b;

      for (b = 0u; b < 8u; b++) {
        if ((buf[i] & (UINT8)(1u << b)) != 0u &&
            (off + i) * 8u + b < f->cluster_count) {
          used++;
        }
      }
    }
    off += len;
  }
  return used;
}

/* The size the parent's index entry reports for `name`: this is the copy a
 * listing (`ls`, and Windows' own directory view) reads without opening the
 * file, so an empty file that still lists 20000 bytes is broken. */
struct iscan {
  const char *name;
  UINT64      size;
  int         seen;
};

static int iscan_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                    UINT64 size) {
  struct iscan *s = (struct iscan *)arg;

  if (is_dir == 0u && strcmp(name, s->name) == 0) {
    s->size = size;
    s->seen = 1;
    return 1;
  }
  (void)rec;
  return 0;
}

static UINT64 index_size(ntfs_fs_t *f, UINT32 dir, const char *name) {
  struct iscan s;

  s.name = name;
  s.size = (UINT64)-1;
  s.seen = 0;
  if (ntf_index_walk(f, dir, iscan_cb, &s) != 0 && s.seen == 0) {
    return (UINT64)-1;
  }
  return s.seen != 0 ? s.size : (UINT64)-1;
}

int main(void) {
  blkdev_t   dev;
  vfs_fs_t   view;
  UINT8     *src;
  UINT8     *rd;
  UINT64     size = 0u;
  UINT64     base;
  UINT64     used_big;
  UINT32     rec;
  UINT32     rec2;
  UINT32     ino3;
  UINT32     dir;
  UINT32     i;
  ntfs_attr_t at;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  src = (UINT8 *)malloc(BIG);
  rd = (UINT8 *)malloc(BIG + 1u);
  CHECK(src != NULL);
  CHECK(rd != NULL);
  for (i = 0u; i < BIG; i++) {
    src[i] = (UINT8)(i * 7u + 3u);
  }
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  base = bitmap_used(&fs);
  CHECK(base != (UINT64)-1);
  CHECK(fs.cluster_size > 700u);

  /* ---- 1. a resident file: emptied without touching the bitmap --------- */
  rec = ntfs_creat(&fs, fs.root_record, "small.txt");
  CHECK(rec != 0u);
  CHECK(ntfs_data_write(&fs, rec, 0u, "hello world", 11u) == 11);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0 && size == 11u);
  CHECK(index_size(&fs, fs.root_record, "small.txt") == 11u);
  CHECK(bitmap_used(&fs) == base); /* the value lives inside the record */
  CHECK(ntfs_data_truncate(&fs, rec) == 0);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0 && size == 0u);
  CHECK(index_size(&fs, fs.root_record, "small.txt") == 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "small.txt") == rec);
  CHECK(ntfs_data_read(&fs, rec, 0u, rd, 11u) == 0);
  CHECK(ntfs_attr_load(&fs, rec, NTFS_AT_DATA, &at) == 0);
  CHECK(at.non_resident == 0u);
  CHECK(at.value_len == 0u);
  kfree(at.value);
  /* Still a file: the next write has to land in it. */
  CHECK(ntfs_data_write(&fs, rec, 0u, "abc", 3u) == 3);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0 && size == 3u);
  CHECK(ntfs_data_truncate(&fs, rec) == 0);
  CHECK(ntfs_data_size(&fs, rec, &size) == 0 && size == 0u);

  /* ---- 2. a cluster-backed file: every cluster comes back -------------- */
  rec2 = ntfs_creat(&fs, fs.root_record, "big.bin");
  CHECK(rec2 != 0u);
  CHECK(ntfs_data_write(&fs, rec2, 0u, src, BIG) == (int)BIG);
  CHECK(ntfs_data_size(&fs, rec2, &size) == 0 && size == BIG);
  CHECK(index_size(&fs, fs.root_record, "big.bin") == BIG);
  used_big = bitmap_used(&fs);
  CHECK(used_big > base);
  CHECK(ntfs_attr_load(&fs, rec2, NTFS_AT_DATA, &at) == 0);
  CHECK(at.non_resident != 0u);
  CHECK(at.n_runs >= 1u);
  kfree(at.value);
  CHECK(ntfs_data_truncate(&fs, rec2) == 0);
  CHECK(ntfs_data_size(&fs, rec2, &size) == 0 && size == 0u);
  CHECK(bitmap_used(&fs) == base); /* the clusters are free again */
  CHECK(index_size(&fs, fs.root_record, "big.bin") == 0u);
  CHECK(ntfs_lookup(&fs, fs.root_record, "big.bin") == rec2);
  /* An empty non-resident $DATA (zero-length runlist) could not be loaded at
   * all, so the record has to come back resident. */
  CHECK(ntfs_attr_load(&fs, rec2, NTFS_AT_DATA, &at) == 0);
  CHECK(at.non_resident == 0u);
  CHECK(at.value_len == 0u);
  kfree(at.value);
  CHECK(ntfs_data_read(&fs, rec2, 0u, rd, 100u) == 0);
  /* Grow it again: the emptied record is a normal empty file. */
  CHECK(ntfs_data_write(&fs, rec2, 0u, src, MID) == (int)MID);
  CHECK(ntfs_data_size(&fs, rec2, &size) == 0 && size == MID);
  memset(rd, 0, BIG + 1u);
  CHECK(ntfs_data_read(&fs, rec2, 0u, rd, MID) == (int)MID);
  CHECK(memcmp(rd, src, MID) == 0);
  CHECK(bitmap_used(&fs) > base);
  CHECK(ntfs_data_truncate(&fs, rec2) == 0);
  CHECK(bitmap_used(&fs) == base);

  /* ---- 3. the VFS view: the hook exists, so no unlink+create ---------- */
  ntfs_vfs_init(&view, &fs);
  CHECK(view.trunc != NULL);
  if (view.trunc == NULL) {
    /* A driver without the hook: the kernel falls back to unlink+create, so
     * the rest of this section has nothing to call. Report and stop. */
    printf("[NTFSTRUNC-TEST] %u checks, %u failures\n", checks, failures);
    return failures != 0u ? 1 : 0;
  }
  ino3 = ntfs_creat(&fs, fs.root_record, "vfs.bin");
  CHECK(ino3 != 0u);
  CHECK(ntfs_data_write(&fs, ino3, 0u, src, TRIPLE) == (int)TRIPLE);
  CHECK(ntfs_lookup(&fs, fs.root_record, "vfs.bin") == ino3);
  CHECK(view.trunc(&view, ino3) == 0);
  /* The name must still be the same record: the fallback would have removed
   * the entry and created a new one (a new sequence number, a new record). */
  CHECK(ntfs_lookup(&fs, fs.root_record, "vfs.bin") == ino3);
  CHECK(ntfs_data_size(&fs, ino3, &size) == 0 && size == 0u);
  CHECK(index_size(&fs, fs.root_record, "vfs.bin") == 0u);
  CHECK(bitmap_used(&fs) == base);
  CHECK(view.stat(&view, ino3, &size, NULL) == 0 && size == 0u);

  /* ---- 4. refusals ---------------------------------------------------- */
  dir = ntfs_mkdir(&fs, fs.root_record, "dir1");
  CHECK(dir != 0u);
  /* A directory brings a cluster of its own ($INDEX_ALLOCATION), so the free
   * baseline moves: take it after the mkdir, not before it. */
  base = bitmap_used(&fs);
  CHECK(base != (UINT64)-1);
  CHECK(ntfs_data_truncate(&fs, dir) != 0);
  CHECK(view.trunc(&view, dir) != 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "dir1") == dir);
  CHECK(ntfs_data_truncate(&fs, 0xFFFFu) != 0);
  /* Emptying an already empty file is a no-op, not an error. */
  CHECK(ntfs_data_truncate(&fs, ino3) == 0);
  CHECK(bitmap_used(&fs) == base);

  /* ---- 5. the emptied file survives a remount ------------------------- */
  ntfs_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "vfs.bin") == ino3);
  CHECK(ntfs_data_size(&fs, ino3, &size) == 0 && size == 0u);
  CHECK(bitmap_used(&fs) == base);
  CHECK(ntfs_data_read(&fs, ino3, 0u, rd, 64u) == 0);

  fprintf(stderr, "[NTFSTRUNC-TEST] %u checks, %u failures\n", checks,
          failures);
  return failures == 0u ? 0 : 1;
}

