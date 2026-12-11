/* Host-side check for dot-entry leaves in remove and rename.
 *
 * VFS_PATH_MAX path walking treats "." and ".." as ordinary entries, and
 * that is right for *resolution*: a back end may physically hold them, and
 * `/a/../b` has to reach /b. But they are never a leaf for remove or rename.
 * NovusFS writes both records into every directory it creates
 * (novusfs_dir_init), and its unlink walks the directory and clears whatever
 * slot matches the name - including those two.
 *
 * So `rmdir /dots/..` cleared /dots' ".." record and returned 0: the
 * directory kept existing with no parent link, and the next move of it into
 * another directory failed in novusfs_dir_set_parent() with "no .. anywhere".
 * `rmdir /dots/.` reported deleting something while only erasing the
 * directory's self reference. `rename /x /dots/.` handed "." to the back
 * end, which removed the existing record and added /x's inode under the name
 * "." - /dots' identity now named a file.
 *
 * What this check requires, in order:
 *   - `/dots/..` and `/dots/.` resolve before anything is removed (baseline);
 *   - vfs_mount_unlink_path() and vfs_unlink_path() refuse both, and the
 *     entries still resolve afterwards;
 *   - vfs_mount_rename_path() and vfs_rename_path() refuse a dot leaf on
 *     either side, with the source and the target directory untouched;
 *   - the directory still moves into a new parent afterwards, and its ".."
 *     follows - the damage the old code did would have failed right here;
 *   - a real name that merely starts with a dot (.hidden) is still created
 *     and removed, so the gate is not "any name beginning with '.'".
 *
 * Build/run: scripts/vfs-dotleaf-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"
#include "vfs_mount.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static vfs_fs_t *view;
static UINT32 checks, failures;
static UINT64 bad_device_calls;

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

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % SEC != 0) {
    bad_device_calls++;
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  if (first + span > BLOCKS) {
    bad_device_calls++;
    return 0;
  }
  return 1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *bufout) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(bufout, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *bufin) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium[block], bufin, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *d, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *d++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

VOID novus_rs_bitmap_set(UINT8 *bitmap, UINT64 idx) {
  bitmap[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}

INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *bitmap, UINT64 bits,
                                           UINT64 run_len) {
  UINT64 i;

  for (i = 0; i + run_len <= bits; i++) {
    UINT64 j = 0;

    while (j < run_len &&
           ((bitmap[(i + j) / 8u] >> ((i + j) % 8u)) & 1u) == 0u) {
      j++;
    }
    if (j == run_len) {
      return (INT64)i;
    }
  }
  return -1;
}

VOID novus_rs_sha256(const UINT8 *d, UINT64 len, UINT8 *out) {
  (void)d;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* ------------------------------------------------------------------ */

