/**
 * Novus OS - virtual file system dispatch (M12).
 *
 * See fs/vfs.h for the contract. This file holds the NovusFS adapter (the
 * reference back end), the shared path walk, and the root registry; the
 * ext4 and NTFS back ends register themselves the same way.
 */

#include "kernel.h"
#include "novus/block.h"
#include "vfs.h"
#include "novusfs.h"
#include "../kernel/klog_store.h"

/* Bounded length, defined below the dispatch table; mkdir_path needs the
 * bound before that point. */
static UINTN vfs_strlen(const char *s, UINTN cap);

/* ------------------------------------------------------------------ */
/* NovusFS adapter                                                      */
/* ------------------------------------------------------------------ */

/* Kernel-owned boot archives are reached only by the diagnostic service.
 * Check leaves at the backend boundary so alternate paths cannot open them. */
static int nv_boot_archive(vfs_fs_t *fs, UINT32 dir, const char *name) {
  novusfs_fs_t *n = (novusfs_fs_t *)fs->ctx;
  UINT32 ino;

  if (name == NULL || vfs_strlen(name, sizeof(KLOG_STORE_SLOT0)) !=
                         sizeof(KLOG_STORE_SLOT0) - 1u ||
      (memcmp(name, KLOG_STORE_SLOT0, sizeof(KLOG_STORE_SLOT0)) != 0 &&
       memcmp(name, KLOG_STORE_SLOT1, sizeof(KLOG_STORE_SLOT1)) != 0)) return 0;
  ino = novusfs_dir_lookup(n, fs->root, "Novus");
  if (ino == 0u) return 0;
  ino = novusfs_dir_lookup(n, ino, "logs");
  if (ino == 0u) return 0;
  ino = novusfs_dir_lookup(n, ino, "boot");
  return ino != 0u && ino == dir;
}

static UINT32 nv_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  if (nv_boot_archive(fs, dir, name)) return 0u;
  return novusfs_dir_lookup((novusfs_fs_t *)fs->ctx, dir, name);
}

static UINT32 nv_creat(vfs_fs_t *fs, UINT32 dir, const char *name) {
  if (nv_boot_archive(fs, dir, name)) return 0u;
  return novusfs_creat((novusfs_fs_t *)fs->ctx, dir, name);
}

static UINT32 nv_mkdir(vfs_fs_t *fs, UINT32 dir, const char *name) {
  if (nv_boot_archive(fs, dir, name)) return 0u;
  return novusfs_mkdir((novusfs_fs_t *)fs->ctx, dir, name);
}

static int nv_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  if (nv_boot_archive(fs, dir, name)) return -1;
  return novusfs_unlink((novusfs_fs_t *)fs->ctx, dir, name);
}

static INT64 nv_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                     UINT32 len) {
  return novusfs_read((novusfs_fs_t *)fs->ctx, ino, off, buf, len);
}

static int nv_link(vfs_fs_t *fs, UINT32 ino, UINT32 dir, const char *name) {
  if (nv_boot_archive(fs, dir, name)) return -1;
  return novusfs_link((novusfs_fs_t *)fs->ctx, ino, dir, name);
}

static INT64 nv_write(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                      UINT32 len) {
  return novusfs_write((novusfs_fs_t *)fs->ctx, ino, off, buf, len);
}

static int nv_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  UINT16 raw = 0u;
  int    rc;

  rc = novusfs_stat((novusfs_fs_t *)fs->ctx, ino, size, mode != NULL ? &raw : NULL);
  if (rc != 0) {
    return rc;
  }
  if (mode != NULL) {
    /* Free (or otherwise unknown) mode bytes must not masquerade as a
     * regular file: vfs_truncate and friends use mode != VFS_MODE_FILE to
     * refuse stale inode numbers. */
    *mode = raw == NOVUSFS_IDIR ? VFS_MODE_DIR :
            raw == NOVUSFS_ILNK ? VFS_MODE_LINK :
            raw == NOVUSFS_IFILE ? VFS_MODE_FILE : 0u;
  }
  return 0;
}

static int nv_symlink(vfs_fs_t *fs, UINT32 dir, const char *name,
                      const char *target) {
  if (nv_boot_archive(fs, dir, name)) return -1;
  return novusfs_symlink((novusfs_fs_t *)fs->ctx, dir, name, target);
}

static int nv_readlink(vfs_fs_t *fs, UINT32 ino, char *buf, UINT32 cap) {
  return novusfs_readlink((novusfs_fs_t *)fs->ctx, ino, buf, cap);
}

static int nv_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  return novusfs_dir_readdir((novusfs_fs_t *)fs->ctx, dir, cb, arg);
}

static int nv_sync(vfs_fs_t *fs) {
  return novusfs_super_flush((novusfs_fs_t *)fs->ctx);
}

static int nv_rename(vfs_fs_t *fs, UINT32 olddir, const char *oldname,
                     UINT32 newdir, const char *newname) {
  if (nv_boot_archive(fs, olddir, oldname) ||
      nv_boot_archive(fs, newdir, newname)) return -1;
  return novusfs_rename((novusfs_fs_t *)fs->ctx, olddir, oldname, newdir,
                        newname);
}

