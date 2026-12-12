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

/* Removal side: every name below a directory is a one-byte regular file, so
 * the only thing that can stop vfs_mount_unlink_path() is the path guard. */
static int unlink_calls;
static char last_unlink[VFS_NAME_MAX + 1u];

static int fake_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  if (ino == 0u) {
    return -1;
  }
  if (size != NULL) {
    *size = 0u;
  }
  if (mode != NULL) {
    *mode = VFS_MODE_FILE;
  }
  return 0;
}

static int fake_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  unlink_calls++;
  strncpy(last_unlink, name, VFS_NAME_MAX);
  last_unlink[VFS_NAME_MAX] = '\0';
  return 0;
}

static void fs_init(vfs_fs_t *fs, UINT32 root, int with_rename) {
  memset(fs, 0, sizeof(*fs));
  fs->kind = VFS_KIND_NOVUSFS;
  fs->root = root;
  fs->persistent = 1;
  fs->lookup = fake_lookup;
  fs->stat = fake_stat;
  fs->unlink = fake_unlink;
  fs->rename = with_rename ? fake_rename : NULL;
}

static vfs_fs_t g_root;
static vfs_fs_t g_disk;    /* a second back end with rename (a real volume) */
static vfs_fs_t g_ext4;    /* no rename op, like fs/ext4/vfs_ext4.c */
static vfs_fs_t g_ro;      /* rename op present, mount read-only */

vfs_fs_t *vfs_root(void) { return &g_root; }

/* vfs_mount.c prints the reason a path was refused (a dot leaf, a system
 * subtree). The kernel sends that to COM1; here it only has to link. */
void kputs(const char *s) { (void)s; }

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

  /* /Novus is the boot root's program tree: nothing in it may be removed or
   * moved. The path arrives as the raw bytes of a syscall buffer, so the
   * guard has to hold for every spelling of it, not only the canonical one.
   * `//Novus/sh.bin` used to walk straight past the guard and unlink the
   * program: the shell folds slashes before it calls in, a program that does
   * not need not be written in Rust to reach this. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_path("/Novus/sh.bin") == -1);
  CHECK(vfs_mount_unlink_path("//Novus/sh.bin") == -1);
  CHECK(vfs_mount_unlink_path("///Novus//sh.bin") == -1);
  CHECK(vfs_mount_unlink_path("//Novus") == -1);
  CHECK(vfs_mount_unlink_path("Novus/sh.bin") == -1); /* relative to root */
  CHECK(unlink_calls == 0);

  rename_calls = 0;
  CHECK(vfs_mount_rename_path("//Novus/sh.bin", "/tmp/sh.bin") == -1);
  CHECK(vfs_mount_rename_path("/tmp/sh.bin", "//Novus/sh.bin") == -1);
  CHECK(vfs_mount_rename_path("Novus/sh.bin", "/tmp/sh.bin") == -1);
  CHECK(vfs_mount_rename_path("/tmp/a.bin", "Novus/a.bin") == -1);
  CHECK(rename_calls == 0);

  /* A mount point is not a directory entry of the back end underneath it,
   * whichever way the path is spelled: `rm //disk0` must not reach the
   * hidden directory that the mount covers. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_path("//disk0") == -1);
  CHECK(vfs_mount_unlink_path("/mnt//ext4") == -1);
  CHECK(vfs_mount_unlink_path("/disk0/") == -1);
  CHECK(unlink_calls == 0);

  /* Spelling must not cost the ordinary case: the canonical form of a
   * doubled separator still names the file the user meant. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_path("/tmp//ok.txt") == 0);
  CHECK(unlink_calls == 1);
  CHECK(strcmp(last_unlink, "ok.txt") == 0);

  rename_calls = 0;
  rename_result = 0; /* the refusal above left the back end saying no */
  CHECK(vfs_mount_rename_path("//disk0//a.txt", "/disk0/b.txt") == 0);
  CHECK(rename_calls == 1);
  CHECK(strcmp(last_old, "a.txt") == 0);
  CHECK(strcmp(last_new, "b.txt") == 0);

  /* "/" alone names no entry to remove or move. */
  unlink_calls = 0;
  CHECK(vfs_mount_unlink_path("/") == -1);
  CHECK(vfs_mount_unlink_path("//") == -1);
  CHECK(unlink_calls == 0);

  printf("[VFS-RENAME-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
