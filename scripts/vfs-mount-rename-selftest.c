/* Host-side check for the two extra answers vfs_mount_rename_path() can give.
 *
 * A move between two mounts, or inside a back end that has no rename
 * operation (every ext4 mount today), used to come back as a bare -1 - the
 * same value as "there is no such file".  The shell therefore reported
 *     mv: cannot move 'a'
 * for moves that were entirely possible, and `mv` between mounts could never
 * work at all.  The mount layer now says which case it is:
 *
 *   different back ends            -> VFS_RENAME_EXDEV
 *   no rename op / read-only mount -> VFS_RENAME_NOSYS
 *
 * and the shell copies + deletes on both.  This test pins the answers so a
 * later refactor cannot quietly fold them back into -1.
 */
#include <stdio.h>
#include <string.h>
#include "vfs_mount.h"

static UINT32 checks, failures;
static int rename_calls;
static char last_old[VFS_NAME_MAX + 1u];
static char last_new[VFS_NAME_MAX + 1u];
static int rename_result;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* Every name resolves to the same inode, except "nogone": the test is about
 * which back end a path belongs to, not about directory contents. */
static UINT32 fake_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  if (name == NULL || name[0] == '\0' || strcmp(name, "nogone") == 0) {
    return 0u;
  }
  return 42u;
}

static int fake_rename(vfs_fs_t *fs, UINT32 olddir, const char *oldname,
                       UINT32 newdir, const char *newname) {
  (void)fs;
  (void)olddir;
  (void)newdir;
  rename_calls++;
  strncpy(last_old, oldname, VFS_NAME_MAX);
  last_old[VFS_NAME_MAX] = '\0';
  strncpy(last_new, newname, VFS_NAME_MAX);
  last_new[VFS_NAME_MAX] = '\0';
  return rename_result;
}

static void fs_init(vfs_fs_t *fs, UINT32 root, int with_rename) {
  memset(fs, 0, sizeof(*fs));
  fs->kind = VFS_KIND_NOVUSFS;
  fs->root = root;
  fs->persistent = 1;
  fs->lookup = fake_lookup;
  fs->rename = with_rename ? fake_rename : NULL;
}

static vfs_fs_t g_root;
static vfs_fs_t g_disk;    /* a second back end with rename (a real volume) */
static vfs_fs_t g_ext4;    /* no rename op, like fs/ext4/vfs_ext4.c */
static vfs_fs_t g_ro;      /* rename op present, mount read-only */

vfs_fs_t *vfs_root(void) { return &g_root; }

/* Only used by vfs_mount_unlink_path(), which this test does not exercise. */
int vfs_dir_entry_count(vfs_fs_t *fs, UINT32 ino, UINT32 *count) {
  (void)fs;
  (void)ino;
  if (count != NULL) {
    *count = 0u;
  }
  return 0;
}

int main(void) {
  fs_init(&g_root, 2u, 0);
  fs_init(&g_disk, 3u, 1);
  fs_init(&g_ext4, 4u, 0);
  fs_init(&g_ro, 5u, 1);

  CHECK(vfs_mount_add("/", &g_root, "novusfs", "novusfs", 0) == 0);
  CHECK(vfs_mount_add("/disk0", &g_disk, "disk0", "novusfs", 0) == 0);
  CHECK(vfs_mount_add("/mnt/ext4", &g_ext4, "disk1", "ext4", 0) == 0);
  CHECK(vfs_mount_add("/mnt/ro", &g_ro, "cdrom0", "iso9660", 1) == 0);

  /* Same back end with a rename op: the dispatch reaches the operation, and
   * the parent directory of each side is that mount's root. */
  rename_calls = 0;
  rename_result = 0;
  CHECK(vfs_mount_rename_path("/disk0/a.txt", "/disk0/b.txt") == 0);
  CHECK(rename_calls == 1);
  CHECK(strcmp(last_old, "a.txt") == 0);
  CHECK(strcmp(last_new, "b.txt") == 0);

  /* A back end that refuses still reports a plain failure: nothing to
   * emulate, the move really did not happen. */
  rename_result = -1;
  CHECK(vfs_mount_rename_path("/disk0/a.txt", "/disk0/b.txt") == -1);

  /* Two mounts, two back ends. */
  rename_calls = 0;
  CHECK(vfs_mount_rename_path("/disk0/a.txt", "/mnt/ext4/a.txt") ==
        VFS_RENAME_EXDEV);
  CHECK(rename_calls == 0); /* the other back end must not be asked */

  /* Same mount, back end without rename (ext4). */
  CHECK(vfs_mount_rename_path("/mnt/ext4/a.txt", "/mnt/ext4/b.txt") ==
        VFS_RENAME_NOSYS);

  /* Read-only mount: the copy half of the emulation cannot work either, but
   * the answer still has to be the emulatable one, not "no such file". */
  CHECK(vfs_mount_rename_path("/mnt/ro/a.txt", "/mnt/ro/b.txt") ==
        VFS_RENAME_NOSYS);

  /* Root-level move inside the boot root (no rename op here either). */
  CHECK(vfs_mount_rename_path("/a.txt", "/b.txt") == VFS_RENAME_NOSYS);

  /* From the boot root into a mount is a cross-back-end move. */
  CHECK(vfs_mount_rename_path("/a.txt", "/disk0/a.txt") == VFS_RENAME_EXDEV);
  CHECK(vfs_mount_rename_path("/disk0/a.txt", "/a.txt") == VFS_RENAME_EXDEV);

  /* Genuine path problems keep their old answer. */
  CHECK(vfs_mount_rename_path("/Novus/kernel.efi", "/Novus/x.efi") == -1);
  CHECK(vfs_mount_rename_path("/disk0", "/disk0x") == -1);
  CHECK(vfs_mount_rename_path("/nogone/a.txt", "/disk0/a.txt") == -1);
  printf("[VFS-RENAME-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
