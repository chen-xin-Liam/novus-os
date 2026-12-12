/* Host-side check for the read-only / missing-operation gates in fs/vfs.c.
 *
 * The dispatch layer owns the only path kernel code uses to save small files
 * (timezone, language, account database, registry). Before this check, a root
 * mounted `ro`, or a read-only back end such as FAT/ISO/exFAT, still took the
 * write: the syscall layer refused, but the kernel's own callers did not, and
 * an exFAT view (whose unlink is NULL) would be called through a null
 * pointer. Each case below asserts both the return value and that the back end
 * was not entered, so "it returned -1" cannot be satisfied by a backend that
 * ran and then failed.
 *
 * Build/run: scripts/vfs-readonly-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "vfs.h"

static unsigned checks;
static unsigned failures;

#define CHECK(c)                                                              \
  do {                                                                        \
    checks++;                                                                 \
    if (!(c)) {                                                               \
      failures++;                                                             \
      printf("FAIL line %d: %s\n", (int)__LINE__, #c);                        \
    }                                                                         \
  } while (0)

static int g_creat;
static int g_write;
static int g_unlink;
static int g_read;
static int g_rename;
static int g_sync;
static int g_sync_fail;

static UINT32 t_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  if (name != NULL && strcmp(name, "new.txt") == 0) {
    return 0u; /* missing: forces the create path */
  }
  return 7u;
}

static UINT32 t_creat(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  (void)name;
  g_creat++;
  return 9u;
}

static INT64 t_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                    UINT32 len) {
  (void)fs;
  (void)ino;
  (void)off;
  g_read++;
  if (buf != NULL && len >= 2u) {
    memcpy(buf, "hi", 2);
  }
  return (INT64)len;
}

static INT64 t_write(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                     UINT32 len) {
  (void)fs;
  (void)ino;
  (void)off;
  (void)buf;
  g_write++;
  return (INT64)len;
}

static int t_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  (void)ino;
  if (size != NULL) {
    *size = 0u;
  }
  if (mode != NULL) {
    *mode = VFS_MODE_FILE;
  }
  return 0;
}

/* The commit flush at the end of vfs_write_file(). Counted, and switchable to
 * failure, so the test can tell "not called" apart from "called and ignored". */
static int t_sync(vfs_fs_t *fs) {
  (void)fs;
  g_sync++;
  return g_sync_fail != 0 ? -1 : 0;
}

static int t_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  (void)name;
  g_unlink++;
  return 0;
}

static int t_rename(vfs_fs_t *fs, UINT32 od, const char *on, UINT32 nd,
                    const char *nn) {
  (void)fs;
  (void)od;
  (void)on;
  (void)nd;
  (void)nn;
  g_rename++;
  return 0;
}

/* fs/vfs.c shrinks a shorter whole-file rewrite through this on a NovusFS
 * view. Every view here is FAT and reports size 0, so the call must never
 * happen; the symbol is only needed to link. */
INT64 novusfs_replace_tail(novusfs_fs_t *fs, UINT32 ino, UINT32 off,
                           const void *data, UINT32 len) {
  (void)fs;
  (void)ino;
  (void)off;
  (void)data;
  (void)len;
  failures++;
  printf("FAIL: novusfs_replace_tail reached on a non-NovusFS view\n");
  return -1;
}

static void fake(vfs_fs_t *v, UINT8 readonly) {  memset(v, 0, sizeof(*v));
  v->kind = VFS_KIND_FAT;
  v->root = 1u;
  v->readonly = readonly;
  v->lookup = t_lookup;
  v->creat = t_creat;
  v->read = t_read;
  v->write = t_write;
  v->stat = t_stat;
  v->unlink = t_unlink;
  v->rename = t_rename;
  v->sync = t_sync;
}

static void reset_counts(void) {
  g_creat = 0;
  g_write = 0;
  g_unlink = 0;
  g_read = 0;
  g_rename = 0;
  g_sync = 0;
  g_sync_fail = 0;
}

