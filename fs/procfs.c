/**
 * Novus OS - synthetic /proc file system (完成度总表 A9-1).
 *
 * The numbers live in sysinfo.c, pmm.h, sched.c, irq.c and the mount table;
 * the completion table recorded "/proc：CPU/内存/进程/负载 | 数据在
 * sysinfo.c，但无路径". This module exposes them at canonical paths using
 * the VFS vtable the mount dispatcher already dispatches on — no new back
 * end in the dispatch layer, no disk blocks, no writable state:
 *
 *   /proc/version   kernel version
 *   /proc/meminfo   total / free / used physical memory (MiB)
 *   /proc/uptime    monotonic microseconds and scheduler tick count
 *   /proc/cpuinfo   architecture, online CPUs (SMP)
 *   /proc/loadavg   scheduler ticks, task count, derived load
 *   /proc/tasks     pid, ppid, state, name of every task
 *   /proc/mounts    every active mount (path, device, fstype)
 *   /proc/irq       registered lines and leak counter
 *
 * Each file is generated on read into a static buffer under an irqsave
 * spinlock (the same style as the other kernel data tables), so reading a
 * file never reads stale cached text and never allocates.
 */

#include "kernel.h"
#include "irq.h"
#include "klog.h"
#include "pmm.h"
#include "sched.h"
#include "shared_mem.h"
#include "sync.h"
#include "vfs.h"
#include "vfs_mount.h"
#include "version.h"

#define PROC_BUF_MAX 4096u
#define PROC_FILES 8u

static const char *const g_proc_names[PROC_FILES] = {
  "version", "meminfo", "uptime", "cpuinfo",
  "loadavg", "tasks", "mounts", "irq"
};

static char      g_proc_buf[PROC_BUF_MAX];
static UINT32    g_proc_len;
static irqspin_t g_proc_lock;

/* ---- tiny format helpers (no printf in the freestanding kernel) -------- */

typedef struct {
  char   *buf;
  UINT32  len;
  UINT32  cap;
} proc_str_t;

static UINT32 proc_strlen(const char *s) {
  UINT32 n = 0u;

  while (s[n] != '\0') {
    n++;
  }
  return n;
}

static void ps_str(proc_str_t *s, const char *text) {
  while (*text != '\0' && s->len + 1u < s->cap) {
    s->buf[s->len++] = *text++;
  }
  s->buf[s->len] = '\0';
}

