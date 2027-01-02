/* Host-side stand-ins for the NovusFS back end.
 *
 * fs/vfs.c dispatches to NovusFS through a small adapter, and that adapter
 * needs the real block layer. The dispatch regressions only care about the
 * read-only / missing-operation gates, so the back end is stubbed out here
 * instead of pulling in the WAL, the bitmap and the device stack. */

#include "kernel.h"
#include "novusfs.h"
#include "vfs.h"

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 value) { (void)value; }

novusfs_fs_t *novusfs_root(void) { return NULL; }
int novusfs_root_persistent(void) { return 0; }

int novusfs_super_flush(novusfs_fs_t *fs) {
  (void)fs;
  return 0;
}

UINT32 novusfs_dir_lookup(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  (void)fs;
  (void)dir_ino;
  (void)name;
  return 0u;
}

int novusfs_dir_readdir(novusfs_fs_t *fs, UINT32 dir_ino,
                        novusfs_readdir_cb cb, void *ctx) {
  (void)fs;
  (void)dir_ino;
  (void)cb;
  (void)ctx;
  return 0;
}

UINT32 novusfs_creat(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  (void)fs;
  (void)dir_ino;
  (void)name;
  return 0u;
}

UINT32 novusfs_mkdir(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  (void)fs;
  (void)dir_ino;
  (void)name;
  return 0u;
}

int novusfs_unlink(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  (void)fs;
  (void)dir_ino;
  (void)name;
  return -1;
}

int novusfs_link(novusfs_fs_t *fs, UINT32 ino, UINT32 dir, const char *name) {
  (void)fs; (void)ino; (void)dir; (void)name;
  return -1;
}

int novusfs_symlink(novusfs_fs_t *fs, UINT32 dir_ino, const char *name,
                    const char *target) {
  (void)fs; (void)dir_ino; (void)name; (void)target;
  return -1;
}

int novusfs_readlink(novusfs_fs_t *fs, UINT32 ino, char *buf, UINT32 cap) {
  (void)fs; (void)ino; (void)buf; (void)cap;
  return -1;
}

int novusfs_rename(novusfs_fs_t *fs, UINT32 old_dir, const char *old_name,
                   UINT32 new_dir, const char *new_name) {
  (void)fs;
  (void)old_dir;
  (void)old_name;
  (void)new_dir;
  (void)new_name;
  return -1;
}

int novusfs_truncate(novusfs_fs_t *fs, UINT32 ino) {
  (void)fs;
  (void)ino;
  return -1;
}

/* fs/vfs.c's statfs adapter asks the bitmap how many blocks are free. No view
 * built by these regressions is a mounted NovusFS, so the answer is never
 * used; the symbol is only needed to link. */
UINT64 novusfs_balloc_free_count(novusfs_fs_t *fs) {
  (void)fs;
  return 0u;
}

INT64 novusfs_write(novusfs_fs_t *fs, UINT32 ino, UINT64 off,
                    const void *data, UINT64 len) {
  (void)fs;
  (void)ino;
  (void)off;
  (void)data;
  (void)len;
  return -1;
}

INT64 novusfs_read(novusfs_fs_t *fs, UINT32 ino, UINT64 off, void *dst,
                   UINT64 len) {
  (void)fs;
  (void)ino;
  (void)off;
  (void)dst;
  (void)len;
  return -1;
}

int novusfs_stat(novusfs_fs_t *fs, UINT32 ino, UINT64 *out_size,
                 UINT16 *out_mode) {
  (void)fs;
  (void)ino;
  if (out_size != NULL) {
    *out_size = 0u;
  }
  if (out_mode != NULL) {
    *out_mode = VFS_MODE_FILE;
  }
  return 0;
}
