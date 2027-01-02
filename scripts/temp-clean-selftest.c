/* Host selftest for kernel/temp_clean.c (temp/cache cleanup policy engine).
 *
 * Drives the real module against an in-memory VFS backend:
 *   - defaults, cleanup.cfg persistence, corrupt files and live roots;
 *   - full recursive cleanup of /tmp, /temp and ~/.cache;
 *   - /temp/launch and /temp/novusd protection (and the opt-out switch);
 *   - category selection, recursion/empty-dir switches;
 *   - max_files / max_bytes caps and automatic next-run pickup;
 *   - read-only volumes and unlink failures;
 *   - boot trigger, periodic scheduling and config validation.
 *
 * Build/run: scripts/temp-clean-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "temp_clean.h"
#include "errno.h"
#include "nvus_paths.h"
#include "vfs.h"

#define CHECK(c, msg) do { \
  checks++; \
  if (!(c)) { \
    failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
  } \
} while (0)

static UINT32 checks;
static UINT32 failures;

/* ---- mock kernel logging / clock -------------------------------------- */
static UINT64 g_now_ns;

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
UINT64 clock_monotonic_ns(void) { return g_now_ns; }

/* ---- mock per-filesystem config storage ------------------------------- */
static UINT8  g_cfg[64];
static UINT32 g_cfg_len;
static int    g_cfg_present;
static int    g_persistent = 1;
static int    g_cfg_write_fail;
static UINT32 g_cfg_writes;

int vfs_root_persistent(void) { return g_persistent; }

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  (void)fs;
  if (!path || strcmp(path, NVUS_CLEANUP_CFG_FILE) != 0) return -1;
  if (!g_cfg_present || len != g_cfg_len || len > sizeof(g_cfg)) return -1;
  memcpy(buf, g_cfg, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf, UINT32 len) {
  (void)fs;
  if (!path || strcmp(path, NVUS_CLEANUP_CFG_FILE) != 0) return -1;
  if (g_cfg_write_fail || len > sizeof(g_cfg)) return -1;
  memcpy(g_cfg, buf, len);
  g_cfg_len = len;
  g_cfg_present = 1;
  g_cfg_writes++;
  return 0;
}

/* ---- fake VFS backend -------------------------------------------------- */
typedef struct {
  UINT8  used;
  UINT8  is_dir;
  UINT32 parent;
  char   name[VFS_NAME_MAX + 1u];
  UINT64 size;
} fake_node_t;

#define FAKE_MAX 512u
static fake_node_t g_nodes[FAKE_MAX];
static UINT32 g_next_ino;
static int g_unlink_fail;
static vfs_fs_t g_fs;

static fake_node_t *node_of(UINT32 ino) {
  if (ino == 0u || ino >= FAKE_MAX || !g_nodes[ino].used) return NULL;
  return &g_nodes[ino];
}

static UINT32 fake_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 i;
  (void)fs;
  if (!name || !node_of(dir)) return 0u;
  for (i = 1u; i < FAKE_MAX; i++) {
    if (g_nodes[i].used && g_nodes[i].parent == dir &&
        strcmp(g_nodes[i].name, name) == 0) {
      return i;
    }
  }
  return 0u;
}

static int fake_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  fake_node_t *n = node_of(ino);
  (void)fs;
  if (!n) return -1;
  if (size) *size = n->size;
  if (mode) *mode = n->is_dir ? VFS_MODE_DIR : VFS_MODE_FILE;
  return 0;
}

static int fake_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  UINT32 i;
  (void)fs;
  if (!node_of(dir) || !g_nodes[dir].is_dir) return -1;
  for (i = 1u; i < FAKE_MAX; i++) {
    if (g_nodes[i].used && g_nodes[i].parent == dir) {
      cb(arg, i, g_nodes[i].name);
    }
  }
  return 0;
}

static int fake_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 ino = fake_lookup(fs, dir, name);
  if (g_unlink_fail || ino == 0u) return -1;
  memset(&g_nodes[ino], 0, sizeof(g_nodes[ino]));
  return 0;
}

vfs_fs_t *vfs_root(void) { return &g_fs; }

