/**
 * Novus OS - synthetic /dev and /sys file systems (完成度总表 A2-1).
 *
 * devtab.c already maintains the kernel's device tree, but the completion
 * table noted "devtab.c 未暴露为路径". This module publishes that same
 * tree through the VFS vtable as two read-only mounts:
 *
 *   /dev/<node name>   one file per devnode: class, kind, status, fields
 *   /sys/devices       the full parent/index tree of devtab nodes
 *   /sys/kernel        kernel version and SMP state
 *
 * The nodes carry real, readable device metadata — they are not fake
 * device opens (there is still no character-device open/fd path, item 6-3).
 * Everything is generated on read into a static buffer guarded by an
 * irqsave spinlock; no per-node allocation and no stale cache.
 */

#include "kernel.h"
#include "devtab.h"
#include "irq.h"
#include "klog.h"
#include "sync.h"
#include "vfs.h"
#include "vfs_mount.h"
#include "version.h"

#define DEVVIS_BUF_MAX 4096u

static char      g_dev_buf[DEVVIS_BUF_MAX];
static UINT32    g_dev_len;
static irqspin_t g_dev_lock;

typedef struct {
  char   *buf;
  UINT32  len;
  UINT32  cap;
} dv_str_t;

static void dv_str(dv_str_t *s, const char *text) {
  while (*text != '\0' && s->len + 1u < s->cap) {
    s->buf[s->len++] = *text++;
  }
  s->buf[s->len] = '\0';
}

static void dv_num(dv_str_t *s, UINT64 v) {
  char digits[20];
  int  n = 0;

  if (v == 0u) {
    dv_str(s, "0");
    return;
  }
  while (v > 0u) {
    digits[n++] = (char)('0' + (int)(v % 10u));
    v /= 10u;
  }
  while (n > 0 && s->len + 1u < s->cap) {
    s->buf[s->len++] = digits[--n];
  }
  s->buf[s->len] = '\0';
}

static UINT32 dv_len(const char *s) {
  UINT32 n = 0u;

  while (s[n] != '\0') {
    n++;
  }
  return n;
}

/* ---- /dev: one synthetic file per devtab node --------------------------- */

static const devnode_t *devnode_by_ino(UINT32 ino) {
  int idx = (int)ino - 2;

  if (idx < 0 || idx >= devtab_count()) {
    return NULL;
  }
  return devtab_at(idx);
}

static UINT32 dev_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  int i, count;

  (void)fs;
  if (dir != 1u || name == NULL) {
    return 0u;
  }
  count = devtab_count();
  for (i = 0; i < count; i++) {
    const devnode_t *n = devtab_at(i);
    UINT32 len;

    if (n == NULL) {
      continue;
    }
    len = dv_len(n->name);
    if (dv_len(name) == len && memcmp(name, n->name, len) == 0) {
      return (UINT32)i + 2u;
    }
  }
  return 0u;
}

static void dev_generate(UINT32 ino, dv_str_t *s) {
  const devnode_t *n = devnode_by_ino(ino);
  int              tab, i;

  if (n == NULL) {
    return;
  }
  dv_str(s, "Name: ");
  dv_str(s, n->name);
  dv_str(s, "\nClass: ");
  dv_num(s, n->class);
  dv_str(s, "\nKind: ");
  dv_num(s, n->kind);
  dv_str(s, "\nStatus: ");
  dv_num(s, n->status);
  dv_str(s, "\nIndex: ");
  dv_num(s, n->idx);
  dv_str(s, "\nParent: ");
  dv_num(s, n->parent);
  dv_str(s, "\n");
  for (tab = 0; tab < 2; tab++) {
    int fields = devtab_field_count((int)ino - 2, (UINT8)tab);

    for (i = 0; i < fields; i++) {
      devfield_t f;

      if (devtab_field_at((int)ino - 2, (UINT8)tab, i, &f) != 0) {
        continue;
      }
      dv_str(s, "Field ");
      dv_num(s, f.key);
      dv_str(s, ": ");
      dv_str(s, f.value);
      dv_str(s, "\n");
    }
  }
}

static int dev_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  if (size != NULL) {
    *size = 0u;
  }
  if (mode != NULL) {
    *mode = VFS_MODE_FILE;
  }
  if (ino == 1u) {
    if (mode != NULL) {
      *mode = VFS_MODE_DIR;
    }
    return 0;
  }
  if (devnode_by_ino(ino) == NULL) {
    return -1;
  }
  irqspin_lock(&g_dev_lock);
  g_dev_len = 0u;
  g_dev_buf[0] = '\0';
  {
    dv_str_t s = {g_dev_buf, 0u, DEVVIS_BUF_MAX};
    dev_generate(ino, &s);
    g_dev_len = s.len;
  }
  irqspin_unlock(&g_dev_lock);
  if (size != NULL) {
    *size = g_dev_len;
  }
  return 0;
}

