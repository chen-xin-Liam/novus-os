/**
 * Novus OS - FAT VFS adapter. The back end supports read-only media and full
 * read-write operation; `view->readonly` reflects the device state.
 */
#include "fat.h"

static fat_fs_t *ctx(vfs_fs_t *fs) {
  return (fat_fs_t *)fs->ctx;
}

static UINT32 a_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return fat_lookup(ctx(fs), dir, name);
}

static INT64 a_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                    UINT32 len) {
  return fat_read(ctx(fs), ino, off, buf, len);
}

static int a_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  return fat_stat(ctx(fs), ino, size, mode);
}

static int a_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  return fat_readdir(ctx(fs), dir, cb, arg);
}

static UINT32 a_creat(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return fat_creat(ctx(fs), dir, name);
}

static UINT32 a_mkdir(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return fat_mkdir(ctx(fs), dir, name);
}

static int a_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  return fat_unlink(ctx(fs), dir, name);
}

static INT64 a_write(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                     UINT32 len) {
  return fat_write(ctx(fs), ino, off, buf, len);
}

static int a_trunc(vfs_fs_t *fs, UINT32 ino) {
  return fat_trunc(ctx(fs), ino);
}

static int a_rename(vfs_fs_t *fs, UINT32 od, const char *on, UINT32 nd,
                    const char *nn) {
  return fat_rename(ctx(fs), od, on, nd, nn);
}

static int a_sync(vfs_fs_t *fs) {
  return fat_sync(ctx(fs));
}

/* Volume size and free space. Without this hook `vfs_space_path()` answered
 * "unknown" for every FAT volume, so `df` and the file manager's space line
 * had nothing to show for an ESP or a USB stick. */
static int a_statfs(vfs_fs_t *fs, UINT64 *total, UINT64 *freeb,
                    const char **fstype) {
  return fat_statfs(ctx(fs), total, freeb, fstype);
}

void fat_vfs_init(vfs_fs_t *view, fat_fs_t *fs) {
  if (view == NULL || fs == NULL) {
    return;
  }
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_FAT;
  view->ctx = fs;
  view->root = FAT_ROOT_INO;
  view->persistent = fs->writable ? 1 : 0;
  view->readonly = fs->writable ? 0 : 1;
  view->lookup = a_lookup;
  view->creat = a_creat;
  view->mkdir = a_mkdir;
  view->unlink = a_unlink;
  view->read = a_read;
  view->write = a_write;
  view->trunc = a_trunc;
  view->stat = a_stat;
  view->readdir = a_readdir;
  view->sync = a_sync;
  view->statfs = a_statfs;
  view->rename = a_rename;
}
