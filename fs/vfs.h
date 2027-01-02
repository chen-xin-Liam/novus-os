/**
 * Novus OS - virtual file system dispatch (M12).
 *
 * The kernel has one file system that can be the root of a running system
 * (NovusFS) and is growing two more that the installer can format with
 * (ext4, NTFS). Rather than teach every syscall three file systems, this
 * layer holds the small set of operations the kernel actually needs and
 * dispatches to whichever back end is mounted.
 *
 * Design rules kept deliberately narrow:
 *
 *   - One inode handle type (UINT32) for every back end. NovusFS inodes and
 *     ext4 inode numbers are already 32-bit; an NTFS MFT record index fits
 *     as well, so the syscall ABI (user_stat_t, user_dirent_t) does not
 *     change when the root file system changes.
 *   - Path walking lives here, once. A back end only has to resolve a
 *     single component, which is where the three file systems actually
 *     differ.
 *   - No allocation, no blocking, no unbounded copies: every operation is
 *     called from a syscall on a task stack.
 */

#ifndef NOVUS_VFS_H
#define NOVUS_VFS_H

#include "kernel.h"
#include "novusfs.h"

/* Which file system a mount is. */
typedef enum {
  VFS_KIND_NOVUSFS = 0,
  VFS_KIND_EXT4 = 1,
  VFS_KIND_NTFS = 2,   /* reserved: name only, no back end */
  VFS_KIND_FAT = 3,
  VFS_KIND_ISO9660 = 4,
  VFS_KIND_EXFAT = 5,
  VFS_KIND_PROC = 6,   /* synthetic /proc (generated on read) */
  VFS_KIND_DEV = 7,    /* synthetic /dev (devtab tree) */
  VFS_KIND_SYS = 8     /* synthetic /sys (hardware tree) */
} vfs_kind_t;

/* File type bits. These are the values the syscall ABI hands to user
 * space (user_stat_t.mode, user_dirent_t.mode), so a back end must map its
 * own file types onto them. */
#define VFS_MODE_FILE 1u
#define VFS_MODE_DIR  2u
#define VFS_MODE_LINK 3u

/* Longest symbolic-link target the VFS accepts and returns. */
#define VFS_SYMLINK_MAX 255u
/* Path-resolution flag: do not follow a symlink in the final component. */
#define VFS_RESOLVE_NOFOLLOW_FINAL 1u

/* Longest path component the dispatch layer copies. Matches NovusFS so a
 * name is never silently truncated on the way down. */
#define VFS_NAME_MAX NOVUSFS_NAME_MAX

/* Longest whole path. Must match FS_PATH_MAX in kernel/trap.c, the size of
 * the buffer the syscall layer fills; a path copy must never be sized by
 * the component limit, or a deep path is silently cut in half. */
#define VFS_PATH_MAX 256u

/* Deepest path the dispatch layer can be handed. A component costs at least
 * one character plus the separator that follows it, so VFS_PATH_MAX bounds the
 * component count; the path walkers size their "step back out of .." stack
 * from this instead of a magic number that could drift away from the limit. */
#define VFS_MAX_DEPTH (VFS_PATH_MAX / 2u + 1u)

typedef struct vfs_fs vfs_fs_t;

/* Directory enumeration callback: one call per entry, in directory order. */
typedef void (*vfs_readdir_cb)(void *ctx, UINT32 ino, const char *name);

struct vfs_fs {
  vfs_kind_t kind;
  void      *ctx;   /* novusfs_fs_t *, ext4_fs_t *, ntfs_fs_t * */
  UINT32     root;  /* inode / MFT record number of the root directory */
  /* 1 = the root survives a reboot (a real disk), 0 = a live image. */
  UINT8      persistent;
  /* 1 = a read-only volume (FAT/ISO9660 media). Write syscalls refuse
   * before reaching the back end; the adapters also return -1. */
  UINT8      readonly;

