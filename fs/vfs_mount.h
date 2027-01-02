/**
 * Novus OS - mount points for the single-root VFS.
 *
 * The root file system is still the one vfs_root() returns. A mount point
 * redirects a fixed absolute prefix ("/disk0", "/media/usb0", ...) to a
 * second vfs_fs_t. Path resolution walks one component at a time and
 * switches back ends at the longest matching prefix, so ls/cd/cat work
 * across mounts without changing the syscall ABI's inode handle.
 *
 * The table is fixed-size and allocation-free, like the rest of the VFS.
 */
#ifndef NOVUS_VFS_MOUNT_H
#define NOVUS_VFS_MOUNT_H

#include "vfs.h"

/* Mount points are cheap: a row is a path, a device name and a view pointer.
 * The table has to hold every mount point the root layout publishes at once
 * (root + disk0..3 + media/cdrom0..1 + media/usb0..3 = 11 today, plus spare),
 * so it is sized well above that and kernel/mountcfg.c asserts the fit. */
#define VFS_MOUNT_MAX 32u

typedef struct vfs_mount {
  char      path[VFS_PATH_MAX];
  char      dev[16];       /* logical device name: disk0, usb0, cdrom0 */
  char      fstype[12];    /* novusfs, ext4, fat, iso9660 */
  vfs_fs_t *fs;
  UINT8     readonly;
  UINT8     active;
} vfs_mount_t;

/* The user-space view returned by SYS_MOUNTS. Rust mirrors this layout in
 * apps/src/fs.rs; the size assertion keeps the two from drifting. */
typedef struct {
  char  path[64];
  char  dev[16];
  char  fstype[12];
  UINT8 active;
  UINT8 readonly;
  UINT8 pad[2];
} user_mount_t;

_Static_assert(sizeof(user_mount_t) == 96u, "mount ABI drift");

/* The answer to SYS_STATFS. Rust mirrors this layout in apps/src/fs.rs. The
 * back end's name travels with the numbers so `df` prints what the volume
 * really is instead of guessing from the mount path. */
typedef struct {
  UINT64 total_bytes;
  UINT64 free_bytes;
  char   fstype[12];
  UINT32 pad;
} user_space_t;

_Static_assert(sizeof(user_space_t) == 32u, "statfs ABI drift");

/* Register/remove a mount. "/" is reserved for the boot root. */
int vfs_mount_add(const char *path, vfs_fs_t *fs, const char *dev,
                  const char *fstype, int readonly);
int vfs_mount_remove(const char *path);
/* Force an active mount read-only (hot-unplug safety). Both the mount row
 * and its back-end view are marked so every write path sees the change.
 * Returns 0 when the mount exists, -1 otherwise. */
int vfs_mount_mark_ro(const char *path);
const vfs_mount_t *vfs_mount_at(UINT32 index);
UINT32 vfs_mount_count(void);
const vfs_mount_t *vfs_mount_find_path(const char *path);

/* Resolve a path to (inode, back end). Returns 0 when absent. Symlinks in
 * intermediate components are followed; the final component is followed too
 * unless flags contains VFS_RESOLVE_NOFOLLOW_FINAL (lstat/readlink). */
UINT32 vfs_resolve_path(const char *path, vfs_fs_t **out_fs);
UINT32 vfs_resolve_path_flags(const char *path, vfs_fs_t **out_fs,
                              UINT32 flags);

/* Split `path` in place at the last '/', resolve its parent and return the
 * back end that owns the leaf. Refuses a mount point itself as a leaf. */
int vfs_resolve_parent(char *path, vfs_fs_t **out_fs, UINT32 *parent,
                       char **leaf);

/* Path-level operations that must use the back end of the resolved mount,
 * not the boot root. */
int vfs_mount_unlink_path(const char *path);
/* Same work, but the answer is the reason: 0, or one of SVC_ENOENT /
 * SVC_ENOTDIR / SVC_ENOTEMPTY / SVC_EROFS / SVC_EACCES / SVC_EBUSY /
 * SVC_ENOTSUP / SVC_EIO / SVC_EINVAL. Use this when the caller can word the
 * failure for the user; `vfs_mount_unlink_path()` stays for callers that
 * only branch on success. */
int vfs_mount_unlink_code(const char *path);
int vfs_mount_rmdir_path(const char *path);
/* Returns 0, -1 (path problem) or one of the two answers below that tell the
 * caller a move is possible but needs a copy: a bare -1 could not be told
 * apart from "no such file", so `mv` reported every cross-file-system move
 * as an impossible one. */
#define VFS_RENAME_EXDEV (-2) /* two different back ends */
#define VFS_RENAME_NOSYS (-3) /* back end has no rename, or is read-only */
int vfs_mount_link_path(const char *from, const char *to);
/* Create a symbolic link at `linkpath` whose stored target is `target`
 * verbatim (relative targets are resolved against the link's parent when the
 * link is followed). Returns 0 or a negative SVC_* reason. */
int vfs_mount_symlink_code(const char *target, const char *linkpath);
/* Read the target of the symlink at `path` without following the final
 * component. Returns the copied byte count, or a negative SVC_* reason. */
int vfs_mount_readlink_path(const char *path, char *buf, UINT32 cap);
int vfs_mount_rename_path(const char *old_path, const char *new_path);

#endif /* NOVUS_VFS_MOUNT_H */