static INT64 dev_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                      UINT32 len) {
  UINT64 copy;
  dv_str_t s;

  (void)fs;
  if (devnode_by_ino(ino) == NULL || buf == NULL) {
    return -1;
  }
  irqspin_lock(&g_dev_lock);
  s.buf = g_dev_buf; s.len = 0u; s.cap = DEVVIS_BUF_MAX;
  s.buf[0] = '\0';
  dev_generate(ino, &s);
  g_dev_len = s.len;
  if (off >= g_dev_len) {
    irqspin_unlock(&g_dev_lock);
    return 0;
  }
  copy = g_dev_len - off;
  if (copy > len) {
    copy = len;
  }
  memcpy(buf, g_dev_buf + off, (UINTN)copy);
  irqspin_unlock(&g_dev_lock);
  return (INT64)copy;
}

static int dev_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb,
                       void *arg) {
  int i, count;

  (void)fs;
  if (dir != 1u || cb == NULL) {
    return -1;
  }
  count = devtab_count();
  for (i = 0; i < count; i++) {
    const devnode_t *n = devtab_at(i);

    if (n != NULL) {
      cb(arg, (UINT32)i + 2u, n->name);
    }
  }
  return 0;
}

static int dev_sync(vfs_fs_t *fs) {
  (void)fs;
  return 0;
}

static vfs_fs_t g_devfs_view;

/* ---- /sys: hardware tree and kernel identity ---------------------------- */

static const char *const g_sys_names[] = {"devices", "kernel"};
#define SYS_FILES 2u

static UINT32 sys_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 i;

  (void)fs;
  if (dir != 1u || name == NULL) {
    return 0u;
  }
  for (i = 0; i < SYS_FILES; i++) {
    UINT32 len = dv_len(g_sys_names[i]);

    if (dv_len(name) == len && memcmp(name, g_sys_names[i], len) == 0) {
      return i + 2u;
    }
  }
  return 0u;
}

static void sys_generate(UINT32 file, dv_str_t *s) {
  if (file == 0u) { /* devices */
    int i, count = devtab_count();

    dv_str(s, "Parent Index Class Kind Status Name\n");
    for (i = 0; i < count; i++) {
      const devnode_t *n = devtab_at(i);

      if (n == NULL) {
        continue;
      }
      dv_num(s, n->parent); dv_str(s, " ");
      dv_num(s, i); dv_str(s, " ");
      dv_num(s, n->class); dv_str(s, " ");
      dv_num(s, n->kind); dv_str(s, " ");
      dv_num(s, n->status); dv_str(s, " ");
      dv_str(s, n->name); dv_str(s, "\n");
    }
  } else { /* kernel */
    dv_str(s, "Kernel: Novus OS ");
    dv_str(s, NOVUS_VERSION_STRING);
    dv_str(s, " (");
    dv_str(s, NOVUS_VERSION_NAME);
    dv_str(s, ")\nSMP: ");
    dv_num(s, (UINT64)CONFIG_NOVUS_SMP);
    dv_str(s, "\n");
  }
}

static int sys_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  if (size != NULL) {
    *size = 0u;
  }
  if (mode != NULL) {
    *mode = VFS_MODE_FILE;
  }
  if (ino == 1u) {
    if (mode != NULL) {
      *mode = VFS_MODE_DIR;
    }
    return 0;
  }
  if (ino < 2u || ino > SYS_FILES + 1u) {
    return -1;
  }
  irqspin_lock(&g_dev_lock);
  g_dev_len = 0u;
  g_dev_buf[0] = '\0';
  {
    dv_str_t s = {g_dev_buf, 0u, DEVVIS_BUF_MAX};
    sys_generate(ino - 2u, &s);
    g_dev_len = s.len;
  }
  irqspin_unlock(&g_dev_lock);
  if (size != NULL) {
    *size = g_dev_len;
  }
  return 0;
}