int main(void) {
  blkdev_t dev = {
    .name = "vfs-dotleaf", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT32 root_ino;
  UINT32 dots = 0;
  UINT32 box = 0;
  UINT32 r = 0;
  UINT32 x = 0;

  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, &dev) != 0) {
    fprintf(stderr, "FAIL: could not format the 8 MiB volume\n");
    return 1;
  }
  novusfs_unmount(&fs);
  if (novusfs_mount(&fs, &dev) != 0) {
    fprintf(stderr, "FAIL: could not mount the 8 MiB volume\n");
    return 1;
  }
  view = vfs_novusfs_wrap(&fs);
  CHECK(view != NULL);
  /* The mount-aware entry points resolve through vfs_root(); point it at the
   * volume under test, the way the syscall layer sees a mounted root. */
  vfs_set_root(view);

  root_ino = vfs_resolve_path("/", NULL);
  CHECK(root_ino != 0u);
  CHECK(vfs_mkdir_path(view, "/dots") == 0);
  CHECK(vfs_mkdir_path(view, "/box") == 0);
  CHECK(vfs_mkdir_path(view, "/r") == 0);
  dots = vfs_resolve_path("/dots", NULL);
  box = vfs_resolve_path("/box", NULL);
  r = vfs_resolve_path("/r", NULL);
  CHECK(dots != 0u && box != 0u && r != 0u);
  CHECK(dots != box && dots != r && box != r);

  /* Baseline: the two dot entries resolve the way a back end that stores
   * them should - "." is the directory itself, ".." is its parent. */
  CHECK(vfs_resolve_path("/dots/.", NULL) == dots);
  CHECK(vfs_resolve_path("/dots/..", NULL) == root_ino);

  /* Rename first, while both directories still have intact records: a dot
   * leaf on either side is refused and nothing moves. Renaming onto "/r/."
   * used to hand "." to the back end, which cleared /r's own record and
   * installed /x's inode under it - /r then called a file ".".. */
  CHECK(vfs_write_file(view, "/x", "X", 1) == 0);
  x = vfs_resolve_path("/x", NULL);
  CHECK(x != 0u);
  CHECK(vfs_mount_rename_path("/x", "/r/.") == -1);
  CHECK(vfs_resolve_path("/r/.", NULL) == r);
  CHECK(vfs_resolve_path("/x", NULL) == x);
  CHECK(vfs_mount_rename_path("/x", "/r/..") == -1);
  CHECK(vfs_resolve_path("/r/..", NULL) == root_ino);
  CHECK(vfs_resolve_path("/x", NULL) == x);
  CHECK(vfs_mount_rename_path("/r/.", "/y") == -1);
  CHECK(vfs_resolve_path("/r", NULL) == r);
  CHECK(vfs_resolve_path("/y", NULL) == 0u);
  CHECK(vfs_rename_path(view, "/x", "/r/.") == -1);
  CHECK(vfs_resolve_path("/r/.", NULL) == r);

  /* Remove must refuse both leaves and leave the records alone. The mount
   * layer is what the unlink/rmdir syscalls call. */
  CHECK(vfs_mount_unlink_path("/dots/..") == -1);
  CHECK(vfs_resolve_path("/dots/..", NULL) == root_ino);
  CHECK(vfs_mount_unlink_path("/dots/.") == -1);
  CHECK(vfs_resolve_path("/dots/.", NULL) == dots);
  CHECK(vfs_resolve_path("/dots", NULL) == dots);

  /* The VFS entry points used by kernel callers get the same rule. */
  CHECK(vfs_unlink_path(view, "/dots/..") == -1);
  CHECK(vfs_unlink_path(view, "/dots/.") == -1);
  CHECK(vfs_resolve_path("/dots/..", NULL) == root_ino);
  CHECK(vfs_resolve_path("/dots/.", NULL) == dots);

  /* What the old code did here was not "cleared a record": the unlink of "."
   * ran the back end's directory-remove, which emptied the last entry of the
   * directory, so NovusFS freed the *inode* - `/dots` kept its entry in the
   * root pointing at a freed inode (the next file to reuse that number would
   * appear as /dots), and the directory's block went back to the bitmap. */
  {
    UINT64 size = 0;
    UINT16 mode = 0;

    CHECK(view->stat(view, dots, &size, &mode) == 0);
    CHECK(mode == VFS_MODE_DIR);
  }

  /* The damage the old code did would show up here: moving /dots into /box
   * rewrites the directory's ".." through novusfs_dir_set_parent(), which
   * needs the record to exist. */
  CHECK(vfs_mount_rename_path("/dots", "/box/dots") == 0);
  CHECK(vfs_resolve_path("/dots", NULL) == 0u);
  CHECK(vfs_resolve_path("/box/dots", NULL) == dots);
  CHECK(vfs_resolve_path("/box/dots/..", NULL) == box);

  /* No over-correction: an ordinary dot-prefixed name is still a name. */
  CHECK(vfs_write_file(view, "/box/.hidden", "H", 1) == 0);
  CHECK(vfs_resolve_path("/box/.hidden", NULL) != 0u);
  CHECK(vfs_unlink_path(view, "/box/.hidden") == 0);
  CHECK(vfs_resolve_path("/box/.hidden", NULL) == 0u);

  CHECK(bad_device_calls == 0u);
  fprintf(stderr, "[VFSDOTLEAF-TEST] %u checks, %u failures\n", checks,
          failures);
  return failures == 0u ? 0 : 1;
}
