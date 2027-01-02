/**
 * Novus OS - temporary/cache cleanup policy engine (kernel/temp_clean.h).
 *
 * The cleaner walks at most the three well-known scratch roots:
 *   /tmp                     RAM scratch
 *   /temp                    persistent scratch (handoff slots protected)
 *   /Users/alice/.cache      per-user cache directory
 *
 * Everything is bounded: per-directory entry snapshot 128, pending directory
 * stack 16, prune list 48, traversal depth 8 and 1024 inspected files per
 * run. Policy caps (max_files / max_bytes) stop deletion earlier and set
 * last_limit_hit; the next run picks up what was left behind.
 */

#include "temp_clean.h"
#include "nvus_paths.h"
#include "clock.h"
#include "kernel.h"
#include "errno.h"
#include "../fs/vfs.h"
#include "../fs/vfs_mount.h"

#define TCLN_MAGIC   0x4E4C4354u /* "TCLN" little-endian */
#define TCLN_DISK_VER 1u

#define TC_ROOT_COUNT 3u
#define TC_ROOT_TMP   0u
#define TC_ROOT_TEMP  1u
#define TC_ROOT_CACHE 2u

#define TC_MAX_ENTRIES 128u
#define TC_MAX_DIRS    48u
#define TC_MAX_STACK   16u
#define TC_MAX_DEPTH   8u
#define TC_MAX_SCAN    1024u

#define TC_REMOVE_NOT_EMPTY 1

typedef struct {
  UINT32 magic;
  UINT16 version;
  UINT16 reserved0;
  UINT8  auto_enabled;
  UINT8  run_on_boot;
  UINT8  clean_tmp;
  UINT8  clean_temp;
  UINT8  clean_cache;
  UINT8  recurse;
  UINT8  keep_slots;
  UINT8  remove_empty_dirs;
  UINT16 interval_min;
  UINT16 max_files;
  UINT32 max_bytes;
} temp_clean_disk_t;

_Static_assert(sizeof(temp_clean_disk_t) == 24u, "cleanup.cfg layout");

typedef struct {
  char  name[VFS_NAME_MAX + 1u];
  UINT8 is_dir;
  UINT64 size;
} tc_entry_t;

typedef struct {
  char  path[VFS_PATH_MAX];
  UINT8 depth;
} tc_stack_item_t;

static const char *const g_root_paths[TC_ROOT_COUNT] = {
  "/tmp", "/temp", "/Users/alice/.cache"
};

static temp_clean_cfg_t    g_cfg;
static temp_clean_status_t g_stat;
static int                 g_inited;
static volatile UINT8      g_running;
static UINT64              g_next_due_ns;
static UINT32              g_version;

/* Shared scratch buffers: the busy flag guarantees one scan at a time. */
static tc_entry_t      g_entries[TC_MAX_ENTRIES];
static char            g_dirs[TC_MAX_DIRS][VFS_PATH_MAX];
static tc_stack_item_t g_stack[TC_MAX_STACK];

typedef void (*tc_list_fn)(void *ctx, const char *name, UINT8 is_dir,
                           UINT64 size);

typedef struct {
  vfs_fs_t *fs;
  tc_list_fn cb;
  void *cbctx;
} tc_vfs_list_ctx_t;

typedef struct {
  tc_entry_t *entries;
  UINT32 cap;
  UINT32 n;
  UINT8 overflow;
} tc_collect_t;