static int nv_trunc(vfs_fs_t *fs, UINT32 ino) {
  return novusfs_truncate((novusfs_fs_t *)fs->ctx, ino);
}

/* Only the data area is reported: the WAL, the free bitmap, the inode table
 * and the Merkle tree live outside it and can never be handed to a file, so
 * counting them as "free" would promise space the allocator does not have.
 * data_blocks is what the bitmap covers and what balloc counts, so used bytes
 * are exactly (data_blocks - free blocks) * block_size. */
static int nv_statfs(vfs_fs_t *fs, UINT64 *total, UINT64 *freeb,
                     const char **fstype) {
  novusfs_fs_t *n = (novusfs_fs_t *)fs->ctx;
  UINT64        bs;

  if (n == NULL || n->mounted == 0u || n->sb.block_size == 0u) {
    return -1;
  }
  bs = (UINT64)n->sb.block_size;
  if (total != NULL) {
    *total = n->data_blocks * bs;
  }
  if (freeb != NULL) {
    *freeb = novusfs_balloc_free_count(n) * bs;
  }
  if (fstype != NULL) {
    /* Same spelling as vfs_kind_name(), kept here so a back-end test can link
     * this adapter without dragging in the whole dispatch layer. */
    *fstype = "NovusFS";
  }
  return 0;
}

void vfs_novusfs_init(vfs_fs_t *v, novusfs_fs_t *n) {
  memset(v, 0, sizeof(*v));
  v->kind = VFS_KIND_NOVUSFS;
  v->ctx = n;
  v->root = n->sb.root_inode;
  v->lookup = nv_lookup;
  v->creat = nv_creat;
  v->mkdir = nv_mkdir;
  v->unlink = nv_unlink;
  v->link = nv_link;
  v->read = nv_read;
  v->write = nv_write;
  v->stat = nv_stat;
  v->readdir = nv_readdir;
  v->sync = nv_sync;
  v->rename = nv_rename;
  v->trunc = nv_trunc;
  v->statfs = nv_statfs;
  v->symlink = nv_symlink;
  v->readlink = nv_readlink;
  v->persistent = (UINT8)(novusfs_root_persistent() ? 1u : 0u);
}

/* ------------------------------------------------------------------ */
/* Root registry                                                        */
/* ------------------------------------------------------------------ */

/* Two views, because there are two kinds of root: the NovusFS one, which
 * novusfs_root() owns and which can change under us, and an ext4/NTFS
 * mount the boot stage or the installer installed explicitly. */
static vfs_fs_t g_novusfs_view;
static vfs_fs_t g_mounted;
static int      g_mounted_set;

vfs_fs_t *vfs_root(void) {
  novusfs_fs_t *n;

  if (g_mounted_set) {
    return &g_mounted;
  }
  n = novusfs_root();
  if (n == NULL) {
    return NULL;
  }
  vfs_novusfs_init(&g_novusfs_view, n);
  return &g_novusfs_view;
}

void vfs_set_root(vfs_fs_t *fs) {
  if (fs == NULL) {
    g_mounted_set = 0;
    memset(&g_mounted, 0, sizeof(g_mounted));
    return;
  }
  g_mounted = *fs;
  g_mounted_set = 1;
}

vfs_fs_t *vfs_novusfs_wrap(novusfs_fs_t *fs) {
  static vfs_fs_t view;

  if (fs == NULL) {
    return NULL;
  }
  vfs_novusfs_init(&view, fs);
  return &view;
}

int vfs_root_persistent(void) {
  vfs_fs_t *fs = vfs_root();

  return (fs != NULL && fs->persistent != 0u) ? 1 : 0;
}

const char *vfs_kind_name(vfs_kind_t kind) {
  switch (kind) {
  case VFS_KIND_NOVUSFS: return "NovusFS";
  case VFS_KIND_EXT4: return "ext4";
  case VFS_KIND_NTFS: return "NTFS";
  case VFS_KIND_FAT: return "FAT";
  case VFS_KIND_EXFAT: return "exFAT";
  case VFS_KIND_ISO9660: return "ISO9660";
  case VFS_KIND_PROC: return "proc";
  case VFS_KIND_DEV: return "dev";
  case VFS_KIND_SYS: return "sys";
  default: return "unknown";
  }
}

/* ------------------------------------------------------------------ */
/* Path helpers                                                         */
/* ------------------------------------------------------------------ */

UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  /* The inode of every directory the walk has entered, so ".." can step back
   * out of one. VFS_MAX_DEPTH covers every path that fits VFS_PATH_MAX: a
   * component costs at least one character plus its separator. */
  UINT32       stack[VFS_MAX_DEPTH];
  UINT32       depth;
  UINT32       cur;
  const char  *p;
  char         work[VFS_PATH_MAX];
  char         target[VFS_SYMLINK_MAX + 1u];
  UINT32       hops = 0u;
  UINTN        wlen = 0u;

  if (fs == NULL || path == NULL) {
    return 0;
  }
  while (path[wlen] != '\0') {
    if (wlen + 1u >= sizeof(work)) {
      return 0;
    }
    work[wlen] = path[wlen];
    wlen++;
  }
  work[wlen] = '\0';

  for (;;) {
    char   acc[VFS_PATH_MAX];
    UINTN  alen = 1u;

    acc[0] = '/';
    acc[1] = '\0';
    cur = fs->root;
    stack[0] = cur;
    depth = 1u;
    p = work;
    if (*p == '/') {
      p++;
    }
    while (*p != '\0') {
      char  comp[VFS_NAME_MAX + 1u];
      UINTN n = 0;
      UINTN parent_len;

      while (*p == '/') {
        p++;
      }
      if (*p == '\0') {
        break;
      }
      while (*p != '\0' && *p != '/') {
        if (n >= VFS_NAME_MAX) {
          return 0; /* over-long component: not a name this VFS can hold */
        }
        comp[n++] = *p;
        p++;
      }
      comp[n] = '\0';
      if (n == 1u && comp[0] == '.') {
        continue;
      }
      if (n == 2u && comp[0] == '.' && comp[1] == '.') {
        if (depth > 1u) {
          depth--;
        }
        cur = stack[depth - 1u];
        if (alen > 1u) {
          while (alen > 1u && acc[alen - 1u] != '/') {
            alen--;
          }
          if (alen > 1u) {
            alen--;
          }
        }
        acc[alen] = '\0';
        continue;
      }
      parent_len = alen;
      if (alen > 1u) {
        if (alen + 1u >= sizeof(acc)) {
          return 0;
        }
        acc[alen++] = '/';
      }
      if (alen + n >= sizeof(acc)) {
        return 0;
      }
      memcpy(acc + alen, comp, n);
      alen += n;
      acc[alen] = '\0';

      cur = fs->lookup(fs, cur, comp);
      if (cur == 0) {
        return 0;
      }
      if (fs->stat != NULL && fs->readlink != NULL) {
        UINT64 size = 0;
        UINT16 mode = 0;

        if (fs->stat(fs, cur, &size, &mode) == 0 && mode == VFS_MODE_LINK) {
          char   next[VFS_PATH_MAX];
          UINTN  nl = 0u;
          int    rc;

          (void)size;
          if (hops >= 8u) {
            return 0; /* symlink loop or an unreasonable chain */
          }
          hops++;
          rc = fs->readlink(fs, cur, target, VFS_SYMLINK_MAX);
          if (rc <= 0 || rc > (int)VFS_SYMLINK_MAX) {
            return 0;
          }
          target[rc] = '\0';
          while (*p == '/') {
            p++;
          }
          if (target[0] == '/') {
            for (UINTN i = 0u; i < (UINTN)rc; i++) {
              if (nl + 1u >= sizeof(next)) return 0;
              next[nl++] = target[i];
            }
          } else {
            for (UINTN i = 0u; i < parent_len; i++) {
              if (nl + 1u >= sizeof(next)) return 0;
              next[nl++] = acc[i];
            }
            if (nl == 0u || next[nl - 1u] != '/') {
              if (nl + 1u >= sizeof(next)) return 0;
              next[nl++] = '/';
            }
            for (UINTN i = 0u; i < (UINTN)rc; i++) {
              if (nl + 1u >= sizeof(next)) return 0;
              next[nl++] = target[i];
            }
          }
          if (*p != '\0') {
            if (nl == 0u || next[nl - 1u] != '/') {
              if (nl + 1u >= sizeof(next)) return 0;
              next[nl++] = '/';
            }
            while (*p != '\0') {
              if (nl + 1u >= sizeof(next)) return 0;
              next[nl++] = *p++;
            }
          }
          next[nl] = '\0';
          memcpy(work, next, nl + 1u);
          goto restart;
        }
      }
      if (depth >= VFS_MAX_DEPTH) {
        return 0; /* deeper than any path VFS_PATH_MAX can name */
      }
      stack[depth++] = cur;
    }
    return cur;
  restart:
    ;
  }
}

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  UINT32 ino;
  INT64  n;

  if (fs == NULL || path == NULL || buf == NULL) {
    return -1;
  }
  if (fs->lookup == NULL || fs->read == NULL) {
    return -1; /* a back end without these cannot answer a read */
  }
  ino = vfs_lookup_path(fs, path);
  if (ino == 0u) {
    return -1;
  }
  n = fs->read(fs, ino, 0, buf, len);
  return (n == (INT64)len) ? 0 : -1;
}

/* Create every missing component of `path` and leave the last one as a
 * directory. A caller that wants a file at /A/B/C writes /A/B here first:
 * vfs_write_file only creates the leaf, so on a freshly formatted root
 * (which holds nothing but /Novus) the intermediate directories do not
 * exist and the write fails with a bare -1.
 *
 * Returns 0, or the step that failed: -1 bad argument, -2 a component is
 * longer than the backend accepts, -3 the backend has no mkdir, -4 mkdir
 * itself refused, -5 the path does not fit VFS_PATH_MAX. A caller that only
 * sees -1 cannot tell a name-length problem from a filesystem that has gone
 * read-only.
 *
 * -5 exists because this function walks components and never bounded the
 * total: it happily created /a/a/a/... past VFS_PATH_MAX, a tree that no
 * later call can name (lookup, write, unlink and rename all stop at the
 * buffer). Those directories can then only be removed by walking them one
 * component at a time from above. */