static void ps_num(proc_str_t *s, UINT64 v) {
  char digits[20];
  int  n = 0;

  if (v == 0u) {
    ps_str(s, "0");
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

static void ps_field(proc_str_t *s, const char *key, UINT64 v,
                     const char *unit) {
  ps_str(s, key);
  ps_num(s, v);
  ps_str(s, unit);
}

/* ---- content generation ------------------------------------------------ */

static void proc_generate(UINT32 file) {
  proc_str_t s;
  UINT64     total, free, used, up_us, ticks;

  s.buf = g_proc_buf;
  s.len = 0u;
  s.cap = PROC_BUF_MAX;
  s.buf[0] = '\0';
  total = pmm_total_pages() * 4096u;
  free = pmm_free_count() * 4096u;
  used = total > free ? total - free : 0u;
  up_us = cpu_uptime_us();
  ticks = sched_ticks();

  switch (file) {
  case 0: /* version */
    ps_str(&s, "Novus OS ");
    ps_str(&s, NOVUS_VERSION_STRING);
    ps_str(&s, " (");
    ps_str(&s, NOVUS_VERSION_NAME);
    ps_str(&s, ")\n");
    break;

  case 1: /* meminfo */
    ps_field(&s, "MemTotal: ", total / 1048576u, " MiB\n");
    ps_field(&s, "MemFree: ", free / 1048576u, " MiB\n");
    ps_field(&s, "MemUsed: ", used / 1048576u, " MiB\n");
    ps_field(&s, "PagesTotal: ", pmm_total_pages(), "\n");
    ps_field(&s, "PagesFree: ", pmm_free_count(), "\n");
    break;

  case 2: /* uptime */
    ps_field(&s, "UptimeSeconds: ", up_us / 1000000u, "\n");
    ps_field(&s, "UptimeMicros: ", up_us, "\n");
    ps_field(&s, "SchedulerTicks: ", ticks, "\n");
    break;

  case 3: /* cpuinfo */
    ps_str(&s, "Architecture: x86_64\n");
    ps_field(&s, "CPUsOnline: ",
             (shared_mem_get() != NULL
                  ? (UINT64)shared_mem_get()->ap_online_count + 1u : 1u),
             "\n");
    ps_field(&s, "SMP: ", (UINT64)CONFIG_NOVUS_SMP, "\n");
    ps_field(&s, "SchedulerTicks: ", ticks, "\n");
    break;

  case 4: { /* loadavg */
    UINT64 tasks = sched_task_count();
    UINT64 sec = up_us / 1000000u;

    ps_field(&s, "Tasks: ", tasks, "\n");
    ps_field(&s, "Ticks: ", ticks, "\n");
    ps_str(&s, "Load1: ");
    if (sec == 0u) {
      ps_str(&s, "0.00\n");
    } else {
      /* Ticks per second over the lifetime of the boot, scaled by 100. */
      ps_num(&s, (ticks * 100u) / sec);
      ps_str(&s, "/100\n");
    }
    break;
  }

  case 5: { /* tasks */
    sched_process_info_t info[64];
    UINT32 n = sched_process_list(info, 64u);
    UINT32 i;

    ps_str(&s, "PID PPID STATE NAME\n");
    for (i = 0; i < n; i++) {
      UINT32 j;
      ps_num(&s, info[i].pid);
      ps_str(&s, " ");
      ps_num(&s, info[i].ppid);
      ps_str(&s, " ");
      ps_num(&s, info[i].state);
      ps_str(&s, " ");
      for (j = 0; j < sizeof(info[i].name) && info[i].name[j] != '\0'; j++) {
        if (s.len + 1u < s.cap) {
          s.buf[s.len++] = info[i].name[j];
        }
      }
      ps_str(&s, "\n");
    }
    break;
  }

  case 6: { /* mounts */
    UINT32 count = vfs_mount_count();
    UINT32 i;

    ps_str(&s, "MOUNT DEVICE FSTYPE RO\n");
    for (i = 0; i < count; i++) {
      const vfs_mount_t *m = vfs_mount_at(i);

      if (m == NULL || !m->active) {
        continue;
      }
      ps_str(&s, m->path);
      ps_str(&s, " ");
      ps_str(&s, m->dev);
      ps_str(&s, " ");
      ps_str(&s, m->fstype);
      ps_str(&s, m->readonly ? " ro\n" : " rw\n");
    }
    break;
  }

  case 7: /* irq */
    ps_field(&s, "Registered: ", irq_registered_count(), "\n");
    ps_field(&s, "Leak: ", (UINT64)irq_leak_count(), "\n");
    break;

  default:
    break;
  }
  g_proc_len = s.len;
}

/* Refresh on demand; callers hold g_proc_lock. */
static void proc_refresh(UINT32 file) {
  proc_generate(file);
}

/* ---- VFS back end ------------------------------------------------------- */

static UINT32 proc_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 i;

  (void)fs;
  if (dir != 1u || name == NULL) {
    return 0u;
  }
  for (i = 0; i < PROC_FILES; i++) {
    {
      UINT32 len = 0u;

      while (g_proc_names[i][len] != '\0') {
        len++;
      }
      if (proc_strlen(name) == len && memcmp(name, g_proc_names[i], len) == 0) {
        return i + 2u;
      }
    }
  }
  return 0u;
}

static int proc_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  int    rc = 0;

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
  if (ino < 2u || ino > PROC_FILES + 1u) {
    return -1;
  }
  irqspin_lock(&g_proc_lock);
  proc_refresh(ino - 2u);
  if (size != NULL) {
    *size = g_proc_len;
  }
  irqspin_unlock(&g_proc_lock);
  return rc;
}