  /* Resolve one component inside `dir`. Returns 0 when absent. */
  UINT32 (*lookup)(vfs_fs_t *fs, UINT32 dir, const char *name);
  /* Create a file or a directory inside `dir`; returns the new inode or 0. */
  UINT32 (*creat)(vfs_fs_t *fs, UINT32 dir, const char *name);
  UINT32 (*mkdir)(vfs_fs_t *fs, UINT32 dir, const char *name);
  int    (*unlink)(vfs_fs_t *fs, UINT32 dir, const char *name);
  /* Optional same-volume hard link to an existing inode. */
  int    (*link)(vfs_fs_t *fs, UINT32 ino, UINT32 dir, const char *name);
  /* Read/write at a byte offset; returns the byte count or a negative error. */
  INT64  (*read)(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len);
  INT64  (*write)(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                  UINT32 len);
  /* Size and type of one inode; either output may be NULL. */
  int    (*stat)(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode);
  int    (*readdir)(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg);
  /* Flush metadata; 0 on success. */
  int    (*sync)(vfs_fs_t *fs);
  /* Move a directory entry. Both parents are already resolved by the caller;
   * back ends leave this NULL when they cannot implement an atomic rename
   * (e.g. a read-only or foreign file system). */
  int    (*rename)(vfs_fs_t *fs, UINT32 olddir, const char *oldname,
                   UINT32 newdir, const char *newname);
  /* Drop every byte of `ino` and hand its blocks back; the size becomes 0.
   * NULL when the back end has no way to give storage back (NTFS today, and
   * every read-only volume), in which case the caller falls back to removing
   * the entry and creating it again. */
  int    (*trunc)(vfs_fs_t *fs, UINT32 ino);
  /* Total and free bytes of the volume. Bytes rather than blocks so the
   * caller never has to know a back end's block size; `free` means "a write
   * of this many bytes can still succeed", so it counts only space the
   * allocator can actually hand out, not metadata. `fstype`, when not NULL,
   * receives a display name for the back end. NULL when the back end has no
   * counter to report (FAT/ISO9660 media, or a mount that never finished).
   * Outputs are written only on success. */
  int    (*statfs)(vfs_fs_t *fs, UINT64 *total_bytes, UINT64 *free_bytes,
                   const char **fstype);
  /* Optional symbolic-link operations. `symlink` creates `name` in `dir`
   * holding `target` verbatim and returns 0 or -1; `readlink` copies up to
   * `cap` target bytes into `buf` and returns the copied count, or -1 when
   * the inode is not a symbolic link. NULL on back ends without support. */
  int    (*symlink)(vfs_fs_t *fs, UINT32 dir, const char *name,
                    const char *target);
  int    (*readlink)(vfs_fs_t *fs, UINT32 ino, char *buf, UINT32 cap);
};

/* ---- the root the syscalls talk to ------------------------------------ */

/* The mounted root, or NULL when no file system is mounted. The NovusFS
 * view is derived from novusfs_root() on every call, so there is exactly
 * one source of truth for "which file system is the root". */
vfs_fs_t *vfs_root(void);

/* Make an ext4/NTFS mount the root. Passing NULL restores the NovusFS
 * view. */
void vfs_set_root(vfs_fs_t *fs);

/* 1 when the root lives on a disk and survives a reboot, 0 for a live
 * image in reserved pages. */
int vfs_root_persistent(void);

const char *vfs_kind_name(vfs_kind_t kind);

/* ---- path helpers, shared by every back end --------------------------- */

/* Walk an absolute or relative path. A leading '/' restarts at the root,
 * empty components are skipped, and "." / ".." are ordinary entries. */
UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path);

/* Split a path into the parent directory and the leaf name, in place:
 * the byte at the last '/' becomes NUL and *leaf points after it. */
int vfs_parent_path(vfs_fs_t *fs, char *path, UINT32 *parent, char **leaf);

/* 1 when `name` is exactly "." or "..". Resolution treats both as ordinary
 * entries (a back end may hold them, and `/a/../b` has to work), but they are
 * never a *leaf* for remove or rename: those act on the entry itself, and the
 * two dot entries are the directory's own identity and its parent link.
 * NovusFS stores them literally, so removing "." emptied the directory's last
 * record and freed its inode while the name stayed in the parent (the next
 * file to reuse that number appeared under it), and renaming *from* "." put
 * the directory's second name on something it never owned. */
static inline int vfs_name_is_dot(const char *name) {
  if (name == NULL || name[0] != '.') {
    return 0;
  }
  if (name[1] == '\0') {
    return 1;
  }
  return (name[1] == '.' && name[2] == '\0') ? 1 : 0;
}

