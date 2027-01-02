/* Host-side check for symbolic links through the VFS and NovusFS.
 *
 * Covers the whole path from vfs_mount_symlink_code()/vfs_mount_readlink_path()
 * through the symlink-aware path resolver down to the NovusFS inode store:
 *   - creating a symlink stores its target; lstat (NOFOLLOW_FINAL) reports
 *     VFS_MODE_LINK and readlink returns the exact bytes;
 *   - following resolves relative and absolute targets to the real inode;
 *   - intermediate symlinks, chains and links to directories resolve;
 *   - dangling links and loops fail to resolve but still lstat/readlink;
 *   - renaming/unlinking a link moves/removes the link only, never its target;
 *   - duplicate/empty/overlong names and readlink on non-links report errno.
 *
 * Build/run: scripts/vfs-symlink-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"
#include "vfs_mount.h"
#include "../kernel/errno.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 checks, failures;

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
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  return (first + span <= BLOCKS) ? 1 : 0;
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

static UINT16 mode_of(vfs_fs_t *view, UINT32 ino) {
  UINT16 mode = 0;

  if (view->stat(view, ino, NULL, &mode) != 0) {
    return 0u;
  }
  return mode;
}

static UINT32 follow(vfs_fs_t *view, const char *path, UINT16 *mode_out) {
  vfs_fs_t *got = NULL;
  UINT32 ino = vfs_resolve_path(path, &got);
  UINT16 mode = 0;

  (void)view;
  if (ino == 0u || got == NULL) {
    return 0u;
  }
  if (got->stat(got, ino, NULL, &mode) != 0) {
    return 0u;
  }
  if (mode_out != NULL) {
    *mode_out = mode;
  }
  return ino;
}

static UINT32 nofollow(vfs_fs_t *view, const char *path, UINT16 *mode_out) {
  vfs_fs_t *got = NULL;
  UINT32 ino = vfs_resolve_path_flags(path, &got, VFS_RESOLVE_NOFOLLOW_FINAL);
  UINT16 mode = 0;

  (void)view;
  if (ino == 0u || got == NULL) {
    return 0u;
  }
  if (got->stat(got, ino, NULL, &mode) != 0) {
    return 0u;
  }
  if (mode_out != NULL) {
    *mode_out = mode;
  }
  return ino;
}

int main(void) {
  blkdev_t dev = {
    .name = "vfs-symlink", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  vfs_fs_t *view;
  const char *hello = "hello-symlink";
  char buf[VFS_SYMLINK_MAX + 2u];
  char big[300];
  UINT32 dir_ino, file_ino, link_ino;
  UINT16 mode = 0;

  memset(medium, 0, sizeof(medium));
  memset(big, 't', sizeof(big) - 1u);
  big[sizeof(big) - 1u] = '\0';

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  view = vfs_novusfs_wrap(&fs);
  CHECK(view != NULL);
  if (view == NULL) {
    return 1;
  }
  vfs_set_root(view);

  CHECK(vfs_mkdir_path(view, "/d") == 0);
  CHECK(vfs_write_file(view, "/d/file", (const UINT8 *)hello, strlen(hello)) == 0);
  dir_ino = vfs_lookup_path(view, "/d");
  file_ino = vfs_lookup_path(view, "/d/file");
  CHECK(dir_ino != 0u);
  CHECK(file_ino != 0u);
  CHECK(mode_of(view, file_ino) == VFS_MODE_FILE);

  /* 1. Relative symlink: creation, stored bytes, lstat mode and following. */
  CHECK(vfs_mount_symlink_code("file", "/d/rel") == 0);
  link_ino = nofollow(view, "/d/rel", &mode);
  CHECK(link_ino != 0u);
  CHECK(link_ino != file_ino);
  CHECK(mode == VFS_MODE_LINK);
  memset(buf, 0, sizeof(buf));
  CHECK(vfs_mount_readlink_path("/d/rel", buf, VFS_SYMLINK_MAX) == 4);
  CHECK(strcmp(buf, "file") == 0);
  CHECK(follow(view, "/d/rel", &mode) == file_ino);
  CHECK(mode == VFS_MODE_FILE);
  CHECK(follow(view, "/d/rel", NULL) == file_ino);

  /* 2. Absolute target resolves too. */
  CHECK(vfs_mount_symlink_code("/d/file", "/d/abs") == 0);
  CHECK(follow(view, "/d/abs", &mode) == file_ino);
  CHECK(mode == VFS_MODE_FILE);
  memset(buf, 0, sizeof(buf));
  CHECK(vfs_mount_readlink_path("/d/abs", buf, VFS_SYMLINK_MAX) == 7);
  CHECK(strcmp(buf, "/d/file") == 0);

  /* 3. A link to a directory is followed as an intermediate component. */
  CHECK(vfs_mount_symlink_code(".", "/d/sub") == 0);
  CHECK(follow(view, "/d/sub/file", &mode) == file_ino);
  CHECK(mode == VFS_MODE_FILE);
  CHECK(follow(view, "/d/sub", &mode) == dir_ino);
  CHECK(mode == VFS_MODE_DIR);
  CHECK(nofollow(view, "/d/sub", &mode) != dir_ino);
  CHECK(mode == VFS_MODE_LINK);

  /* 4. A chain of links resolves; a loop and a dangling link do not. */
  CHECK(vfs_mount_symlink_code("file", "/d/c1") == 0);
  CHECK(vfs_mount_symlink_code("c1", "/d/c2") == 0);
  CHECK(vfs_mount_symlink_code("c2", "/d/c3") == 0);
  CHECK(follow(view, "/d/c3", NULL) == file_ino);
  CHECK(vfs_mount_symlink_code("missing-target", "/d/dangling") == 0);
  CHECK(follow(view, "/d/dangling", NULL) == 0u);
  link_ino = nofollow(view, "/d/dangling", &mode);
  CHECK(link_ino != 0u && mode == VFS_MODE_LINK);
  memset(buf, 0, sizeof(buf));
  CHECK(vfs_mount_readlink_path("/d/dangling", buf, VFS_SYMLINK_MAX) == 14);
  CHECK(strcmp(buf, "missing-target") == 0);
  CHECK(vfs_mount_symlink_code("loopa", "/d/loopb") == 0);
  CHECK(vfs_mount_symlink_code("loopb", "/d/loopa") == 0);
  CHECK(follow(view, "/d/loopa", NULL) == 0u);
  link_ino = nofollow(view, "/d/loopa", &mode);
  CHECK(link_ino != 0u && mode == VFS_MODE_LINK);

  /* 5. Refusals: duplicate name, empty target, overlong target, non-link
   * readlink, missing readlink, reserved paths. */
  CHECK(vfs_mount_symlink_code("file", "/d/rel") == SVC_EEXIST);
  CHECK(vfs_mount_symlink_code("", "/d/empty") == SVC_EINVAL);
  CHECK(vfs_mount_symlink_code(big, "/d/toolong") == SVC_ENAMETOOLONG);
  CHECK(vfs_mount_symlink_code("file", "/d/../escape") != 0);
  CHECK(vfs_mount_symlink_code("file", "/Novus/evil") != 0);
  CHECK(vfs_mount_readlink_path("/d/file", buf, VFS_SYMLINK_MAX) == SVC_EINVAL);
  CHECK(vfs_mount_readlink_path("/d/missing", buf, VFS_SYMLINK_MAX) == SVC_ENOENT);
  CHECK(vfs_mount_readlink_path("/d/rel", NULL, VFS_SYMLINK_MAX) == SVC_EINVAL);
  /* Truncated readlink buffer returns cap bytes, not an overflow. */
  memset(buf, 0, sizeof(buf));
  CHECK(vfs_mount_readlink_path("/d/rel", buf, 2u) == 2);
  CHECK(buf[0] == 'f' && buf[1] == 'i');

  /* 6. Renaming a link moves the link itself and leaves its target in place. */
  CHECK(vfs_mount_rename_path("/d/rel", "/d/rel2") == 0);
  CHECK(nofollow(view, "/d/rel", NULL) == 0u);
  link_ino = nofollow(view, "/d/rel2", &mode);
  CHECK(link_ino != 0u && mode == VFS_MODE_LINK);
  CHECK(follow(view, "/d/rel2", NULL) == file_ino);
  CHECK(nofollow(view, "/d/file", &mode) == file_ino);
  CHECK(mode == VFS_MODE_FILE);
  memset(buf, 0, sizeof(buf));
  CHECK(vfs_mount_readlink_path("/d/rel2", buf, VFS_SYMLINK_MAX) == 4);
  CHECK(strcmp(buf, "file") == 0);

  /* 7. Unlinking a link removes only the link; unlinking a link-to-folder
   * does not recurse into the folder; the target stays reachable. */
  CHECK(vfs_mount_unlink_code("/d/rel2") == 0);
  CHECK(nofollow(view, "/d/rel2", NULL) == 0u);
  CHECK(follow(view, "/d/file", &mode) == file_ino);
  CHECK(mode == VFS_MODE_FILE);
  CHECK(vfs_mount_unlink_code("/d/sub") == 0);
  CHECK(nofollow(view, "/d/sub", NULL) == 0u);
  CHECK(follow(view, "/d/file", NULL) == file_ino);
  CHECK(vfs_mount_unlink_code("/d/dangling") == 0);
  CHECK(nofollow(view, "/d/dangling", NULL) == 0u);

  /* 8. The target data survives a remount: links live on the medium, not in
   * a host-side table. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(vfs_mount_readlink_path("/d/abs", buf, VFS_SYMLINK_MAX) == 7);
  CHECK(strcmp(buf, "/d/file") == 0);
  CHECK(follow(view, "/d/abs", NULL) == file_ino);
  CHECK(follow(view, "/d/c3", NULL) == file_ino);
  CHECK(follow(view, "/d/loopa", NULL) == 0u);

  if (failures != 0u) {
    fprintf(stderr, "vfs-symlink: %u/%u checks failed\n", failures, checks);
    return 1;
  }
  printf("vfs-symlink: %u checks passed\n", checks);
  return 0;
}