static INT64 proc_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                       UINT32 len) {
  UINT64 copy;

  (void)fs;
  if (ino < 2u || ino > PROC_FILES + 1u || buf == NULL) {
    return -1;
  }
  irqspin_lock(&g_proc_lock);
  proc_refresh(ino - 2u);
  if (off >= g_proc_len) {
    irqspin_unlock(&g_proc_lock);
    return 0;
  }
  copy = g_proc_len - off;
  if (copy > len) {
    copy = len;
  }
  memcpy(buf, g_proc_buf + off, (UINTN)copy);
  irqspin_unlock(&g_proc_lock);
  return (INT64)copy;
}

static int proc_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb,
                        void *arg) {
  UINT32 i;

  (void)fs;
  if (dir != 1u || cb == NULL) {
    return -1;
  }
  for (i = 0; i < PROC_FILES; i++) {
    cb(arg, i + 2u, g_proc_names[i]);
  }
  return 0;
}

static int proc_sync(vfs_fs_t *fs) {
  (void)fs;
  return 0; /* generated content: nothing to flush */
}

static vfs_fs_t g_procfs_view;

static void procfs_init_view(void) {
  memset(&g_procfs_view, 0, sizeof(g_procfs_view));
  irqspin_init(&g_proc_lock);
  g_procfs_view.kind = VFS_KIND_PROC;
  g_procfs_view.root = 1u;
  g_procfs_view.readonly = 1u;
  g_procfs_view.persistent = 0u;
  g_procfs_view.lookup = proc_lookup;
  g_procfs_view.stat = proc_stat;
  g_procfs_view.read = proc_read;
  g_procfs_view.readdir = proc_readdir;
  g_procfs_view.sync = proc_sync;
}

/* Mount /proc in the deferred phase (after all the data sources are live)
 * and prove three representative files through the normal VFS path:
 * /proc/meminfo (memory), /proc/tasks (processes), /proc/loadavg (load). */
int procfs_mount(void) {
  char buf[512];
  UINT64 size = 0;
  UINT16 mode = 0;
  vfs_fs_t *fs = NULL;
  UINT32 ino;

  procfs_init_view();
  if (vfs_mount_add("/proc", &g_procfs_view, "proc", "proc", 1) != 0) {
    klog_emit(KLOG_WARN, "[PROC] mount table registration failed");
    return 1;
  }
  /* Proof through the path dispatcher, not just the vtable directly.
   * vfs_read_file() checks the exact length, so stat the generated file
   * first through the same vtable the syscall layer uses. */
  ino = vfs_resolve_path("/proc/meminfo", &fs);
  if (ino == 0u || fs != &g_procfs_view ||
      fs->stat(fs, ino, &size, &mode) != 0 || size == 0u ||
      size >= sizeof(buf) ||
      vfs_read_file(fs, "/meminfo", buf, (UINT32)size) != 0 ||
      memcmp(buf, "MemTotal: ", 10) != 0) {
    klog_emit(KLOG_WARN, "[PROC] selftest FAIL: /proc/meminfo");
    return 1;
  }
  ino = vfs_resolve_path("/proc/tasks", &fs);
  if (ino == 0u || fs->stat(fs, ino, &size, NULL) != 0 ||
      size == 0u || size >= sizeof(buf) ||
      vfs_read_file(fs, "/tasks", buf, (UINT32)size) != 0 ||
      memcmp(buf, "PID PPID STATE NAME", 19) != 0) {
    klog_emit(KLOG_WARN, "[PROC] selftest FAIL: /proc/tasks");
    return 1;
  }
  ino = vfs_resolve_path("/proc/loadavg", &fs);
  if (ino == 0u || fs->stat(fs, ino, &size, &mode) != 0 || size == 0u) {
    klog_emit(KLOG_WARN, "[PROC] selftest FAIL: /proc/loadavg");
    return 1;
  }
  klog_emit(KLOG_INFO, "[PROC] /proc mounted: 8 synthetic files, selftest PASS");
  return 0;
}