/* Count the user-visible entries of a directory, skipping the synthetic
 * "." and ".." records that some back ends report. Returns 0 on success. */
int vfs_dir_entry_count(vfs_fs_t *fs, UINT32 ino, UINT32 *count);

/* Remove a file, or an empty directory, by path. Returns 0 on success and
 * -1 on failure (including a non-empty directory, which is refused so the
 * shell's `rm` has to recurse explicitly). */
int vfs_unlink_path(vfs_fs_t *fs, const char *path);

/* Rename `old_path` to `new_path` (either absolute or relative to the
 * root). Returns 0 on success, -1 when the back end lacks rename support or
 * either path cannot be split. */
int vfs_rename_path(vfs_fs_t *fs, const char *old_path, const char *new_path);

/* Read or write a whole small file by path. The file is created when it
 * is missing (write only). Both return 0 on success and -1 on failure;
 * the read requires the file to be exactly `len` bytes long.
 *
 * The write replaces the file: writing fewer bytes than the file already
 * holds shrinks it, it does not leave the old tail behind. A back end that
 * cannot give the tail blocks back answers -6 instead of pretending. */
int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len);
/* Create the missing components of `path` as directories. */
int vfs_mkdir_path(vfs_fs_t *fs, const char *path);
/* Make the content of `path` exactly `buf[0..len)` - see the comment above
 * vfs_read_file for the shrink rule and for -6.
 *
 * Returns 0 only when the content also reached the medium: the commit flush
 * at the end is part of the operation. -7 means the bytes were handed to the
 * back end but the flush that makes them durable failed (on NovusFS the redo
 * is in the WAL and the mount pointer is not), so a power cut would lose the
 * write. Callers must treat -7 as "not saved", not as a partial success. */
int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len);

/* Empty the file `ino` (size 0, blocks back). Returns 0 on success, -1 when
 * the inode is not a file, the volume is read-only, or the back end failed.
 *
 * This is what an open with O_TRUNC means, and why it cannot be faked with a
 * write: writing `len` bytes at offset 0 leaves everything the file already
 * held past `len` in place, so `echo short > f` over a longer f kept the old
 * tail. The syscall layer used to reach for unlink + creat instead, which
 * destroys the entry outright if the create then fails. */
int vfs_truncate(vfs_fs_t *fs, UINT32 ino);

/* Append `len` bytes at the current end of `ino`, independent of any caller
 * cursor: this is what open(O_APPEND) means. The end is read from the back end
 * on every call, so a second writer that grew the file between two writes
 * cannot make these bytes land in the middle of it.
 *
 * Returns the byte count written (a short count is possible, as with write()),
 * or a negative value with nothing appended: -1 for a missing inode, a
 * non-file, a read-only volume or a refused back-end write, -5 when the back
 * end has no stat so the end is unknown. `end`, when not NULL, receives the new
 * size on success. */
INT64 vfs_append_write(vfs_fs_t *fs, UINT32 ino, const void *buf, UINT32 len,
                       UINT64 *end);

/* Space of the volume that holds `path`: total and free bytes, 0 on success.
 * Answers for the back end the path resolves to, so a mount point reports its
 * own disk rather than the boot root. -1 when the path is absent or the back
 * end has no statfs. `fstype`, when not NULL, receives the back end's name. */
int vfs_space_path(const char *path, UINT64 *total_bytes, UINT64 *free_bytes,
                   const char **fstype);

/* ---- NovusFS adapter -------------------------------------------------- */

/* Exercise the dispatch layer on the mounted root: create, write, read,
 * stat, list and remove one file. Returns 0 on success, -1 on failure,
 * and 0 without a root (a live medium has nothing to test). */
int vfs_selftest(void);

/* Fill caller-owned storage with the NovusFS adapter. Needed once per
 * mounted volume: a static singleton cannot describe several mounts. */
void vfs_novusfs_init(vfs_fs_t *view, novusfs_fs_t *fs);

/* Wrap a NovusFS instance as a vfs_fs_t. The returned pointer is static
 * storage owned by this layer; the caller keeps the novusfs_fs_t. */
vfs_fs_t *vfs_novusfs_wrap(novusfs_fs_t *fs);

#endif /* NOVUS_VFS_H */
