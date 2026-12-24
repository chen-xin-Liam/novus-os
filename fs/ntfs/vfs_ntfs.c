/**
 * Novus OS - NTFS adapter for the VFS dispatch layer.
 */

#include "kernel.h"
#include "novus/block.h"
#include "ntfs.h"
#include "vfs.h"

static vfs_fs_t g_vfs;

static UINT32 v_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return ntfs_lookup((ntfs_fs_t *)fs->ctx, dir, name);
}

static UINT32 v_creat(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return ntfs_creat((ntfs_fs_t *)fs->ctx, dir, name);
}

static UINT32 v_mkdir(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return ntfs_mkdir((ntfs_fs_t *)fs->ctx, dir, name);
}

static int v_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return ntfs_unlink((ntfs_fs_t *)fs->ctx, dir, name);
}

static INT64 v_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                    UINT32 len) {
  return ntfs_data_read((ntfs_fs_t *)fs->ctx, ino, off, buf, len);
}

static INT64 v_write(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                     UINT32 len) {
  return ntfs_data_write((ntfs_fs_t *)fs->ctx, ino, off, buf, len);
}

static int v_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  UINT64 s = 0u;
  UINT16 m = 0u;

  if (ntfs_data_size((ntfs_fs_t *)fs->ctx, ino, &s) != 0 ||
      ntfs_record_type((ntfs_fs_t *)fs->ctx, ino, &m) != 0) {
    return -1;
  }
  if (size != NULL) {
    *size = s;
  }
  if (mode != NULL) {
    *mode = m;
  }
  return 0;
}

static int v_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  return ntfs_readdir((ntfs_fs_t *)fs->ctx, dir, cb, arg);
}

static int v_sync(vfs_fs_t *fs) {
  return ntfs_sync((ntfs_fs_t *)fs->ctx);
}

/* The volume's size and free space. Without this hook `vfs_space_path()`
 * answered "unknown" for every NTFS volume, so the file manager showed no
 * room left and no caller could check before writing. */
static int v_statfs(vfs_fs_t *fs, UINT64 *total, UINT64 *freeb,
                    const char **fstype) {
  return ntfs_statfs((ntfs_fs_t *)fs->ctx, total, freeb, fstype);
}

/* open(O_TRUNC) has a hook here now. Without it the dispatch layer removed the
 * entry and created a fresh file instead (kernel/trap.c, sys_fs_open): the
 * name came back as a different record, a create that failed lost the file
 * outright, and a second handle on the old record pointed at freed storage. */
static int v_trunc(vfs_fs_t *fs, UINT32 ino) {
  return ntfs_data_truncate((ntfs_fs_t *)fs->ctx, ino);
}

static int v_rename(vfs_fs_t *fs, UINT32 olddir, const char *oldname,
                    UINT32 newdir, const char *newname) {
  return ntfs_rename((ntfs_fs_t *)fs->ctx, olddir, oldname, newdir, newname);
}

void ntfs_vfs_init(struct vfs_fs *view, ntfs_fs_t *fs) {
  vfs_fs_t *v = view;

  if (v == NULL || fs == NULL) {
    return;
  }
  memset(v, 0, sizeof(*v));
  v->kind = VFS_KIND_NTFS;
  v->ctx = fs;
  v->root = fs->root_record;
  v->persistent = 1;
  v->lookup = v_lookup;
  v->creat = v_creat;
  v->mkdir = v_mkdir;
  v->unlink = v_unlink;
  v->read = v_read;
  v->write = v_write;
  v->stat = v_stat;
  v->readdir = v_readdir;
  v->sync = v_sync;
  v->trunc = v_trunc;
  v->rename = v_rename;
  v->statfs = v_statfs;
}

vfs_fs_t *ntfs_vfs(ntfs_fs_t *fs) {
  if (fs == NULL) {
    return NULL;
  }
  ntfs_vfs_init(&g_vfs, fs);
  return &g_vfs;
}