int vfs_mkdir_path(vfs_fs_t *fs, const char *path) {
  UINT32      cur;
  const char *p;

  if (fs == NULL || path == NULL) {
    return -1;
  }
  if (vfs_strlen(path, VFS_PATH_MAX) >= VFS_PATH_MAX) {
    kputs("[VFS] mkdir_path: path too long: ");
    kputs(path);
    kputs("\n");
    return -5;
  }
  cur = fs->root;
  p = path;
  while (*p != '\0') {
    char  comp[VFS_NAME_MAX + 1u];
    UINTN n = 0;
    UINT32 next;

    while (*p == '/') {
      p++;
    }
    while (*p != '\0' && *p != '/') {
      if (n >= VFS_NAME_MAX) {
        kputs("[VFS] mkdir_path: component too long\n");
        return -2;
      }
      comp[n++] = *p;
      p++;
    }
    if (n == 0u) {
      continue;
    }
    comp[n] = '\0';
    next = fs->lookup(fs, cur, comp);
    if (next == 0u) {
      if (fs->mkdir == NULL) {
        kputs("[VFS] mkdir_path: backend has no mkdir\n");
        return -3;
      }
      next = fs->mkdir(fs, cur, comp);
      if (next == 0u) {
        kputs("[VFS] mkdir_path: mkdir failed\n");
        return -4;
      }
    }
    cur = next;
  }
  return 0;
}

/* Write `len` bytes at offset 0, creating the leaf if it does not exist.
 * Returns 0, or the step that failed: -1 for a bad argument or a volume the
 * VFS cannot write at all (read-only mount, or a back end with no creat /
 * write), -2 when the parent directory cannot be resolved, -3 when the file
 * cannot be created, -4 when the write itself comes back short or negative,
 * -5 when the path does not fit VFS_PATH_MAX, -6 when the file being replaced
 * is longer than `len` and the back end cannot give its tail blocks back.
 * The caller cannot tell those apart from a single -1, and "the account could
 * not be saved" with no branch named is what a bug report cannot use.
 *
 * -5 is not a formality: the path is copied into a fixed buffer because
 * vfs_parent_path() splits it in place, and the copy used to stop at the
 * buffer end without a word. A path one byte too long then named the
 * *prefix* instead. When nothing sat there the write created a file under a
 * truncated name and returned success, so the caller believed the long name
 * had been written - a kernel component saving its state under a name that
 * the next boot never looks up. When something did sit there the back end's
 * creat refused and the caller got a "creat refused" that named neither the
 * real problem nor the real path. vfs_unlink_path() and vfs_rename_path()
 * already refuse instead of shortening; the write path was the one that
 * still acted on a prefix.
 *
 * The read-only check is here rather than only in the syscall layer because
 * kernel callers (timezone, language, account database, registry) come
 * through this function, and a root mounted `ro` was still being written.
 *
 * "The whole file is these bytes" also has to hold when the new image is
 * *shorter* than the old one. Writing at offset 0 alone never removes the old
 * tail: the file keeps its previous size and every byte past `len`. The
 * syscalls got this fixed with open(O_TRUNC), but the kernel's own writers
 * (the update service journal is the variable-length one: 60..120 bytes
 * depending on the message) still ended up with a file longer than what they
 * wrote. The journal's reader trusts the size it reads back, so a shorter
 * record followed by the old tail was parsed as one longer record and either
 * rejected or, worse, half-accepted. -6 is "this back end cannot shrink a
 * file", which only a back end without truncate (NTFS today) can produce. */