int main(void) {
  vfs_fs_t fs;
  char     buf[4];

  /* unbuffered: a crash inside the dispatch (the old code called a NULL back
   * end) must not swallow the failures printed before it */
  setvbuf(stdout, NULL, _IONBF, 0);

  /* ---- a read-only volume refuses every mutation, reads still work ---- */
  fake(&fs, 1u);
  reset_counts();
  CHECK(vfs_write_file(&fs, "/new.txt", "abc", 3u) == -1);
  CHECK(g_creat == 0);
  CHECK(g_write == 0);
  CHECK(vfs_write_file(&fs, "/old.txt", "abc", 3u) == -1);
  CHECK(g_write == 0);
  CHECK(vfs_unlink_path(&fs, "/old.txt") == -1);
  CHECK(g_unlink == 0);
  CHECK(vfs_read_file(&fs, "/old.txt", buf, sizeof(buf)) == 0);
  CHECK(g_read == 1);
  CHECK(memcmp(buf, "hi", 2) == 0);
  CHECK(vfs_rename_path(&fs, "/old.txt", "/new.txt") == -1);
  CHECK(g_rename == 0);

  /* ---- the same view writable: the gate is the flag, nothing else ---- */
  fake(&fs, 0u);
  reset_counts();
  CHECK(vfs_write_file(&fs, "/new.txt", "abc", 3u) == 0);
  CHECK(g_creat == 1);
  CHECK(g_write == 1);
  CHECK(vfs_write_file(&fs, "/old.txt", "abc", 3u) == 0);
  CHECK(g_creat == 1); /* existing file: no second create */
  CHECK(g_write == 2);
  CHECK(vfs_unlink_path(&fs, "/old.txt") == 0);
  CHECK(g_unlink == 1);
  CHECK(vfs_rename_path(&fs, "/old.txt", "/new2.txt") == 0);
  CHECK(g_rename == 1);
  fs.rename = NULL;
  CHECK(vfs_rename_path(&fs, "/old.txt", "/new2.txt") == -1); /* op missing */
  fs.rename = t_rename;

  /* ---- the commit flush is part of the write, not a best-effort extra ----
   * Every caller of vfs_write_file is saving something that has to survive a
   * power cut. When the flush behind it fails, the bytes may be in the back
   * end while the commit point that makes them visible is not, so answering 0
   * told the caller "saved" for a record a remount would not find. */
  fake(&fs, 0u);
  reset_counts();
  CHECK(vfs_write_file(&fs, "/old.txt", "abc", 3u) == 0);
  CHECK(g_write == 1);
  CHECK(g_sync == 1); /* the flush really runs on a successful save */

  fake(&fs, 0u);
  reset_counts();
  g_sync_fail = 1;
  CHECK(vfs_write_file(&fs, "/old.txt", "abc", 3u) == -7);
  CHECK(g_write == 1); /* the bytes did reach the back end ... */
  CHECK(g_sync == 1);  /* ... and the flush was attempted, not skipped */

  /* A back end with no flush entry has nothing that can fail: unchanged. */
  fake(&fs, 0u);
  reset_counts();
  fs.sync = NULL;
  CHECK(vfs_write_file(&fs, "/old.txt", "abc", 3u) == 0);
  CHECK(g_sync == 0);

  /* ---- a back end missing an operation must not be called through NULL ---- */
  fake(&fs, 0u);
  reset_counts();
  fs.creat = NULL;
  CHECK(vfs_write_file(&fs, "/new.txt", "abc", 3u) == -1);
  CHECK(g_write == 0);
  fs.creat = t_creat;
  fs.write = NULL;
  CHECK(vfs_write_file(&fs, "/new.txt", "abc", 3u) == -1);
  CHECK(g_creat == 0);
  fs.write = t_write;
  fs.unlink = NULL;
  CHECK(vfs_unlink_path(&fs, "/old.txt") == -1);
  fs.unlink = t_unlink;
  fs.read = NULL;
  CHECK(vfs_read_file(&fs, "/old.txt", buf, sizeof(buf)) == -1);

  printf("[VFS-READONLY-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
