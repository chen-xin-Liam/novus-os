/* Host-side check for the reasons a delete can be refused.
 *
 * `vfs_mount_remove_path()` has always known *why* a delete did not happen:
 * the path is the program tree, the volume is read-only, the directory still
 * has entries, the entry is not there, the mount point itself was named, the
 * back end has no unlink, the device failed. What it did with that knowledge
 * was throw it away — `vfs_mount_unlink_path()` folds every case into -1, and
 * `sys_fs_unlink()` then handed userland a bare -1 as well, so the file
 * manager could only say "删除失败：目录非空或文件系统不支持" and the user had
 * to guess which of seven things to fix.
 *
 * `vfs_mount_unlink_code()` now returns the reason itself. This test pins one
 * distinct code per refusal so a later refactor cannot quietly fold them back
 * together, and asserts that the guard cases never reach the back end.
 */
#include <stdio.h>
#include <string.h>
#include "vfs_mount.h"
#include "errno.h"

static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* The back end answers from these three globals instead of a real volume:
 * the question here is which code the mount layer produces, not how a
 * directory listing is stored. */
static UINT16 g_mode = VFS_MODE_FILE;
static UINT32 g_entries = 0u;
static int g_unlink_rc = 0;
static int unlink_calls;
static char last_unlink[VFS_NAME_MAX + 1u];

static UINT32 fake_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  if (name == NULL || name[0] == '\0' || strcmp(name, "nogone") == 0) {
    return 0u;
  }
  return 42u;
}

static int fake_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  if (ino == 0u) {
    return -1;
  }
  if (size != NULL) {
    *size = 0u;
  }
  if (mode != NULL) {
    *mode = g_mode;
  }
  return 0;
}

static int fake_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  unlink_calls++;
  strncpy(last_unlink, name, VFS_NAME_MAX);
  last_unlink[VFS_NAME_MAX] = '\0';
  return g_unlink_rc;
}

static void fs_init(vfs_fs_t *fs, UINT32 root, int with_unlink) {
  memset(fs, 0, sizeof(*fs));
  fs->kind = VFS_KIND_NOVUSFS;
  fs->root = root;
  fs->persistent = 1;
  fs->lookup = fake_lookup;
  fs->stat = fake_stat;
  fs->unlink = with_unlink ? fake_unlink : NULL;
}

static vfs_fs_t g_root;
static vfs_fs_t g_disk;
static vfs_fs_t g_ro;
static vfs_fs_t g_nosys;

vfs_fs_t *vfs_root(void) { return &g_root; }

/* vfs_mount.c reports a refused path on COM1; here it only has to link. */
void kputs(const char *s) { (void)s; }

/* Only consulted for directories. */
int vfs_dir_entry_count(vfs_fs_t *fs, UINT32 ino, UINT32 *count) {
  (void)fs;
  (void)ino;
  if (count != NULL) {
    *count = g_entries;
  }
  return 0;
}

int main(void) {
  fs_init(&g_root, 2u, 1);
  fs_init(&g_disk, 3u, 1);
  fs_init(&g_ro, 4u, 1);
  fs_init(&g_nosys, 5u, 0);

  CHECK(vfs_mount_add("/", &g_root, "novusfs", "novusfs", 0) == 0);
  CHECK(vfs_mount_add("/disk0", &g_disk, "disk0", "novusfs", 0) == 0);
  CHECK(vfs_mount_add("/mnt/ro", &g_ro, "cdrom0", "iso9660", 1) == 0);
  CHECK(vfs_mount_add("/mnt/nosys", &g_nosys, "disk1", "fat", 0) == 0);

  /* The ordinary case still works, and the leaf reaches the back end. */
  g_mode = VFS_MODE_FILE;
  g_unlink_rc = 0;
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_code("/tmp/a.txt") == SVC_OK);
  CHECK(unlink_calls == 1);
  CHECK(strcmp(last_unlink, "a.txt") == 0);

  /* The old two-answer entry point keeps its contract for in-kernel
   * callers that only branch on success. */
  CHECK(vfs_mount_unlink_path("/tmp/a.txt") == 0);

  /* The program tree is not deletable, under every spelling. Nothing may
   * reach the back end for these. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_code("/Novus/sh.bin") == SVC_EACCES);
  CHECK(vfs_mount_unlink_code("//Novus//sh.bin") == SVC_EACCES);
  CHECK(vfs_mount_unlink_code("Novus/fileman.bin") == SVC_EACCES);
  CHECK(unlink_calls == 0);
  CHECK(vfs_mount_unlink_path("/Novus/sh.bin") == -1);

  /* A read-only volume is a different answer from "protected path": the user
   * can still save the file somewhere else, but cannot delete it here. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_code("/mnt/ro/a.txt") == SVC_EROFS);
  CHECK(unlink_calls == 0);

  /* A name that is not there is not "read-only" either. */
  CHECK(vfs_mount_unlink_code("/tmp/nogone") == SVC_ENOENT);

  /* A mount point names the mount, not an entry of the back end below it. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_code("/disk0") == SVC_EBUSY);
  CHECK(vfs_mount_unlink_code("/mnt/ro") == SVC_EBUSY);
  /* "/" names no entry at all (the canonicaliser refuses a path with no
   * component), so it is a malformed request rather than a busy mount. */
  CHECK(vfs_mount_unlink_code("/") == SVC_EINVAL);
  CHECK(unlink_calls == 0);

  /* Back end without an unlink operation (FAT here, ISO9660 in the tree). */
  CHECK(vfs_mount_unlink_code("/mnt/nosys/a.txt") == SVC_ENOTSUP);

  /* A directory with entries: unlink and rmdir agree, and both say why. */
  g_mode = VFS_MODE_DIR;
  g_entries = 2u;
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_code("/tmp/dir") == SVC_ENOTEMPTY);
  CHECK(vfs_mount_rmdir_path("/tmp/dir") == SVC_ENOTEMPTY);
  CHECK(unlink_calls == 0);

  /* Empty directory: both paths reach the back end. */
  g_entries = 0u;
  CHECK(vfs_mount_unlink_code("/tmp/dir") == SVC_OK);
  CHECK(unlink_calls == 1);
  CHECK(vfs_mount_rmdir_path("/tmp/dir") == SVC_OK);

  /* rmdir on a plain file: "not a directory", not "not empty". */
  g_mode = VFS_MODE_FILE;
  CHECK(vfs_mount_rmdir_path("/tmp/a.txt") == SVC_ENOTDIR);
  CHECK(vfs_mount_unlink_code("/tmp/a.txt") == SVC_OK); /* unlink accepts it */

  /* Back end failure keeps its own code instead of looking like a path
   * problem. */
  g_unlink_rc = -1;
  CHECK(vfs_mount_unlink_code("/tmp/a.txt") == SVC_EIO);
  CHECK(vfs_mount_unlink_path("/tmp/a.txt") == -1);
  g_unlink_rc = 0;

  /* Dot leaves are refused before the back end sees them. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_code("/tmp/.") == SVC_EINVAL);
  CHECK(vfs_mount_unlink_code("/tmp/../a.txt") == SVC_EINVAL);
  CHECK(unlink_calls == 0);

  printf("[VFS-REMOVE-CODE-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