static UINT32 fake_ino(const char *path) {
  UINT32 ino = 1u;
  const char *p = path;
  if (!path || path[0] != '/') return 0u;
  while (*p == '/') p++;
  while (*p) {
    char comp[VFS_NAME_MAX + 1u];
    UINT32 n = 0u;
    while (*p && *p != '/') {
      if (n >= VFS_NAME_MAX) return 0u;
      comp[n++] = *p++;
    }
    comp[n] = '\0';
    while (*p == '/') p++;
    if (n == 0u) break;
    ino = fake_lookup(&g_fs, ino, comp);
    if (ino == 0u) return 0u;
  }
  return ino;
}

UINT32 vfs_resolve_path(const char *path, vfs_fs_t **out_fs) {
  if (out_fs) *out_fs = &g_fs;
  return fake_ino(path);
}

static UINT32 fake_parent_of(const char *path, char *leaf, UINTN leafcap) {
  UINTN len, slash;
  char parent[VFS_PATH_MAX];

  if (!path || path[0] != '/') return 0u;
  len = (UINTN)strlen(path);
  while (len > 1u && path[len - 1u] == '/') len--;
  slash = len;
  while (slash > 0u && path[slash - 1u] != '/') slash--;
  if (slash == 0u || len - slash + 1u > leafcap) return 0u;
  if (slash == 1u) {
    parent[0] = '/'; parent[1] = '\0';
  } else {
    if (slash >= sizeof(parent)) return 0u;
    memcpy(parent, path, slash - 1u);
    parent[slash - 1u] = '\0';
  }
  memcpy(leaf, path + slash, len - slash);
  leaf[len - slash] = '\0';
  return fake_ino(parent);
}

int vfs_mount_unlink_path(const char *path) {
  char leaf[VFS_NAME_MAX + 1u];
  UINT32 parent, ino;
  if (g_fs.readonly) return SVC_EROFS;
  parent = fake_parent_of(path, leaf, sizeof(leaf));
  if (parent == 0u) return SVC_ENOENT;
  ino = fake_lookup(&g_fs, parent, leaf);
  if (ino == 0u) return SVC_ENOENT;
  if (node_of(ino)->is_dir) return -1;
  return fake_unlink(&g_fs, parent, leaf) == 0 ? 0 : -1;
}

int vfs_mount_rmdir_path(const char *path) {
  char leaf[VFS_NAME_MAX + 1u];
  UINT32 parent, ino, i;
  if (g_fs.readonly) return SVC_EROFS;
  parent = fake_parent_of(path, leaf, sizeof(leaf));
  if (parent == 0u) return SVC_ENOENT;
  ino = fake_lookup(&g_fs, parent, leaf);
  if (ino == 0u) return SVC_ENOENT;
  if (!node_of(ino)->is_dir) return -1;
  for (i = 1u; i < FAKE_MAX; i++) {
    if (g_nodes[i].used && g_nodes[i].parent == ino) return SVC_ENOTEMPTY;
  }
  return fake_unlink(&g_fs, parent, leaf) == 0 ? 0 : -1;
}

static UINT32 fake_add(UINT32 parent, const char *name, int is_dir, UINT64 size) {
  UINT32 ino;
  for (ino = g_next_ino; ino < FAKE_MAX; ino++) {
    if (!g_nodes[ino].used) break;
  }
  if (ino >= FAKE_MAX) return 0u;
  g_next_ino = ino + 1u;
  memset(&g_nodes[ino], 0, sizeof(g_nodes[ino]));
  g_nodes[ino].used = 1u;
  g_nodes[ino].is_dir = (UINT8)(is_dir ? 1u : 0u);
  g_nodes[ino].parent = parent;
  g_nodes[ino].size = size;
  strncpy(g_nodes[ino].name, name, VFS_NAME_MAX);
  g_nodes[ino].name[VFS_NAME_MAX] = '\0';
  return ino;
}

static UINT32 fake_add_under(const char *parent_path, const char *name,
                             int is_dir, UINT64 size) {
  UINT32 parent = fake_ino(parent_path);
  if (parent == 0u) return 0u;
  return fake_add(parent, name, is_dir, size);
}

