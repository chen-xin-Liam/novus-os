/**
 * Novus OS - mount point table and mount-aware path resolution.
 *
 * No allocation, no recursion into the VFS helpers: resolution walks the
 * path once, component by component, and switches back ends whenever the
 * accumulated prefix is a registered mount. The cost is O(depth * 8).
 */
#include "vfs_mount.h"
#include "../kernel/errno.h"

static vfs_mount_t g_mounts[VFS_MOUNT_MAX];

static UINTN m_len(const char *s, UINTN cap) {
  UINTN n = 0;

  if (s == NULL) {
    return 0;
  }
  while (n < cap && s[n] != '\0') {
    n++;
  }
  return n;
}

static int m_eq(const char *a, const char *b) {
  UINTN i = 0;

  if (a == NULL || b == NULL) {
    return 0;
  }
  for (;; i++) {
    if (a[i] != b[i]) {
      return 0;
    }
    if (a[i] == '\0') {
      return 1;
    }
  }
}

static void m_copy(char *dst, UINTN cap, const char *src) {
  UINTN i = 0;

  if (src != NULL) {
    while (i + 1u < cap && src[i] != '\0') {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

const vfs_mount_t *vfs_mount_find_path(const char *path) {
  UINT32 i;

  if (path == NULL || path[0] != '/') {
    return NULL;
  }
  for (i = 0; i < VFS_MOUNT_MAX; i++) {
    if (g_mounts[i].active != 0u && m_eq(g_mounts[i].path, path)) {
      return &g_mounts[i];
    }
  }
  return NULL;
}

const vfs_mount_t *vfs_mount_at(UINT32 index) {
  return (index < VFS_MOUNT_MAX) ? &g_mounts[index] : NULL;
}

UINT32 vfs_mount_count(void) {
  UINT32 i;
  UINT32 n = 0;

  for (i = 0; i < VFS_MOUNT_MAX; i++) {
    if (g_mounts[i].active != 0u) {
      n++;
    }
  }
  return n;
}

int vfs_mount_add(const char *path, vfs_fs_t *fs, const char *dev,
                  const char *fstype, int readonly) {
  UINT32 i;
  UINT32 free_slot = VFS_MOUNT_MAX;

  if (path == NULL || path[0] != '/' || fs == NULL ||
      m_len(path, VFS_PATH_MAX) >= VFS_PATH_MAX) {
    return -1;
  }
  for (i = 0; i < VFS_MOUNT_MAX; i++) {
    if (g_mounts[i].active != 0u && m_eq(g_mounts[i].path, path)) {
      return -1; /* already mounted: umount first */
    }
    if (g_mounts[i].active == 0u && free_slot == VFS_MOUNT_MAX) {
      free_slot = i;
    }
  }
  if (free_slot == VFS_MOUNT_MAX) {
    return -1;
  }
  memset(&g_mounts[free_slot], 0, sizeof(g_mounts[free_slot]));
  m_copy(g_mounts[free_slot].path, sizeof(g_mounts[free_slot].path), path);
  m_copy(g_mounts[free_slot].dev, sizeof(g_mounts[free_slot].dev), dev);
  m_copy(g_mounts[free_slot].fstype, sizeof(g_mounts[free_slot].fstype),
         fstype);
  g_mounts[free_slot].fs = fs;
  g_mounts[free_slot].readonly = (UINT8)(readonly != 0);
  g_mounts[free_slot].active = 1;
  fs->readonly = (UINT8)(readonly != 0);
  return 0;
}

int vfs_mount_mark_ro(const char *path) {
  UINT32 i;

  if (path == NULL) {
    return -1;
  }
  for (i = 0; i < VFS_MOUNT_MAX; i++) {
    if (g_mounts[i].active != 0u && m_eq(g_mounts[i].path, path)) {
      g_mounts[i].readonly = 1u;
      if (g_mounts[i].fs != NULL) {
        g_mounts[i].fs->readonly = 1u;
      }
      return 0;
    }
  }
  return -1;
}

int vfs_mount_remove(const char *path) {
  UINT32 i;

  if (path == NULL || m_eq(path, "/")) {
    return -1; /* the boot root cannot be unmounted */
  }
  for (i = 0; i < VFS_MOUNT_MAX; i++) {
    if (g_mounts[i].active != 0u && m_eq(g_mounts[i].path, path)) {
      memset(&g_mounts[i], 0, sizeof(g_mounts[i]));
      return 0;
    }
  }
  return -1;
}

UINT32 vfs_resolve_path(const char *path, vfs_fs_t **out_fs) {
  /* One frame per directory the walk has entered. ".." has to land in the
   * volume that actually holds the parent, which is not always the volume the
   * current directory is on: /disk0 is a mount point, so its ".." is back on
   * the root file system, not /disk0's own root. Saving (fs, inode) per step
   * is what makes that come out right; saving only the text of the path would
   * have to re-resolve it and could pick a different mount. */
  struct walk_frame {
    UINTN     alen; /* length of `acc` at this point, for truncation */
    vfs_fs_t *fs;
    UINT32    ino;
  };
  struct walk_frame stack[VFS_MAX_DEPTH];
  UINT32     depth = 1u;
  char       acc[VFS_PATH_MAX];
  const char *p = path;
  vfs_fs_t   *fs = vfs_root();
  UINT32      cur;
  UINTN       alen = 0;

  if (fs == NULL || path == NULL) {
    return 0;
  }
  cur = fs->root;
  acc[0] = '\0';
  stack[0].alen = 0u;
  stack[0].fs = fs;
  stack[0].ino = cur;
  if (out_fs != NULL) {
    *out_fs = fs;
  }
  while (*p != '\0') {
    char          comp[VFS_NAME_MAX + 1u];
    UINTN         n = 0;
    const vfs_mount_t *m;

    while (*p == '/') {
      p++;
    }
    while (*p != '\0' && *p != '/') {
      if (n >= VFS_NAME_MAX) {
        return 0;
      }
      comp[n++] = *p++;
    }
    if (n == 0u) {
      continue;
    }
    comp[n] = '\0';
    /* "." and ".." belong to the walk, not to a back end's directory: a
     * FAT/exFAT root holds no ".." record at all (ISO9660 spells it 0x2A), so
     * asking the volume made the same address resolve on one file system and
     * fail on the next. ".." at a root stays at that root - a mount point
     * hides the directory it was mounted over. */
    if (n == 1u && comp[0] == '.') {
      continue;
    }
    if (n == 2u && comp[0] == '.' && comp[1] == '.') {
      if (depth > 1u) {
        depth--;
      }
      alen = stack[depth - 1u].alen;
      fs = stack[depth - 1u].fs;
      cur = stack[depth - 1u].ino;
      acc[alen] = '\0';
      if (out_fs != NULL) {
        *out_fs = fs;
      }
      continue;
    }
    if (alen + 1u + n + 1u > sizeof(acc)) {
      return 0;
    }
    acc[alen++] = '/';
    for (UINTN k = 0; k <= n; k++) {
      acc[alen + k] = comp[k];
    }
    alen += n;

    /* A mount point replaces the directory entry: the mounted volume's
     * root is what a path below the prefix resolves against. */
    m = vfs_mount_find_path(acc);
    if (m != NULL && m->fs != NULL && !m_eq(acc, "/")) {
      fs = m->fs;
      cur = fs->root;
      if (out_fs != NULL) {
        *out_fs = fs;
      }
    } else {
      cur = fs->lookup(fs, cur, comp);
      if (cur == 0u) {
        return 0;
      }
    }
    if (depth >= VFS_MAX_DEPTH) {
      return 0; /* deeper than any path VFS_PATH_MAX can name */
    }
    stack[depth].alen = alen;
    stack[depth].fs = fs;
    stack[depth].ino = cur;
    depth++;
  }
  return cur;
}

int vfs_space_path(const char *path, UINT64 *total_bytes, UINT64 *free_bytes,
                   const char **fstype) {
  vfs_fs_t *fs = NULL;
  UINT32    ino;

  if (path == NULL || total_bytes == NULL || free_bytes == NULL) {
    return -1;
  }
  /* Resolving the path (not just its leading mount prefix) is what makes a
   * typo answer -1 instead of reporting the root disk's numbers, and it is
   * also how a mount point below "/" is reached at all. */
  ino = vfs_resolve_path(path, &fs);
  if (ino == 0u || fs == NULL || fs->statfs == NULL) {
    return -1;
  }
  return fs->statfs(fs, total_bytes, free_bytes, fstype);
}

int vfs_resolve_parent(char *path, vfs_fs_t **out_fs, UINT32 *parent,
                       char **leaf) {
  UINTN    len;
  UINTN    split;
  vfs_fs_t *fs;

  if (path == NULL || out_fs == NULL || parent == NULL || leaf == NULL) {
    return -1;
  }
  len = m_len(path, VFS_PATH_MAX);
  if (len == 0u || len >= VFS_PATH_MAX) {
    return -1;
  }
  while (len > 0u && path[len - 1u] == '/') {
    path[--len] = '\0';
  }
  if (len == 0u || vfs_mount_find_path(path) != NULL) {
    return -1; /* a mount point is not a removable directory entry */
  }
  split = len;
  while (split > 0u && path[split - 1u] != '/') {
    split--;
  }
  *leaf = path + split;
  if ((*leaf)[0] == '\0' ||
      m_len(*leaf, VFS_NAME_MAX + 1u) > VFS_NAME_MAX) {
    return -1;
  }
  if (split == 0u) {
    fs = vfs_root();
    if (fs == NULL) {
      return -1;
    }
    *parent = fs->root;
    *out_fs = fs;
    return 0;
  }
  path[split - 1u] = '\0';
  *parent = vfs_resolve_path(path, &fs);
  if (*parent == 0u || fs == NULL) {
    return -1;
  }
  *out_fs = fs;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Path-level operations on the resolved back end                       */
/* ------------------------------------------------------------------ */

/* One spelling for every comparison in this file.
 *
 * The path reaching the remove/rename entry points is the raw content of a
 * syscall buffer, so `/Novus/x`, `//Novus/x`, `///Novus//x` and `Novus/x`
 * (relative to the root) all name the same entry. The mount table and the
 * /Novus guard keep canonical strings, and a raw comparison against them
 * lets `//Novus/sh.bin` through the guard - the guard then resolves it and
 * deletes a program out of the boot root. The shell happens to fold slashes
 * before it calls in, which is exactly why the hole stayed invisible: the
 * protection has to hold for programs that do not.
 *
 * Canonical form: absolute, single slashes, no trailing slash, no component
 * folding - "." and ".." are directory entries to a back end, not spelling,
 * and resolving them here would invent a lookup the file system may not
 * have. A bare "/" is refused: it is not a removable entry and not a move
 * target. */
static int canon_path(char *dst, UINTN cap, const char *src) {
  UINTN o = 0;
  UINTN i = 0;

  if (dst == NULL || src == NULL || cap < 2u) {
    return -1;
  }
  while (src[i] != '\0') {
    UINTN start;

    if (src[i] == '/') {
      i++;
      continue;
    }
    start = i;
    while (src[i] != '\0' && src[i] != '/') {
      i++;
    }
    dst[o++] = '/';
    if (o + (i - start) >= cap) {
      return -1; /* would be cut short: refuse instead of acting on a prefix */
    }
    while (start < i) {
      dst[o++] = src[start++];
    }
  }
  if (o == 0u) {
    return -1;
  }
  dst[o] = '\0';
  return 0;
}

/* /Novus is the system tree: programs may read it, run what is in it, and
 * the installer (writing through the filesystem directly, not through this
 * layer) may populate it. What they may not do is remove or move parts of
 * it - the built-in applications and the kernel's own files live there, and
 * a desktop where a mis-click in the file manager can delete the file
 * manager is not one worth shipping. */
static int path_is_system(const char *p) {
  static const char sys[] = "/Novus";
  UINT32 i;

  if (p == NULL) {
    return 0;
  }
  for (i = 0u; sys[i] != '\0'; i++) {
    if (p[i] != sys[i]) {
      return 0;
    }
  }
  return (p[i] == '\0' || p[i] == '/') ? 1 : 0;
}

/* Mutating through dot-dot can bypass the system-tree and mount guards. */
static int mutation_path_clean(const char *p) {
  while (*p) {
    const char *first = ++p;
    while (*p && *p != '/') p++;
    if (first[0] == '.' && (p - first == 1 ||
        (p - first == 2 && first[1] == '.'))) return 0;
  }
  return 1;
}

static int vfs_mount_remove_path(const char *path, int directory_only) {
  char copy[VFS_PATH_MAX];
  vfs_fs_t *fs;
  UINT32 parent, ino, entries = 0u;
  UINT16 mode = 0;
  char *leaf;

  if (canon_path(copy, sizeof(copy), path) != 0 || !mutation_path_clean(copy))
    return SVC_EINVAL;
  if (vfs_mount_find_path(copy) != NULL) return SVC_EBUSY;
  if (path_is_system(copy)) return SVC_EACCES;
  if (vfs_resolve_parent(copy, &fs, &parent, &leaf) != 0) return SVC_ENOENT;
  if (fs->readonly) return SVC_EROFS;
  if (fs->unlink == NULL) return SVC_ENOTSUP;
  ino = fs->lookup(fs, parent, leaf);
  if (ino == 0u) return SVC_ENOENT;
  if (fs->stat(fs, ino, NULL, &mode) != 0) return SVC_EIO;
  if (directory_only && mode != VFS_MODE_DIR) return SVC_ENOTDIR;
  if (mode == VFS_MODE_DIR) {
    if (vfs_dir_entry_count(fs, ino, &entries) != 0) return SVC_EIO;
    if (entries != 0u) return SVC_ENOTEMPTY;
  }
  return fs->unlink(fs, parent, leaf) == 0 ? 0 : SVC_EIO;
}

int vfs_mount_unlink_path(const char *path) {
  return vfs_mount_remove_path(path, 0) == 0 ? 0 : -1;
}

/* Same refusal set as `vfs_mount_rmdir_path()`, but for a delete that may hit
 * a plain file. The two-answer wrapper above is what every in-kernel caller
 * uses, and it throws away the reason: "the folder is not empty", "this is a
 * read-only ISO", "that page belongs to the program tree" and "the back end
 * failed" all came back as -1, so the shell and the file manager had to print
 * one sentence covering all four. The syscall path reads this instead. */
int vfs_mount_unlink_code(const char *path) {
  return vfs_mount_remove_path(path, 0);
}

int vfs_mount_rmdir_path(const char *path) {
  return vfs_mount_remove_path(path, 1);
}

int vfs_mount_link_path(const char *from, const char *to) {
  char src_path[VFS_PATH_MAX], dst_path[VFS_PATH_MAX], *leaf;
  vfs_fs_t *src = NULL, *dst = NULL;
  UINT32 ino, parent;

  if (canon_path(src_path, sizeof(src_path), from) != 0 ||
      canon_path(dst_path, sizeof(dst_path), to) != 0 ||
      !mutation_path_clean(src_path) || !mutation_path_clean(dst_path) ||
      path_is_system(src_path) || path_is_system(dst_path) ||
      vfs_mount_find_path(dst_path) != NULL) return -1;
  ino = vfs_resolve_path(src_path, &src);
  if (ino == 0 || vfs_resolve_parent(dst_path, &dst, &parent, &leaf) != 0) return -1;
  if (src != dst) return VFS_RENAME_EXDEV;
  if (src->link == NULL || src->readonly) return VFS_RENAME_NOSYS;
  return src->link(src, ino, parent, leaf);
}

int vfs_mount_rename_path(const char *old_path, const char *new_path) {
  char     oc[VFS_PATH_MAX];
  char     nc[VFS_PATH_MAX];
  vfs_fs_t *ofs;
  vfs_fs_t *nfs;
  UINT32    oparent;
  UINT32    nparent;
  char     *oleaf;
  char     *nleaf;

  if (old_path == NULL || new_path == NULL) {
    return -1;
  }
  if (canon_path(oc, sizeof(oc), old_path) != 0 ||
      canon_path(nc, sizeof(nc), new_path) != 0) {
    return -1;
  }
  if (!mutation_path_clean(oc) || !mutation_path_clean(nc) ||
      path_is_system(oc) || path_is_system(nc) ||
      vfs_mount_find_path(oc) != NULL || vfs_mount_find_path(nc) != NULL) {
    return -1;
  }
  if (vfs_resolve_parent(oc, &ofs, &oparent, &oleaf) != 0 ||
      vfs_resolve_parent(nc, &nfs, &nparent, &nleaf) != 0) {
    return -1;
  }
  if (vfs_name_is_dot(oleaf) || vfs_name_is_dot(nleaf)) {
    kputs("[VFS] rename_path: refusing \".\" or \"..\": ");
    kputs(old_path);
    kputs(" -> ");
    kputs(new_path);
    kputs("\n");
    return -1;
  }
  /* Inodes are only meaningful inside their own back end. */
  if (ofs != nfs) {
    return VFS_RENAME_EXDEV;
  }
  if (ofs->readonly != 0u || ofs->rename == NULL) {
    return VFS_RENAME_NOSYS;
  }
  return ofs->rename(ofs, oparent, oleaf, nparent, nleaf);
}