static INT64 sys_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                      UINT32 len) {
  UINT64 copy;
  dv_str_t s;

  (void)fs;
  if (ino < 2u || ino > SYS_FILES + 1u || buf == NULL) {
    return -1;
  }
  irqspin_lock(&g_dev_lock);
  s.buf = g_dev_buf; s.len = 0u; s.cap = DEVVIS_BUF_MAX;
  s.buf[0] = '\0';
  sys_generate(ino - 2u, &s);
  g_dev_len = s.len;
  if (off >= g_dev_len) {
    irqspin_unlock(&g_dev_lock);
    return 0;
  }
  copy = g_dev_len - off;
  if (copy > len) {
    copy = len;
  }
  memcpy(buf, g_dev_buf + off, (UINTN)copy);
  irqspin_unlock(&g_dev_lock);
  return (INT64)copy;
}

static int sys_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb,
                       void *arg) {
  UINT32 i;

  (void)fs;
  if (dir != 1u || cb == NULL) {
    return -1;
  }
  for (i = 0; i < SYS_FILES; i++) {
    cb(arg, i + 2u, g_sys_names[i]);
  }
  return 0;
}

static vfs_fs_t g_sysfs_view;

static void devfs_init_views(void) {
  irqspin_init(&g_dev_lock);
  memset(&g_devfs_view, 0, sizeof(g_devfs_view));
  g_devfs_view.kind = VFS_KIND_DEV;
  g_devfs_view.root = 1u;
  g_devfs_view.readonly = 1u;
  g_devfs_view.persistent = 0u;
  g_devfs_view.lookup = dev_lookup;
  g_devfs_view.stat = dev_stat;
  g_devfs_view.read = dev_read;
  g_devfs_view.readdir = dev_readdir;
  g_devfs_view.sync = dev_sync;

  memset(&g_sysfs_view, 0, sizeof(g_sysfs_view));
  g_sysfs_view.kind = VFS_KIND_SYS;
  g_sysfs_view.root = 1u;
  g_sysfs_view.readonly = 1u;
  g_sysfs_view.persistent = 0u;
  g_sysfs_view.lookup = sys_lookup;
  g_sysfs_view.stat = sys_stat;
  g_sysfs_view.read = sys_read;
  g_sysfs_view.readdir = sys_readdir;
  g_sysfs_view.sync = dev_sync;
}

int devfs_mount(void) {
  char      buf[64];
  UINT64    size = 0;
  INT64     got;
  vfs_fs_t *fs = NULL;
  UINT32    ino;
  int       count = devtab_count();

  devfs_init_views();
  if (vfs_mount_add("/dev", &g_devfs_view, "devtab", "dev", 1) != 0 ||
      vfs_mount_add("/sys", &g_sysfs_view, "sysfs", "sys", 1) != 0) {
    klog_emit(KLOG_WARN, "[DEV] /dev or /sys mount registration failed");
    return 1;
  }
  ino = vfs_resolve_path("/sys/devices", &fs);
  /* The generated tree can outgrow a short buffer; read its prefix
   * through the same vtable the syscall layer uses. */
  got = (ino != 0u && fs == &g_sysfs_view) ? fs->read(fs, ino, 0, buf, 64u) : -1;
  if (ino == 0u) {
    klog_emit(KLOG_WARN, "[DEV] FAIL resolve /sys/devices");
    return 1;
  }
  if (fs != &g_sysfs_view) {
    klog_emit(KLOG_WARN, "[DEV] FAIL /sys/devices wrong fs");
    return 1;
  }
  if (fs->stat(fs, ino, &size, NULL) != 0 || size == 0u) {
    klog_emit(KLOG_WARN, "[DEV] FAIL /sys/devices stat");
    return 1;
  }
  if (got < 36 || memcmp(buf, "Parent Index Class Kind Status Name\n", 36) != 0) {
    klog_emit(KLOG_WARN, "[DEV] FAIL /sys/devices content");
    return 1;
  }
  if (count > 0) {
    const devnode_t *first = devtab_at(0);

    if (first != NULL) {
      ino = dev_lookup(&g_devfs_view, 1u, first->name);
      got = (ino != 0u)
                ? g_devfs_view.read(&g_devfs_view, ino, 0, buf, 64u)
                : -1;
      if (ino == 0u ||
          g_devfs_view.stat(&g_devfs_view, ino, &size, NULL) != 0 ||
          size == 0u || got < 6 || memcmp(buf, "Name: ", 6) != 0) {
        klog_emit(KLOG_WARN, "[DEV] selftest FAIL: /dev node read");
        return 1;
      }
    }
  }
  klog_emit(KLOG_INFO, "[DEV] /dev and /sys mounted: devtab nodes exposed, selftest PASS");
  return 0;
}