static void fake_fs_reset(void) {
  memset(g_nodes, 0, sizeof(g_nodes));
  memset(&g_fs, 0, sizeof(g_fs));
  g_fs.root = 1u;
  g_fs.lookup = fake_lookup;
  g_fs.stat = fake_stat;
  g_fs.readdir = fake_readdir;
  g_fs.unlink = fake_unlink;
  g_next_ino = 2u;
  g_unlink_fail = 0;
  g_cfg_len = 0u;
  g_cfg_present = 0;
  g_persistent = 1;
  g_cfg_write_fail = 0;
  g_cfg_writes = 0u;
  g_now_ns = 1000000000ULL; /* 1 s uptime */
  g_nodes[1].used = 1u;
  g_nodes[1].is_dir = 1u;
  g_nodes[1].parent = 0u;
  strcpy(g_nodes[1].name, "/");
  (void)fake_add_under("/", "tmp", 1, 0u);
  (void)fake_add_under("/", "temp", 1, 0u);
  (void)fake_add_under("/temp", "launch", 1, 0u);
  (void)fake_add_under("/temp", "novusd", 1, 0u);
  (void)fake_add_under("/", "Users", 1, 0u);
  (void)fake_add_under("/Users", "alice", 1, 0u);
  (void)fake_add_under("/Users/alice", ".cache", 1, 0u);
}

static temp_clean_cfg_t default_cfg(void) {
  temp_clean_cfg_t c;
  memset(&c, 0, sizeof(c));
  c.auto_enabled = 1u;
  c.run_on_boot = 1u;
  c.clean_tmp = 1u;
  c.clean_temp = 1u;
  c.clean_cache = 1u;
  c.recurse = 1u;
  c.keep_slots = 1u;
  c.remove_empty_dirs = 1u;
  c.interval_min = 60u;
  c.max_files = 128u;
  c.max_bytes = 0u;
  return c;
}