static INT64 write_shorter(vfs_fs_t *fs, UINT32 ino, const void *buf,
                           UINT32 len) {
  /* NovusFS hands the blocks back in the same transaction that moves the
   * size, so a failure leaves the old file whole. Doing it as truncate +
   * write would empty the file first and lose it if the write then failed. */
  if (fs->kind == VFS_KIND_NOVUSFS && fs->ctx != NULL) {
    return novusfs_replace_tail((novusfs_fs_t *)fs->ctx, ino, 0, buf, len);
  }
  if (fs->trunc == NULL) {
    kputs("[VFS] write_file: back end cannot shrink a shorter rewrite\n");
    return -6;
  }
  if (fs->trunc(fs, ino) != 0) {
    kputs("[VFS] write_file: truncate refused, file left as it was\n");
    return -1;
  }
  return fs->write(fs, ino, 0, buf, len);
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  UINT32 ino;
  UINT32 parent;
  char  *leaf;
  char   copy[VFS_PATH_MAX];
  UINTN  n = 0;
  UINT64 old_size = 0u;
  UINT16 old_mode = 0u;
  INT64  w;

  if (fs == NULL || path == NULL || buf == NULL) {
    return -1;
  }
  if (fs->readonly != 0u || fs->lookup == NULL || fs->creat == NULL ||
      fs->write == NULL) {
    kputs("[VFS] write_file: read-only volume or no back-end write: ");
    kputs(path);
    kputs("\n");
    return -1;
  }
  ino = vfs_lookup_path(fs, path);
  if (ino == 0u) {
    /* Create it: the path is copied because vfs_parent_path splits it in
     * place. A path that does not fit is refused here - the loop below stops
     * at the buffer end, so continuing would write the shortened prefix. */
    while (path[n] != '\0') {
      if (n + 1u >= sizeof(copy)) {
        kputs("[VFS] write_file: path too long: ");
        kputs(path);
        kputs("\n");
        return -5;
      }
      copy[n] = path[n];
      n++;
    }
    copy[n] = '\0';
    if (vfs_parent_path(fs, copy, &parent, &leaf) != 0) {
      kputs("[VFS] write_file: parent path not found: ");
      kputs(path);
      kputs("\n");
      return -2;
    }
    ino = fs->creat(fs, parent, leaf);
    if (ino == 0u) {
      kputs("[VFS] write_file: creat refused: ");
      kputs(path);
      kputs("\n");
      return -3;
    }
  }
  /* A rewrite into an existing, longer file is a whole-file replace too: the
   * tail past `len` has to go, or the next reader gets this record followed by
   * whatever the previous, longer one left. */
  old_size = 0u;
  old_mode = 0u;
  if (fs->stat != NULL && fs->stat(fs, ino, &old_size, &old_mode) == 0 &&
      old_mode == VFS_MODE_FILE && old_size > (UINT64)len) {
    w = write_shorter(fs, ino, buf, len);
    if (w == -6) {
      kputs("[VFS] write_file: cannot shrink a longer file: ");
      kputs(path);
      kputs("\n");
      return -6;
    }
  } else {
    w = fs->write(fs, ino, 0, buf, len);
  }
  if (w != (INT64)len) {
    /* A short or failed write is the one error a caller cannot explain on
     * its own: the fs layer already printed its own branch, this line ties
     * it to the path and the count. */
    kputs("[VFS] write_file: write returned ");
    kputs_hex((UINT64)(w < 0 ? (UINT64)(-w) : (UINT64)w));
    kputs(w < 0 ? " (negative) for " : " of ");
    kputs_hex(len);
    kputs(" bytes: ");
    kputs(path);
    kputs("\n");
    return -4;
  }
  /* The bytes being in the back end's hands is not the file being on the
   * medium. Every caller of this function is saving something it expects to
   * survive a power cut (timezone, language, account database, registry, the
   * update journal), and on NovusFS the commit point is the superblock pair
   * plus the device flush: the redo is durable but the mount pointer that
   * makes it visible is not, so a remount would resolve the old version and
   * the record would be lost even though the write "succeeded". Swallowing
   * that error was the one place the whole save path could report success
   * for data it no longer had. -7 says exactly that: written, not durable. */
  if (fs->sync != NULL && fs->sync(fs) != 0) {
    kputs("[VFS] write_file: written but the commit flush failed: ");
    kputs(path);
    kputs("\n");
    return -7;
  }
  return 0;
}

/* Empty a file through the back end. See fs/vfs.h for why a write cannot do
 * this job and why the entry is not removed instead. */
int vfs_truncate(vfs_fs_t *fs, UINT32 ino) {
  UINT64 size = 0;
  UINT16 mode = 0;

  if (fs == NULL || fs->readonly != 0u || fs->stat == NULL) {
    return -1;
  }
  if (fs->stat(fs, ino, &size, &mode) != 0 || mode != VFS_MODE_FILE) {
    kputs("[VFS] truncate: not a file\n");
    return -1;
  }
  if (size == 0u) {
    return 0; /* already empty */
  }
  if (fs->trunc == NULL) {
    kputs("[VFS] truncate: back end has no truncate\n");
    return -1;
  }
  if (fs->trunc(fs, ino) != 0) {
    kputs("[VFS] truncate: back end refused\n");
    return -1;
  }
  return 0;
}

/* Write at the current end of `ino`, whatever cursor the caller holds. This is
 * the whole of O_APPEND, and it lives here rather than in the syscall layer so
 * the append point is decided from the back end's own size on every write.
 *
 * O_APPEND was defined in apps/src/sys.rs and honoured nowhere: SYS_OPEN took
 * the flag, acted on bit 0 (create) and 0x200 (truncate), and dropped the rest,
 * so a program that appended to a log wrote at offset 0 and rewrote the first
 * record of the file on every run instead of adding one. The shell's `>>` only
 * looked right because it seeked to the end itself before writing; any other
 * caller of open(O_APPEND) got a file whose length never grew.
 *
 * Returning the count rather than 0 keeps the syscall layer able to hand a
 * short write back the way read()/write() do. A negative answer means nothing
 * was appended: -1 for a missing inode, a non-file, a read-only volume or a
 * failed back-end write, -5 when the back end has no stat (so the end is
 * unknown - appending to offset 0 from there is the bug this replaces). `end`,
 * when not NULL, receives the new size so the caller can leave its descriptor
 * at the append point instead of guessing. */