static void tc_copy_str(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;
  if (dst == 0 || cap == 0) return;
  if (src != 0) {
    while (i + 1u < cap && src[i] != '\0') {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static int tc_str_eq(const char *a, const char *b) {
  if (a == 0 || b == 0) return 0;
  while (*a != '\0' && *b != '\0') {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return *a == *b;
}

static int tc_starts_with(const char *s, const char *prefix) {
  UINT32 i = 0;
  if (s == 0 || prefix == 0) return 0;
  while (prefix[i] != '\0') {
    if (s[i] != prefix[i]) return 0;
    i++;
  }
  return 1;
}

static int tc_name_is_dot(const char *name) {
  if (name == 0) return 1;
  if (name[0] == '.' && name[1] == '\0') return 1;
  if (name[0] == '.' && name[1] == '.' && name[2] == '\0') return 1;
  return 0;
}

static UINT32 tc_intervals_ns(const temp_clean_cfg_t *cfg) {
  return (UINT32)cfg->interval_min * 60u;
}

static void tc_arm_periodic(void) {
  if (g_inited && g_cfg.auto_enabled && g_cfg.interval_min > 0u) {
    g_next_due_ns = clock_monotonic_ns() +
                    (UINT64)tc_intervals_ns(&g_cfg) * 1000000000ULL;
  } else {
    g_next_due_ns = 0u;
  }
}

/* ---- defaults / validation / persistence ------------------------------ */

static void tc_defaults(temp_clean_cfg_t *c) {
  memset(c, 0, sizeof(*c));
  c->auto_enabled = 1u;
  c->run_on_boot = 1u;
  c->clean_tmp = 1u;
  c->clean_temp = 1u;
  c->clean_cache = 1u;
  c->recurse = 1u;
  c->keep_slots = 1u;
  c->remove_empty_dirs = 1u;
  c->interval_min = 60u;
  c->max_files = 128u;
  c->max_bytes = 0u;
}

int temp_clean_cfg_valid(const temp_clean_cfg_t *cfg) {
  if (cfg == 0) return 0;
  if (cfg->auto_enabled > 1u || cfg->run_on_boot > 1u ||
      cfg->clean_tmp > 1u || cfg->clean_temp > 1u ||
      cfg->clean_cache > 1u || cfg->recurse > 1u ||
      cfg->keep_slots > 1u || cfg->remove_empty_dirs > 1u) {
    return 0;
  }
  if (cfg->interval_min > TEMP_CLEAN_MAX_INTERVAL_MIN) return 0;
  if (cfg->max_files < TEMP_CLEAN_MIN_MAX_FILES ||
      cfg->max_files > TEMP_CLEAN_MAX_MAX_FILES) {
    return 0;
  }
  return 1;
}

static void tc_pack_disk(const temp_clean_cfg_t *c, temp_clean_disk_t *d) {
  memset(d, 0, sizeof(*d));
  d->magic = TCLN_MAGIC;
  d->version = TCLN_DISK_VER;
  d->auto_enabled = c->auto_enabled;
  d->run_on_boot = c->run_on_boot;
  d->clean_tmp = c->clean_tmp;
  d->clean_temp = c->clean_temp;
  d->clean_cache = c->clean_cache;
  d->recurse = c->recurse;
  d->keep_slots = c->keep_slots;
  d->remove_empty_dirs = c->remove_empty_dirs;
  d->interval_min = c->interval_min;
  d->max_files = c->max_files;
  d->max_bytes = c->max_bytes;
}

static int tc_unpack_disk(const temp_clean_disk_t *d, temp_clean_cfg_t *c) {
  if (d->magic != TCLN_MAGIC || d->version != TCLN_DISK_VER) return 0;
  memset(c, 0, sizeof(*c));
  c->auto_enabled = d->auto_enabled;
  c->run_on_boot = d->run_on_boot;
  c->clean_tmp = d->clean_tmp;
  c->clean_temp = d->clean_temp;
  c->clean_cache = d->clean_cache;
  c->recurse = d->recurse;
  c->keep_slots = d->keep_slots;
  c->remove_empty_dirs = d->remove_empty_dirs;
  c->interval_min = d->interval_min;
  c->max_files = d->max_files;
  c->max_bytes = d->max_bytes;
  return temp_clean_cfg_valid(c);
}

static void tc_save(void) {
  vfs_fs_t *fs;
  temp_clean_disk_t disk;

  if (!vfs_root_persistent()) return;
  fs = vfs_root();
  if (fs == 0) return;
  tc_pack_disk(&g_cfg, &disk);
  if (vfs_write_file(fs, NVUS_CLEANUP_CFG_FILE, &disk, sizeof(disk)) != 0) {
    kputs("[CLEAN] cfg: write failed\n");
  }
}

/* ---- VFS adapter -------------------------------------------------------
 * Paths such as /tmp live on their own mounts (tmpfs), so every operation
 * resolves the mount through the public mount-aware VFS entry points rather
 * than walking vfs_root() by hand. Listing resolves (mount, inode) once and
 * hands that view to the backend's readdir callback; removal uses the
 * mount-aware unlink/rmdir helpers, which also enforce ro mounts, the
 * /Novus guard and the non-empty-directory rule. */

static void tc_vfs_list_cb(void *ctx, UINT32 ino, const char *name) {
  tc_vfs_list_ctx_t *lc = (tc_vfs_list_ctx_t *)ctx;
  UINT64 size = 0u;
  UINT16 mode = 0u;

  if (lc == 0 || lc->fs == 0 || lc->cb == 0 || name == 0) return;
  if (tc_name_is_dot(name)) return;
  if (lc->fs->stat != 0 &&
      lc->fs->stat(lc->fs, ino, &size, &mode) != 0) {
    return;
  }
  lc->cb(lc->cbctx, name, (UINT8)(mode == VFS_MODE_DIR ? 1u : 0u), size);
}

static int tc_vfs_list(void *arg, const char *path, tc_list_fn cb, void *ctx) {
  vfs_fs_t *fs = 0;
  tc_vfs_list_ctx_t lc;
  UINT32 ino;
  UINT64 size = 0u;
  UINT16 mode = 0u;

  (void)arg;
  if (path == 0 || cb == 0) return -1;
  ino = vfs_resolve_path(path, &fs);
  if (ino == 0u || fs == 0 || fs->readdir == 0) return -1;
  if (fs->stat != 0 && fs->stat(fs, ino, &size, &mode) == 0 &&
      mode != VFS_MODE_DIR) {
    return -1;
  }
  lc.fs = fs;
  lc.cb = cb;
  lc.cbctx = ctx;
  return fs->readdir(fs, ino, tc_vfs_list_cb, &lc) == 0 ? 0 : -1;
}

static int tc_vfs_remove(void *arg, const char *path, UINT8 is_dir) {
  int rc;
  (void)arg;
  if (path == 0 || path[0] != '/') return -1;
  if (is_dir) {
    rc = vfs_mount_rmdir_path(path);
    if (rc == 0) return 0;
    if (rc == SVC_ENOTEMPTY) return TC_REMOVE_NOT_EMPTY;
    return -1;
  }
  return vfs_mount_unlink_path(path) == 0 ? 0 : -1;
}

/* ---- scan -------------------------------------------------------------- */

static int tc_join_path(char *out, const char *dir, const char *name) {
  UINT32 dl = 0u;
  UINT32 nl = 0u;
  UINT32 n = 0u;

  if (out == 0 || dir == 0 || name == 0 || name[0] == '\0') return -1;
  while (dir[dl] != '\0') {
    if (dl + 1u >= VFS_PATH_MAX) return -1;
    dl++;
  }
  while (name[nl] != '\0') {
    if (nl > VFS_NAME_MAX) return -1;
    nl++;
  }
  if (dl == 1u && dir[0] == '/') {
    if (1u + nl >= VFS_PATH_MAX) return -1;
    out[0] = '/';
    n = 1u;
  } else {
    if (dl + 1u + nl >= VFS_PATH_MAX) return -1;
    while (n < dl) {
      out[n] = dir[n];
      n++;
    }
    out[n++] = '/';
  }
  if (n + nl >= VFS_PATH_MAX) return -1;
  for (UINT32 i = 0u; i < nl; i++) out[n + i] = name[i];
  out[n + nl] = '\0';
  return 0;
}

static int tc_protected_path(const char *path, const temp_clean_cfg_t *cfg) {
  if (cfg == 0 || cfg->keep_slots == 0u || path == 0) return 0;
  if (tc_str_eq(path, "/temp/launch") ||
      tc_starts_with(path, "/temp/launch/")) {
    return 1;
  }
  if (tc_str_eq(path, "/temp/novusd") ||
      tc_starts_with(path, "/temp/novusd/")) {
    return 1;
  }
  return 0;
}

static void tc_collect_cb(void *ctx, const char *name, UINT8 is_dir,
                          UINT64 size) {
  tc_collect_t *col = (tc_collect_t *)ctx;
  tc_entry_t *e;
  UINT32 n = 0u;

  if (col == 0 || name == 0 || tc_name_is_dot(name)) return;
  while (name[n] != '\0') {
    if (n >= VFS_NAME_MAX) {
      col->overflow = 1u;
      return;
    }
    n++;
  }
  if (col->n >= col->cap) {
    col->overflow = 1u;
    return;
  }
  e = &col->entries[col->n++];
  for (UINT32 i = 0u; i <= n; i++) e->name[i] = (i < n) ? name[i] : '\0';
  e->is_dir = is_dir;
  e->size = size;
}

typedef struct {
  vfs_fs_t *fs;
  int (*list_dir)(void *ctx, const char *path, tc_list_fn cb, void *cbctx);
  int (*remove_path)(void *ctx, const char *path, UINT8 is_dir);
  const temp_clean_cfg_t *cfg;
  UINT32 scanned;
  UINT32 deleted_files;
  UINT32 deleted_dirs;
  UINT32 skipped;
  UINT32 errors;
  UINT32 limit_hit;
  UINT32 dir_count;
  UINT32 stack_n;
  UINT64 freed;
} tc_run_t;

static int tc_push_dir(tc_run_t *r, const char *path, UINT8 depth) {
  if (r == 0 || path == 0 || r->stack_n >= TC_MAX_STACK) return -1;
  tc_copy_str(g_stack[r->stack_n].path, VFS_PATH_MAX, path);
  g_stack[r->stack_n].depth = depth;
  r->stack_n++;
  return 0;
}

static void tc_scan(tc_run_t *r) {
  UINT8 stop = 0u;

  for (UINT32 ri = 0u; ri < TC_ROOT_COUNT && !stop; ri++) {
    const char *root = g_root_paths[ri];
    UINT8 enabled = 0u;

    switch (ri) {
    case TC_ROOT_TMP:   enabled = r->cfg->clean_tmp; break;
    case TC_ROOT_TEMP:  enabled = r->cfg->clean_temp; break;
    case TC_ROOT_CACHE: enabled = r->cfg->clean_cache; break;
    default: break;
    }
    if (!enabled) continue;
    if (tc_protected_path(root, r->cfg)) continue;
    if (tc_push_dir(r, root, 0u) != 0) {
      r->limit_hit = 1u;
      r->skipped++;
    }
  }

  while (r->stack_n > 0u && !stop) {
    char dir[VFS_PATH_MAX];
    UINT8 depth;
    tc_collect_t col;
    int list_rc;

    r->stack_n--;
    tc_copy_str(dir, sizeof(dir), g_stack[r->stack_n].path);
    depth = g_stack[r->stack_n].depth;

    if (depth > 0u && r->cfg->remove_empty_dirs) {
      if (r->dir_count < TC_MAX_DIRS) {
        tc_copy_str(g_dirs[r->dir_count], VFS_PATH_MAX, dir);
        r->dir_count++;
      } else {
        r->limit_hit = 1u;
        r->skipped++;
      }
    }

    memset(&col, 0, sizeof(col));
    col.entries = g_entries;
    col.cap = TC_MAX_ENTRIES;
    list_rc = r->list_dir(r->fs, dir, tc_collect_cb, &col);
    if (list_rc != 0) {
      /* A missing cache/temp root is normal; a failure below a root is an
       * error worth reporting. */
      if (depth > 0u) r->errors++;
      continue;
    }
    if (col.overflow) {
      r->limit_hit = 1u;
      r->skipped++;
    }

    for (UINT32 k = 0u; k < col.n && !stop; k++) {
      tc_entry_t *e = &col.entries[k];
      char child[VFS_PATH_MAX];

      if (tc_join_path(child, dir, e->name) != 0) {
        r->skipped++;
        r->limit_hit = 1u;
        continue;
      }
      if (e->is_dir) {
        if (tc_protected_path(child, r->cfg)) {
          r->skipped++;
          continue;
        }
        if (!r->cfg->recurse || depth >= TC_MAX_DEPTH) {
          r->skipped++;
          continue;
        }
        if (tc_push_dir(r, child, (UINT8)(depth + 1u)) != 0) {
          r->limit_hit = 1u;
          r->skipped++;
        }
        continue;
      }

      if (tc_protected_path(child, r->cfg)) {
        r->skipped++;
        continue;
      }
      if (r->scanned >= TC_MAX_SCAN) {
        r->limit_hit = 1u;
        stop = 1u;
        break;
      }
      r->scanned++;
      if (r->cfg->max_files > 0u &&
          r->deleted_files >= (UINT32)r->cfg->max_files) {
        r->limit_hit = 1u;
        stop = 1u;
        break;
      }
      if (r->cfg->max_bytes > 0u) {
        if (r->freed >= (UINT64)r->cfg->max_bytes) {
          r->limit_hit = 1u;
          stop = 1u;
          break;
        }
        if (e->size > (UINT64)r->cfg->max_bytes - r->freed) {
          /* This file alone would exceed the per-run byte budget; leave it
           * for a future run and keep checking smaller candidates. */
          r->skipped++;
          continue;
        }
      }
      if (r->remove_path(r->fs, child, 0u) == 0) {
        r->deleted_files++;
        r->freed += e->size;
        if (r->cfg->max_files > 0u &&
            r->deleted_files >= (UINT32)r->cfg->max_files) {
          r->limit_hit = 1u;
          stop = 1u;
        } else if (r->cfg->max_bytes > 0u &&
                   r->freed >= (UINT64)r->cfg->max_bytes) {
          r->limit_hit = 1u;
          stop = 1u;
        }
      } else {
        r->errors++;
      }
    }
  }

  /* Pre-order recording means reversing the prune list removes children
   * before their parents. Non-empty directories are normal (still in use). */
  if (r->cfg->remove_empty_dirs) {
    for (UINT32 j = r->dir_count; j > 0u; j--) {
      const char *path = g_dirs[j - 1u];
      int rc;

      if (tc_protected_path(path, r->cfg)) continue;
      rc = r->remove_path(r->fs, path, 1u);
      if (rc == 0) {
        r->deleted_dirs++;
      } else if (rc != TC_REMOVE_NOT_EMPTY) {
        r->errors++;
      }
    }
  }
}

/* ---- public API -------------------------------------------------------- */

void temp_clean_init(void) {
  vfs_fs_t *fs;
  temp_clean_cfg_t loaded;
  temp_clean_disk_t disk;

  memset(&g_cfg, 0, sizeof(g_cfg));
  memset(&g_stat, 0, sizeof(g_stat));
  tc_defaults(&g_cfg);
  g_inited = 1;
  g_running = 0u;
  g_next_due_ns = 0u;
  g_version = 0u;

  if (vfs_root_persistent()) {
    fs = vfs_root();
    if (fs != 0) {
      memset(&disk, 0, sizeof(disk));
      if (vfs_read_file(fs, NVUS_CLEANUP_CFG_FILE, &disk, sizeof(disk)) == 0 &&
          tc_unpack_disk(&disk, &loaded)) {
        g_cfg = loaded;
      } else {
        kputs("[CLEAN] cfg: defaults (no valid cleanup.cfg)\n");
      }
    }
  }
  tc_arm_periodic();
  kputs("[CLEAN] init: auto=");
  kputs_dec((UINT64)g_cfg.auto_enabled);
  kputs(" boot=");
  kputs_dec((UINT64)g_cfg.run_on_boot);
  kputs(" interval=");
  kputs_dec((UINT64)g_cfg.interval_min);
  kputs(" min max_files=");
  kputs_dec((UINT64)g_cfg.max_files);
  kputs("\n");
}

void temp_clean_get_cfg(temp_clean_cfg_t *out) {
  if (out != 0) *out = g_cfg;
}

int temp_clean_apply_cfg(const temp_clean_cfg_t *cfg) {
  if (!temp_clean_cfg_valid(cfg)) return TEMP_CLEAN_EINVAL;
  g_cfg = *cfg;
  g_version++;
  tc_arm_periodic();
  tc_save();
  kputs("[CLEAN] cfg applied: auto=");
  kputs_dec((UINT64)g_cfg.auto_enabled);
  kputs(" interval=");
  kputs_dec((UINT64)g_cfg.interval_min);
  kputs(" max_files=");
  kputs_dec((UINT64)g_cfg.max_files);
  kputs(" max_bytes=");
  kputs_dec((UINT64)g_cfg.max_bytes);
  kputs("\n");
  return TEMP_CLEAN_OK;
}

void temp_clean_reset_defaults(void) {
  temp_clean_cfg_t d;

  tc_defaults(&d);
  g_cfg = d;
  g_version++;
  tc_arm_periodic();
  tc_save();
  kputs("[CLEAN] cfg: reset to defaults\n");
}

int temp_clean_boot_wanted(void) {
  return g_inited && g_cfg.auto_enabled != 0u && g_cfg.run_on_boot != 0u;
}

int temp_clean_run(UINT32 trigger) {
  tc_run_t r;
  UINT64 start_ns;
  UINT64 end_ns;

  if (g_running != 0u) return TEMP_CLEAN_EBUSY;
  g_running = 1u;

  memset(&r, 0, sizeof(r));
  r.fs = vfs_root();
  r.list_dir = tc_vfs_list;
  r.remove_path = tc_vfs_remove;
  r.cfg = &g_cfg;
  start_ns = clock_monotonic_ns();
  if (r.fs != 0) tc_scan(&r);
  end_ns = clock_monotonic_ns();

  g_stat.version = g_version;
  g_stat.runs++;
  g_stat.last_trigger = trigger;
  g_stat.last_scanned = r.scanned;
  g_stat.last_deleted_files = r.deleted_files;
  g_stat.last_deleted_dirs = r.deleted_dirs;
  g_stat.last_skipped = r.skipped;
  g_stat.last_errors = r.errors;
  g_stat.last_limit_hit = r.limit_hit;
  g_stat.last_freed_bytes = r.freed;
  g_stat.total_freed_bytes += r.freed;
  g_stat.last_run_uptime_sec = (UINT32)(end_ns / 1000000000ULL);
  g_stat.last_duration_ms = (end_ns >= start_ns)
                                ? (UINT32)((end_ns - start_ns) / 1000000ULL)
                                : 0u;

  kputs("[CLEAN] trigger=");
  kputs_dec((UINT64)trigger);
  kputs(" scanned=");
  kputs_dec((UINT64)r.scanned);
  kputs(" files=");
  kputs_dec((UINT64)r.deleted_files);
  kputs(" dirs=");
  kputs_dec((UINT64)r.deleted_dirs);
  kputs(" freed=");
  kputs_dec(r.freed);
  kputs(" skipped=");
  kputs_dec((UINT64)r.skipped);
  kputs(" errors=");
  kputs_dec((UINT64)r.errors);
  kputs(" cap=");
  kputs_dec((UINT64)r.limit_hit);
  kputs("\n");

  g_running = 0u;
  return TEMP_CLEAN_OK;
}

void temp_clean_boot_work(void *arg) {
  (void)arg;
  (void)temp_clean_run(TEMP_CLEAN_TRIGGER_BOOT);
}

int temp_clean_poll(UINT64 now_ns) {
  int rc;

  if (!g_inited || g_cfg.auto_enabled == 0u || g_cfg.interval_min == 0u) {
    return 0;
  }
  if (g_next_due_ns == 0u) {
    g_next_due_ns = now_ns +
                    (UINT64)tc_intervals_ns(&g_cfg) * 1000000000ULL;
    return 0;
  }
  if (now_ns < g_next_due_ns) return 0;
  g_next_due_ns = now_ns + (UINT64)tc_intervals_ns(&g_cfg) * 1000000000ULL;
  rc = temp_clean_run(TEMP_CLEAN_TRIGGER_PERIODIC);
  return rc == TEMP_CLEAN_OK ? 1 : 0;
}

void temp_clean_tick(void) {
  (void)temp_clean_poll(clock_monotonic_ns());
}

void temp_clean_status(temp_clean_status_t *out) {
  if (out == 0) return;
  *out = g_stat;
  out->version = g_version;
}