int main(void) {
  temp_clean_cfg_t c, got;
  temp_clean_status_t st;

  /* 1. Fresh live root: documented defaults, RAM only, boot wanted. */
  fake_fs_reset();
  g_persistent = 0;
  temp_clean_init();
  temp_clean_get_cfg(&got);
  CHECK(got.auto_enabled == 1u && got.run_on_boot == 1u, "default auto/boot");
  CHECK(got.clean_tmp == 1u && got.clean_temp == 1u && got.clean_cache == 1u,
        "default categories");
  CHECK(got.recurse == 1u && got.keep_slots == 1u && got.remove_empty_dirs == 1u,
        "default flags");
  CHECK(got.interval_min == 60u && got.max_files == 128u && got.max_bytes == 0u,
        "default limits");
  CHECK(temp_clean_boot_wanted() == 1, "boot cleanup wanted by default");
  CHECK(g_cfg_writes == 0u && g_cfg_present == 0, "live root never writes cfg");

  /* 2. Validation bounds. */
  c = default_cfg();
  CHECK(temp_clean_cfg_valid(&c) == 1, "valid default cfg");
  CHECK(temp_clean_cfg_valid(NULL) == 0, "null cfg invalid");
  c = default_cfg(); c.auto_enabled = 2u;
  CHECK(temp_clean_cfg_valid(&c) == 0, "bool 2 rejected");
  c = default_cfg(); c.clean_cache = 9u;
  CHECK(temp_clean_cfg_valid(&c) == 0, "category bool rejected");
  c = default_cfg(); c.interval_min = 1441u;
  CHECK(temp_clean_cfg_valid(&c) == 0, "interval 1441 rejected");
  c = default_cfg(); c.interval_min = 0u;
  CHECK(temp_clean_cfg_valid(&c) == 1, "interval 0 valid (periodic off)");
  c = default_cfg(); c.max_files = 0u;
  CHECK(temp_clean_cfg_valid(&c) == 0, "max_files 0 rejected");
  c = default_cfg(); c.max_files = 513u;
  CHECK(temp_clean_cfg_valid(&c) == 0, "max_files 513 rejected");
  c = default_cfg(); c.max_files = 512u;
  CHECK(temp_clean_cfg_valid(&c) == 1, "max_files 512 valid");
  CHECK(temp_clean_apply_cfg(NULL) == TEMP_CLEAN_EINVAL, "apply null rejected");

  /* 3. Persistent apply/load and rejected apply leaves policy untouched. */
  fake_fs_reset();
  temp_clean_init();
  c = default_cfg();
  c.run_on_boot = 0u; c.clean_temp = 0u; c.recurse = 0u;
  c.remove_empty_dirs = 0u; c.interval_min = 30u; c.max_files = 10u;
  c.max_bytes = 2048u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply valid cfg");
  CHECK(g_cfg_writes == 1u && g_cfg_present == 1 && g_cfg_len == 24u,
        "cleanup.cfg written (24 bytes)");
  CHECK(g_cfg[0] == 'T' && g_cfg[1] == 'C' && g_cfg[2] == 'L' && g_cfg[3] == 'N',
        "cleanup.cfg magic bytes");
  temp_clean_status(&st);
  CHECK(st.version == 1u && st.runs == 0u, "version bumped by apply");
  CHECK(temp_clean_apply_cfg(NULL) == TEMP_CLEAN_EINVAL, "null rejected");
  c.auto_enabled = 4u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_EINVAL, "bad bool rejected");
  CHECK(g_cfg_writes == 1u, "rejected apply did not write");
  temp_clean_get_cfg(&got);
  CHECK(got.auto_enabled == 1u && got.interval_min == 30u, "policy unchanged");
  /* Re-init acts as a reboot: persisted policy and fresh counters. */
  temp_clean_init();
  temp_clean_get_cfg(&got);
  CHECK(got.run_on_boot == 0u && got.clean_temp == 0u && got.recurse == 0u &&
        got.remove_empty_dirs == 0u && got.interval_min == 30u &&
        got.max_files == 10u && got.max_bytes == 2048u, "cfg loaded after reboot");
  temp_clean_status(&st);
  CHECK(st.version == 0u && st.runs == 0u, "runtime counters reset on init");

  /* 4. Corrupt or out-of-range disk config falls back to defaults. */
  fake_fs_reset();
  g_cfg_present = 1;
  g_cfg_len = 24u;
  memset(g_cfg, 0xA5, 24u);
  temp_clean_init();
  temp_clean_get_cfg(&got);
  CHECK(got.interval_min == 60u && got.max_files == 128u, "corrupt cfg defaults");
  CHECK(g_cfg_writes == 0u, "corrupt cfg not overwritten by init");
  fake_fs_reset();
  g_cfg_present = 1; g_cfg_len = 24u;
  memset(g_cfg, 0, 24u);
  g_cfg[0] = 'T'; g_cfg[1] = 'C'; g_cfg[2] = 'L'; g_cfg[3] = 'N';
  g_cfg[4] = 1u; /* version */
  g_cfg[8] = 7u; /* auto_enabled out of range */
  temp_clean_init();
  temp_clean_get_cfg(&got);
  CHECK(got.auto_enabled == 1u && got.interval_min == 60u, "bad value cfg defaults");
  /* A short read is rejected too. */
  fake_fs_reset();
  g_cfg_present = 1; g_cfg_len = 12u;
  memset(g_cfg, 0, sizeof(g_cfg));
  g_cfg[0] = 'T'; g_cfg[1] = 'C'; g_cfg[2] = 'L'; g_cfg[3] = 'N';
  temp_clean_init();
  temp_clean_get_cfg(&got);
  CHECK(got.interval_min == 60u && got.max_files == 128u, "short cfg defaults");

  /* 5. Full recursive cleanup of all three roots + protection + prune. */
  fake_fs_reset();
  g_now_ns = 5ULL * 1000000000ULL;
  temp_clean_init();
  (void)fake_add_under("/tmp", "a.tmp", 0, 100u);
  (void)fake_add_under("/tmp", "b.log", 0, 250u);
  (void)fake_add_under("/tmp", "empty", 1, 0u);
  (void)fake_add_under("/tmp", "sub", 1, 0u);
  (void)fake_add_under("/tmp/sub", "c.bin", 0, 1000u);
  (void)fake_add_under("/tmp/sub", "keepdir", 1, 0u);
  (void)fake_add_under("/tmp/sub/keepdir", "d.dat", 0, 300u);
  (void)fake_add_under("/temp", ".novus_nuc_out", 0, 50u);
  (void)fake_add_under("/temp", "sub2", 1, 0u);
  (void)fake_add_under("/temp/sub2", "x", 0, 70u);
  (void)fake_add_under("/temp/launch", "renamer", 0, 20u);
  (void)fake_add_under("/temp/novusd", "req.bin", 0, 30u);
  (void)fake_add_under("/Users/alice/.cache", "cache.bin", 0, 4096u);
  (void)fake_add_under("/Users/alice/.cache", "deep", 1, 0u);
  (void)fake_add_under("/Users/alice/.cache/deep", "z", 0, 512u);
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "run ok");
  temp_clean_status(&st);
  CHECK(st.last_trigger == TEMP_CLEAN_TRIGGER_MANUAL, "manual trigger recorded");
  CHECK(st.runs == 1u, "one run counted");
  CHECK(st.last_scanned == 8u, "8 files scanned");
  CHECK(st.last_deleted_files == 8u, "8 files deleted");
  CHECK(st.last_freed_bytes == 6378ULL, "freed bytes 6378");
  CHECK(st.total_freed_bytes == 6378ULL, "total freed 6378");
  CHECK(st.last_deleted_dirs == 5u, "5 emptied dirs pruned");
  CHECK(st.last_errors == 0u, "no errors");
  CHECK(st.last_skipped >= 2u, "protected slots counted as skipped");
  CHECK(st.last_limit_hit == 0u, "no cap hit");
  CHECK(st.last_run_uptime_sec == 5u && st.last_duration_ms == 0u,
        "uptime and duration recorded");
  CHECK(fake_ino("/tmp/a.tmp") == 0u && fake_ino("/tmp/b.log") == 0u,
        "root files removed");
  CHECK(fake_ino("/tmp/sub/c.bin") == 0u && fake_ino("/tmp/sub/keepdir/d.dat") == 0u,
        "nested files removed");
  CHECK(fake_ino("/tmp/sub") == 0u && fake_ino("/tmp/sub/keepdir") == 0u &&
        fake_ino("/tmp/empty") == 0u, "emptied tmp dirs removed");
  CHECK(fake_ino("/temp/.novus_nuc_out") == 0u && fake_ino("/temp/sub2") == 0u,
        "temp scratch removed");
  CHECK(fake_ino("/temp/launch") != 0u && fake_ino("/temp/launch/renamer") != 0u,
        "launch slot protected");
  CHECK(fake_ino("/temp/novusd") != 0u && fake_ino("/temp/novusd/req.bin") != 0u,
        "novusd slot protected");
  CHECK(fake_ino("/Users/alice/.cache/cache.bin") == 0u &&
        fake_ino("/Users/alice/.cache/deep") == 0u, "cache cleaned and pruned");
  CHECK(fake_ino("/Users/alice/.cache") != 0u && fake_ino("/tmp") != 0u &&
        fake_ino("/temp") != 0u, "root directories kept");

  /* 6. keep_slots=0 opts the slot directories into temp cleanup. */
  c = default_cfg();
  c.keep_slots = 0u;
  c.clean_tmp = 0u;
  c.clean_cache = 0u;
  c.remove_empty_dirs = 1u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply slots-off cfg");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "run slots-off");
  CHECK(fake_ino("/temp/launch/renamer") == 0u && fake_ino("/temp/novusd/req.bin") == 0u,
        "slot files removed when protection off");
  CHECK(fake_ino("/temp/launch") == 0u && fake_ino("/temp/novusd") == 0u,
        "empty slot dirs removed when protection off");

  /* 7. Category selection: cache-only leaves /tmp alone. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "keep.tmp", 0, 11u);
  (void)fake_add_under("/Users/alice/.cache", "drop.bin", 0, 22u);
  c = default_cfg();
  c.clean_tmp = 0u; c.clean_temp = 0u; c.clean_cache = 1u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply cache-only");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "cache-only run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 1u && st.last_freed_bytes == 22u, "cache only deleted");
  CHECK(fake_ino("/tmp/keep.tmp") != 0u, "tmp untouched when disabled");
  CHECK(fake_ino("/Users/alice/.cache/drop.bin") == 0u, "cache removed");

  /* 8. Missing root is normal, not an error. */
  fake_fs_reset();
  temp_clean_init();
  /* Remove /Users/alice/.cache from the fake tree. */
  {
    UINT32 cache_ino = fake_ino("/Users/alice/.cache");
    if (cache_ino) memset(&g_nodes[cache_ino], 0, sizeof(g_nodes[cache_ino]));
  }
  (void)fake_add_under("/tmp", "x", 0, 5u);
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "missing root run");
  temp_clean_status(&st);
  CHECK(st.last_errors == 0u && st.last_deleted_files == 1u,
        "missing cache root skipped quietly");

  /* 9. Non-recursive run deletes only root-level files and keeps subdirs. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "top.tmp", 0, 3u);
  (void)fake_add_under("/tmp", "sub", 1, 0u);
  (void)fake_add_under("/tmp/sub", "inner.tmp", 0, 4u);
  c = default_cfg();
  c.clean_tmp = 1u; c.clean_temp = 0u; c.clean_cache = 0u; c.recurse = 0u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply non-recursive");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "non-recursive run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 1u && st.last_deleted_dirs == 0u, "top file only");
  CHECK(fake_ino("/tmp/top.tmp") == 0u && fake_ino("/tmp/sub") != 0u &&
        fake_ino("/tmp/sub/inner.tmp") != 0u, "subdir untouched without recursion");

  /* 10. remove_empty_dirs=0 keeps already-empty subdirectories. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "empty", 1, 0u);
  c = default_cfg();
  c.clean_tmp = 1u; c.clean_temp = 0u; c.clean_cache = 0u;
  c.remove_empty_dirs = 0u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply keep-empty-dirs");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "keep-empty run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_dirs == 0u && fake_ino("/tmp/empty") != 0u,
        "empty dir kept when pruning off");

  /* 11. max_files cap: 2 files per run, next run continues. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "f1", 0, 10u);
  (void)fake_add_under("/tmp", "f2", 0, 20u);
  (void)fake_add_under("/tmp", "f3", 0, 30u);
  (void)fake_add_under("/tmp", "f4", 0, 40u);
  (void)fake_add_under("/tmp", "f5", 0, 50u);
  c = default_cfg();
  c.clean_tmp = 1u; c.clean_temp = 0u; c.clean_cache = 0u;
  c.recurse = 0u; c.remove_empty_dirs = 0u; c.max_files = 2u; c.max_bytes = 0u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply max_files=2");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "cap run 1");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 2u && st.last_freed_bytes == 30u &&
        st.last_limit_hit == 1u && st.last_scanned == 2u, "first cap stops after 2");
  CHECK(fake_ino("/tmp/f1") == 0u && fake_ino("/tmp/f2") == 0u &&
        fake_ino("/tmp/f3") != 0u, "first two files removed");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "cap run 2");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 2u && st.last_freed_bytes == 70u &&
        st.last_limit_hit == 1u, "second cap run picks f3,f4");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "cap run 3");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 1u && st.last_freed_bytes == 50u &&
        st.last_limit_hit == 0u && st.runs == 3u, "third run finishes f5 without cap hit");
  CHECK(st.total_freed_bytes == 150u, "cumulative freed across capped runs");

  /* 12. max_bytes budget: delete until budget is reached, stop early. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "big.bin", 0, 400u);
  (void)fake_add_under("/tmp", "mid.bin", 0, 300u);
  (void)fake_add_under("/tmp", "late.bin", 0, 500u);
  c = default_cfg();
  c.clean_tmp = 1u; c.clean_temp = 0u; c.clean_cache = 0u;
  c.recurse = 0u; c.remove_empty_dirs = 0u; c.max_files = 128u; c.max_bytes = 700u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply max_bytes=700");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "byte budget run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 2u && st.last_freed_bytes == 700u &&
        st.last_limit_hit == 1u, "budget reached after 700 bytes");
  CHECK(fake_ino("/tmp/big.bin") == 0u && fake_ino("/tmp/mid.bin") == 0u &&
        fake_ino("/tmp/late.bin") != 0u, "late file left for next run");

  /* 13. A single file larger than the remaining budget is skipped, smaller
   *     candidates later in the directory still fit. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "huge", 0, 900u);
  (void)fake_add_under("/tmp", "small", 0, 100u);
  c = default_cfg();
  c.clean_tmp = 1u; c.clean_temp = 0u; c.clean_cache = 0u;
  c.recurse = 0u; c.remove_empty_dirs = 0u; c.max_bytes = 500u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply budget skip");
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "skip run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 1u && st.last_freed_bytes == 100u &&
        st.last_skipped >= 1u, "huge skipped small removed");
  CHECK(fake_ino("/tmp/huge") != 0u && fake_ino("/tmp/small") == 0u, "huge retained");

  /* 14. Read-only volume refuses deletion and reports errors. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "ro.tmp", 0, 10u);
  g_fs.readonly = 1u;
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "readonly run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 0u && st.last_errors >= 1u, "readonly delete error");
  CHECK(fake_ino("/tmp/ro.tmp") != 0u, "readonly file kept");

  /* 15. Unlink failure counts an error, not a deletion. */
  fake_fs_reset();
  temp_clean_init();
  (void)fake_add_under("/tmp", "stuck.tmp", 0, 10u);
  g_unlink_fail = 1;
  CHECK(temp_clean_run(TEMP_CLEAN_TRIGGER_MANUAL) == TEMP_CLEAN_OK, "unlink-fail run");
  temp_clean_status(&st);
  CHECK(st.last_deleted_files == 0u && st.last_errors >= 1u, "unlink failure error");
  CHECK(fake_ino("/tmp/stuck.tmp") != 0u, "stuck file kept");

  /* 16. Boot trigger, boot flag and manual/boot trigger recording. */
  fake_fs_reset();
  temp_clean_init();
  CHECK(temp_clean_boot_wanted() == 1, "boot wanted with defaults");
  temp_clean_boot_work(NULL);
  temp_clean_status(&st);
  CHECK(st.last_trigger == TEMP_CLEAN_TRIGGER_BOOT && st.runs == 1u, "boot work ran");
  c = default_cfg();
  c.run_on_boot = 0u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply boot off");
  CHECK(temp_clean_boot_wanted() == 0, "boot not wanted when flag off");
  c.auto_enabled = 0u;
  c.run_on_boot = 1u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply auto off");
  CHECK(temp_clean_boot_wanted() == 0, "auto off overrides boot flag");

  /* 17. Periodic scheduling driven by temp_clean_poll(now_ns). */
  fake_fs_reset();
  g_now_ns = 100ULL * 1000000000ULL; /* 100 s */
  temp_clean_init();
  /* Default interval 60 min -> due at 100 s + 3600 s. */
  CHECK(temp_clean_poll(g_now_ns + 3599ULL * 1000000000ULL) == 0, "not due yet");
  CHECK(temp_clean_poll(g_now_ns + 3600ULL * 1000000000ULL) == 1, "periodic due");
  temp_clean_status(&st);
  CHECK(st.runs == 1u && st.last_trigger == TEMP_CLEAN_TRIGGER_PERIODIC,
        "periodic run recorded");
  CHECK(temp_clean_poll(g_now_ns + 3600ULL * 1000000000ULL) == 0,
        "due re-anchored after periodic run");
  CHECK(temp_clean_poll(g_now_ns + 7199ULL * 1000000000ULL) == 0, "next period not due");
  CHECK(temp_clean_poll(g_now_ns + 7200ULL * 1000000000ULL) == 1, "second period due");
  /* Changing interval re-anchors from the current clock. */
  g_now_ns = 10000ULL * 1000000000ULL;
  c = default_cfg();
  c.interval_min = 1u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply 1-minute interval");
  CHECK(temp_clean_poll(g_now_ns + 59ULL * 1000000000ULL) == 0, "1m not due at 59s");
  CHECK(temp_clean_poll(g_now_ns + 60ULL * 1000000000ULL) == 1, "1m due at 60s");
  /* interval 0 and auto off both disable periodic runs. */
  c.interval_min = 0u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply interval 0");
  CHECK(temp_clean_poll(g_now_ns + 100000ULL * 1000000000ULL) == 0, "interval 0 off");
  c = default_cfg();
  c.auto_enabled = 0u;
  c.interval_min = 1u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply auto off periodic");
  CHECK(temp_clean_poll(g_now_ns + 100000ULL * 1000000000ULL) == 0, "auto off periodic off");

  /* 18. reset_defaults persists and restores every default. */
  fake_fs_reset();
  temp_clean_init();
  c = default_cfg();
  c.auto_enabled = 0u; c.clean_cache = 0u; c.interval_min = 0u; c.max_files = 1u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "apply custom cfg");
  temp_clean_reset_defaults();
  temp_clean_get_cfg(&got);
  CHECK(got.auto_enabled == 1u && got.clean_cache == 1u &&
        got.interval_min == 60u && got.max_files == 128u, "reset restores defaults");
  CHECK(g_cfg_writes == 2u, "reset persisted defaults");
  temp_clean_status(&st);
  CHECK(st.version == 2u, "version bumped by reset");

  /* 19. NULL output guards and cfg write failure keep RAM policy. */
  temp_clean_get_cfg(NULL);
  temp_clean_status(NULL);
  fake_fs_reset();
  temp_clean_init();
  g_cfg_write_fail = 1;
  c = default_cfg();
  c.interval_min = 15u;
  CHECK(temp_clean_apply_cfg(&c) == TEMP_CLEAN_OK, "write failure still applies RAM");
  temp_clean_get_cfg(&got);
  CHECK(got.interval_min == 15u, "RAM policy updated on write failure");
  CHECK(g_cfg_present == 0, "failed write leaves no cfg");

  printf("temp-clean-selftest: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