INT64 vfs_append_write(vfs_fs_t *fs, UINT32 ino, const void *buf, UINT32 len,
                       UINT64 *end) {
  UINT64 size = 0;
  UINT16 mode = 0;
  INT64  w;

  if (end != NULL) {
    *end = 0u;
  }
  if (fs == NULL || ino == 0u || buf == NULL) {
    return -1;
  }
  if (fs->readonly != 0u || fs->write == NULL || fs->stat == NULL) {
    kputs("[VFS] append: read-only volume or no back-end write\n");
    return fs->stat == NULL ? -5 : -1;
  }
  if (fs->stat(fs, ino, &size, &mode) != 0 || mode != VFS_MODE_FILE) {
    kputs("[VFS] append: not a file\n");
    return -1;
  }
  w = fs->write(fs, ino, size, buf, len);
  if (w < 0) {
    kputs("[VFS] append: back-end write failed\n");
    return -1;
  }
  if (end != NULL) {
    *end = size + (UINT64)w;
  }
  return w;
}

/* Length of a NUL-terminated string, never reading past `cap` bytes. The
 * caller uses it to make sure a name fits the file system. */
static UINTN vfs_strlen(const char *s, UINTN cap) {
  UINTN n = 0;

  if (s == NULL) {
    return 0;
  }
  while (n < cap && s[n] != '\0') {
    n++;
  }
  return n;
}

