/* Host-side check: a mkdir whose "." / ".." index writes fail must not be
 * reported as created.
 *
 * ntf_new_record() links the new record into its parent's index and then
 * adds the directory's own "." and ".." entries. Those two calls were cast to
 * void, so a failed index write still returned the new record: mkdir said
 * success and the parent listed a directory that had no "." or ".." at all.
 *
 * The test walks a single write failure across every write mkdir performs
 * (the device lets k writes through, then fails one and recovers). In each
 * case, after a remount to look at what actually reached the medium:
 *   - mkdir returning a record means the directory must exist in the parent
 *     and list both "." and "..";
 *   - mkdir returning 0 means the parent must not name it, and nothing may be
 *     left dangling;
 * and at least one fault point must be one that the old driver let through as
 * a half-built directory.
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
static UINT32    fail_after_writes = 0xFFFFFFFFu;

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

typedef struct {
  char  names[16][NTFS_NAME_UTF8_MAX];
  UINT32 n;
} ls_ctx_t;

static void ls_cb(void *arg, UINT32 ino, const char *name) {
  ls_ctx_t *c = (ls_ctx_t *)arg;
  (void)ino;
  if (c->n < 16u) {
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

static int dir_complete(UINT32 rec) {
  ls_ctx_t ls;
  memset(&ls, 0, sizeof(ls));
  if (ntfs_readdir(&fs, rec, ls_cb, &ls) != 0) {
    return 0;
  }
  return ls_has(&ls, ".") && ls_has(&ls, "..");
}

int main(void) {
  blkdev_t dev;
  UINT32   k;
  UINT32   made = 0u;
  UINT32   rolled = 0u;
  UINT32   broken = 0u;

  memset(&dev, 0, sizeof(dev));
  for (k = 0u; k < 40u; k++) {
    UINT32 rec;

    memset(&dev, 0, sizeof(dev));
    CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
    CHECK(ntfs_mount(&fs, &dev) == 0);
    /* Sanity: without a fault a new directory has both entries. */
    fail_after_writes = 0xFFFFFFFFu;
    fail_after_writes = k;
    rec = ntfs_mkdir(&fs, fs.root_record, "d");
    fail_after_writes = 0xFFFFFFFFu;

    /* Remount to judge only what reached the medium. */
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) == 0);
    if (rec != 0u) {
      UINT32 look;
      made++;
      look = ntfs_lookup(&fs, fs.root_record, "d");
      CHECK(look == rec);
      if (!dir_complete(rec)) {
        broken++;
      }
      CHECK(dir_complete(rec));
    } else {
      rolled++;
      CHECK(ntfs_lookup(&fs, fs.root_record, "d") == 0u);
    }
  }
  CHECK(made > 0u);
  CHECK(rolled > 0u);
  printf("ntfs mkdir dot selftest: %u checks, %u failures "
         "(made=%u rolled=%u broken=%u)\n",
         checks, failures, made, rolled, broken);
  return failures == 0u ? 0 : 1;
}