int vfs_parent_path(vfs_fs_t *fs, char *path, UINT32 *parent, char **leaf) {
  UINTN len = 0;
  UINTN split = 0;

  if (fs == NULL || path == NULL || parent == NULL || leaf == NULL) {
    return -1;
  }
  while (path[len] != '\0') {
    len++;
  }
  while (len > 0u && path[len - 1u] == '/') {
    path[--len] = '\0';
  }
  if (len == 0u) {
    return -1;
  }
  split = len;
  while (split > 0u && path[split - 1u] != '/') {
    split--;
  }
  *leaf = path + split;
  if ((*leaf)[0] == '\0' ||
      vfs_strlen(*leaf, VFS_NAME_MAX + 1u) > VFS_NAME_MAX) {
    return -1;
  }
  if (split == 0u) {
    *parent = fs->root;
  } else {
    path[split - 1u] = '\0';
    *parent = vfs_lookup_path(fs, path);
  }
  return (*parent == 0u) ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Path-level remove / rename                                          */
/* ------------------------------------------------------------------ */

/* Count the entries of a directory. NTFS directories carry "." and "..",
 * NovusFS does not; either way they are not user files and must not make
 * an empty directory undeletable. */
typedef struct {
  UINT32 count;
} vfs_emp_ctx_t;

static void vfs_emp_count(void *arg, UINT32 ino, const char *name) {
  (void)ino;
  if (name == NULL || name[0] == '\0') {
    return;
  }
  if (name[0] == '.' &&
      (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
    return;
  }
  ((vfs_emp_ctx_t *)arg)->count++;
}

/* Share the filter above with the mount-aware delete in vfs_mount.c. The two
 * used to count separately, and the mount copy counted the "." and ".."
 * records too, so `rmdir` on an empty directory failed on every back end
 * that reports them - which is what `rm -r` does at the bottom of a tree. */
int vfs_dir_entry_count(vfs_fs_t *fs, UINT32 ino, UINT32 *count) {
  vfs_emp_ctx_t emp;

  if (fs == NULL || fs->readdir == NULL || count == NULL) {
    return -1;
  }
  emp.count = 0u;
  if (fs->readdir(fs, ino, vfs_emp_count, &emp) != 0) {
    return -1;
  }
  *count = emp.count;
  return 0;
}

int vfs_unlink_path(vfs_fs_t *fs, const char *path) {
  char          copy[VFS_PATH_MAX];
  UINT32        parent = 0;
  char         *leaf = NULL;
  UINT32        ino;
  UINT64        size = 0;
  UINT16        mode = 0;
  UINTN         n = 0;

  if (fs == NULL || path == NULL) {
    return -1;
  }
  /* Same reason as vfs_write_file: a read-only mount (FAT/ISO/exFAT, or `ro`)
   * must refuse here too, and exFAT leaves unlink NULL, so a caller that
   * reached this point used to jump through a null pointer. */
  if (fs->readonly != 0u || fs->lookup == NULL || fs->stat == NULL ||
      fs->unlink == NULL) {
    kputs("[VFS] unlink_path: read-only volume or no back-end unlink: ");
    kputs(path);
    kputs("\n");
    return -1;
  }
  while (path[n] != '\0') {
    if (n + 1u >= sizeof(copy)) {
      return -1; /* path too long: refuse instead of deleting a prefix */
    }
    copy[n] = path[n];
    n++;
  }
  copy[n] = '\0';
  if (vfs_parent_path(fs, copy, &parent, &leaf) != 0) {
    return -1;
  }
  /* "." and ".." are entries of the directory itself, not names a caller may
   * remove: NovusFS stores both on disk, so `rmdir /d/..` used to clear the
   * ".." record of /d and report success - the directory then had no parent
   * link, and the next move of it failed in the back end. See
   * vfs_name_is_dot(). */
  if (vfs_name_is_dot(leaf)) {
    kputs("[VFS] unlink_path: refusing \".\" or \"..\": ");
    kputs(path);
    kputs("\n");
    return -1;
  }
  ino = fs->lookup(fs, parent, leaf);
  if (ino == 0u) {
    return -1;
  }
  if (fs->stat(fs, ino, &size, &mode) != 0) {
    return -1;
  }
  if (mode == VFS_MODE_DIR) {
    UINT32 entries = 0u;
    if (vfs_dir_entry_count(fs, ino, &entries) != 0 || entries != 0u) {
      return -1; /* refuse to delete a non-empty directory */
    }
  }
  return fs->unlink(fs, parent, leaf);
}

int vfs_rename_path(vfs_fs_t *fs, const char *old_path, const char *new_path) {
  char   oc[VFS_PATH_MAX];
  char   nc[VFS_PATH_MAX];
  UINT32 oparent = 0;
  UINT32 nparent = 0;
  char  *oleaf = NULL;
  char  *nleaf = NULL;
  UINTN  n = 0;

  if (fs == NULL || old_path == NULL || new_path == NULL) {
    return -1;
  }
  if (fs->rename == NULL || fs->readonly != 0u || fs->lookup == NULL) {
    return -1; /* back end does not support rename, or the volume is read-only */
  }
  while (old_path[n] != '\0') {
    if (n + 1u >= sizeof(oc)) {
      return -1;
    }
    oc[n] = old_path[n];
    n++;
  }
  oc[n] = '\0';
  n = 0;
  while (new_path[n] != '\0') {
    if (n + 1u >= sizeof(nc)) {
      return -1;
    }
    nc[n] = new_path[n];
    n++;
  }
  nc[n] = '\0';
  if (vfs_parent_path(fs, oc, &oparent, &oleaf) != 0 ||
      vfs_parent_path(fs, nc, &nparent, &nleaf) != 0) {
    return -1;
  }
  /* Neither side may end in a dot entry: renaming onto "." points the
   * target directory's own "." record at the source inode, and renaming
   * *from* "." moves the directory through a name that is not an entry the
   * caller owns. Both used to be handed straight to the back end, which has
   * no way to see that the name is special. */
  if (vfs_name_is_dot(oleaf) || vfs_name_is_dot(nleaf)) {
    kputs("[VFS] rename_path: refusing \".\" or \"..\": ");
    kputs(old_path);
    kputs(" -> ");
    kputs(new_path);
    kputs("\n");
    return -1;
  }
  return fs->rename(fs, oparent, oleaf, nparent, nleaf);
}

/* ------------------------------------------------------------------ */
/* Self test                                                           */
/* ------------------------------------------------------------------ */

/* One file, created and removed again, so the test leaves nothing
 * behind on a real system. */
#define VFS_TEST_FILE "/vfs-selftest.tmp"

typedef struct {
  vfs_fs_t   *fs;
  const char *want;
  int         seen;
} vfs_ls_ctx_t;

static void vfs_ls_pick(void *arg, UINT32 ino, const char *name) {
  vfs_ls_ctx_t *ctx = (vfs_ls_ctx_t *)arg;

  (void)ino;
  if (ctx->want != NULL && name != NULL) {
    UINTN i = 0;

    while (ctx->want[i] != '\0' && name[i] != '\0' &&
           ctx->want[i] == name[i]) {
      i++;
    }
    if (ctx->want[i] == '\0' && name[i] == '\0') {
      ctx->seen = 1;
    }
  }
}

/* Exercise the dispatch layer the way the kernel uses it: create a file,
 * write a pattern, read it back, stat it, list the directory, remove it.
 * Without a mounted root there is nothing to test, which is not a
 * failure - a live medium has no writable root. */
int vfs_selftest(void) {
  vfs_fs_t *fs = vfs_root();
  UINT8      pattern[64];
  UINT8      back[64];
  UINT32     i;
  int        ok = 1;

  if (fs == NULL) {
    kputs("[VFS] selftest skipped (no root)\n");
    return 0;
  }
  for (i = 0; i < sizeof(pattern); i++) {
    pattern[i] = (UINT8)(i * 7u + 3u);
  }
  if (vfs_write_file(fs, VFS_TEST_FILE, pattern, sizeof(pattern)) != 0) {
    kputs("[VFS] selftest FAIL (write)\n");
    return -1;
  }
  memset(back, 0, sizeof(back));
  if (vfs_read_file(fs, VFS_TEST_FILE, back, sizeof(back)) != 0 ||
      memcmp(back, pattern, sizeof(pattern)) != 0) {
    kputs("[VFS] selftest FAIL (read)\n");
    ok = 0;
  }
  {
    UINT32 ino = vfs_lookup_path(fs, VFS_TEST_FILE);
    UINT64 size = 0;
    UINT16 mode = 0;

    if (ino == 0u || fs->stat(fs, ino, &size, &mode) != 0 ||
        mode != VFS_MODE_FILE || size != (UINT64)sizeof(pattern)) {
      kputs("[VFS] selftest FAIL (stat)\n");
      ok = 0;
    }
  }
  /* O_TRUNC is how `>` and every "write this file" caller asks for an empty
   * file. The check is here because this is the only path that runs the
   * back end's truncate against the real root at boot: a dispatch that is
   * wired to the wrong operation would show up as a FAIL here, not as a
   * corrupt file days later. */
  {
    UINT32 ino = vfs_lookup_path(fs, VFS_TEST_FILE);
    UINT64 size = 64;
    UINT16 mode = 0;

    if (ino == 0u || vfs_truncate(fs, ino) != 0 ||
        fs->stat(fs, ino, &size, &mode) != 0 || size != 0u ||
        fs->read(fs, ino, 0, back, sizeof(back)) != 0) {
      kputs("[VFS] selftest FAIL (truncate)\n");
      ok = 0;
    } else {
      /* An emptied file has to take a write again, at the same size. */
      memset(back, 0, sizeof(back));
      if (vfs_write_file(fs, VFS_TEST_FILE, pattern, sizeof(pattern)) != 0 ||
          vfs_read_file(fs, VFS_TEST_FILE, back, sizeof(back)) != 0 ||
          memcmp(back, pattern, sizeof(pattern)) != 0) {
        kputs("[VFS] selftest FAIL (truncate+write)\n");
        ok = 0;
      }
    }
  }
  /* O_APPEND is a promise about *where*: the bytes go after what the file
   * holds, not over it. This check runs on the real root at boot, so a syscall
   * layer that accepted 0x400 and did nothing with it shows up as a FAIL here
   * instead of as a log whose first line is rewritten every run and which
   * never grows. */
  {
    UINT32 ino = vfs_lookup_path(fs, VFS_TEST_FILE);
    UINT8  tail[8];
    UINT8  whole[sizeof(pattern) + 8u];
    UINT64 end = 0;
    UINT32 k;

    for (k = 0; k < sizeof(tail); k++) {
      tail[k] = (UINT8)(0xF0u + k);
    }
    if (ino == 0u ||
        vfs_append_write(fs, ino, tail, sizeof(tail), &end) !=
            (INT64)sizeof(tail) ||
        end != (UINT64)sizeof(pattern) + (UINT64)sizeof(tail)) {
      kputs("[VFS] selftest FAIL (append)\n");
      ok = 0;
    } else if (vfs_read_file(fs, VFS_TEST_FILE, whole, sizeof(whole)) != 0 ||
               memcmp(whole, pattern, sizeof(pattern)) != 0 ||
               memcmp(whole + sizeof(pattern), tail, sizeof(tail)) != 0) {
      kputs("[VFS] selftest FAIL (append content)\n");
      ok = 0;
    } else {
      kputs("[VFS] selftest: O_APPEND extends the file, head untouched\n");
    }
  }
  /* A path that does not fit must be refused, not shortened. The copy that
   * vfs_parent_path() splits used to stop at the buffer end, so a write with
   * one byte too many landed on the prefix - an existing entry there was
   * overwritten and the caller was told the long name had been written. */
  {
    char  longp[VFS_PATH_MAX + 64u];
    UINTN n = 0;

    while (n + 6u < sizeof(longp) - 1u) {
      longp[n++] = '/';
      longp[n++] = 'l';
      longp[n++] = 'o';
      longp[n++] = 'n';
      longp[n++] = 'g';
      longp[n++] = 'p';
    }
    longp[n] = '\0';
    if (vfs_write_file(fs, longp, pattern, sizeof(pattern)) != -5) {
      kputs("[VFS] selftest FAIL (long path)\n");
      ok = 0;
    } else {
      kputs("[VFS] selftest: over-long path refused, not shortened\n");
    }
  }
  {
    vfs_ls_ctx_t ctx;

    ctx.fs = fs;
    ctx.want = "vfs-selftest.tmp";
    ctx.seen = 0;
    if (fs->readdir(fs, fs->root, vfs_ls_pick, &ctx) != 0 || ctx.seen == 0) {
      kputs("[VFS] selftest FAIL (readdir)\n");
      ok = 0;
    }
  }
  {
    char   path[VFS_NAME_MAX + 4u];
    UINT32 parent = 0;
    char  *leaf = NULL;

    memcpy(path, VFS_TEST_FILE, sizeof(VFS_TEST_FILE));
    if (vfs_parent_path(fs, path, &parent, &leaf) != 0 ||
        fs->unlink(fs, parent, leaf) != 0) {
      kputs("[VFS] selftest FAIL (unlink)\n");
      ok = 0;
    }
  }
  /* "." and ".." are records of the directory itself, never a removable
   * leaf. Handed to the back end they were not harmless: NovusFS stores both,
   * so `rmdir /d/.` removed the last entry of /d, the inode was freed with
   * the name still in the parent, and the next file to reuse that number
   * appeared as /d. Refused here before anything is touched. */
  if (fs->readonly != 0u) {
    kputs("[VFS] selftest: dot-leaf check skipped (read-only root)\n");
  } else {
    if (vfs_unlink_path(fs, "/.") != -1 || vfs_unlink_path(fs, "/..") != -1) {
      kputs("[VFS] selftest FAIL (dot leaf)\n");
      ok = 0;
    } else {
      kputs("[VFS] selftest: \".\" and \"..\" refused as leaves\n");
    }
  }
  if (ok) {
    kputs("[VFS] selftest: PASS (");
    kputs(vfs_kind_name(fs->kind));
    kputs(")\n");
    return 0;
  }
  return -1;
}
