/* Host-side check for the central animation scheduler and anim.cfg storage.
 *
 * Covers:
 *   - STANDARD defaults, tier presets (OFF/LOW/STANDARD/FULL) and scaled
 *     durations/ticks for window, transition and widget categories;
 *   - fixed 16-job table: start/restart/progress/complete/cancel/clear,
 *     table-full drop, stats (started/completed/cancelled/skipped/dropped/
 *     max_active) and deterministic 100 Hz tick clock;
 *   - per-category toggles, OFF master override, invalid argument handling;
 *   - category-off cancels only that category's live jobs;
 *   - nd_anim_apply_cfg validation and reset;
 *   - 16-byte ACFG file round trip, corrupt/truncated fallback, write
 *     failure, live non-persistent root and reset persistence.
 *
 * Build/run: scripts/anim-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "nd_anim.h"
#include "nd_anim_cfg.h"
#include "nvus_paths.h"
#include "vfs.h"

static vfs_fs_t g_fake_fs;
static UINT8    g_file[256];
static UINT32   g_file_len;
static int      g_present;
static int      g_persistent = 1;
static int      g_write_fail;
static UINT32   g_writes;
static UINT32   checks;
static UINT32   failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
void kputs_hex(UINT64 v) { (void)v; }

vfs_fs_t *vfs_root(void) { return &g_fake_fs; }
int vfs_root_persistent(void) { return g_persistent; }

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_ANIM_CFG_FILE) != 0) {
    return -1;
  }
  if (!g_present || len != g_file_len || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_ANIM_CFG_FILE) != 0) {
    return -1;
  }
  if (g_write_fail || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(g_file, buf, len);
  g_file_len = len;
  g_present = 1;
  g_writes++;
  return 0;
}

static void reset_medium(int present, int persistent) {
  memset(&g_fake_fs, 0, sizeof(g_fake_fs));
  memset(g_file, 0, sizeof(g_file));
  g_file_len = 0;
  g_present = present;
  g_persistent = persistent;
  g_write_fail = 0;
  g_writes = 0;
}

static void test_core(void) {
  const nd_anim_cfg_t *c;
  const nd_anim_stats_t *st;
  UINT32 v0;
  UINT32 i;

  nd_anim_init();
  c = nd_anim_cfg();
  st = nd_anim_stats();
  CHECK(c->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(c->window == 1 && c->transition == 1 && c->widget == 1);
  CHECK(c->duration_pct == 100);
  CHECK(nd_anim_version() == 1);
  CHECK(nd_anim_now() == 0);
  CHECK(nd_anim_active() == 0);
  CHECK(nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(nd_anim_enabled(ND_ANIM_CAT_WIDGET));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_COUNT));
  CHECK(!nd_anim_enabled(9));
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WINDOW, 120) == 120);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WINDOW, 120) == 12);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_TRANSITION, 160) == 16);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WIDGET, 80) == 8);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WIDGET, 30) == 3);
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WINDOW, 0) == 0);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WINDOW, 1) == 1);
  CHECK(nd_anim_duration_ms(9, 100) == 0);
  CHECK(nd_anim_ticks(9, 100) == 0);

  /* Argument checks: bad ids and categories never create jobs. */
  CHECK(nd_anim_start(0, ND_ANIM_CAT_WINDOW, 120) == 0);
  CHECK(nd_anim_start(0x1001, 9, 120) == 0);
  CHECK(nd_anim_active() == 0);
  CHECK(st->started == 0 && st->skipped == 0);

  /* Zero duration is refused and counted as skipped. */
  CHECK(nd_anim_start(0x1001, ND_ANIM_CAT_WINDOW, 0) == 0);
  CHECK(st->skipped == 1);
  CHECK(nd_anim_active() == 0);

  /* A scheduled job starts at progress 0 and advances one tick at a time. */
  CHECK(nd_anim_start(0x1001, ND_ANIM_CAT_WINDOW, 120) == 1);
  CHECK(st->started == 1);
  CHECK(st->max_active == 1);
  CHECK(nd_anim_active() == 1);
  CHECK(nd_anim_progress(0x1001) == 0);
  CHECK(nd_anim_tick() == 1);
  CHECK(nd_anim_now() == 1);
  CHECK(nd_anim_progress(0x1001) == 83);
  for (i = 0; i < 5; i++) {
    CHECK(nd_anim_tick() == 1);
  }
  CHECK(nd_anim_now() == 6);
  CHECK(nd_anim_progress(0x1001) == 500);
  for (i = 0; i < 5; i++) {
    CHECK(nd_anim_tick() == 1);
  }
  CHECK(nd_anim_now() == 11);
  CHECK(nd_anim_progress(0x1001) == 916);
  CHECK(nd_anim_tick() == 0);
  CHECK(nd_anim_now() == 12);
  CHECK(nd_anim_active() == 0);
  CHECK(nd_anim_progress(0x1001) == 1000);
  CHECK(st->completed == 1);
  CHECK(st->started == 1);

  /* Unknown ids read as finished and cannot be cancelled. */
  CHECK(nd_anim_progress(0xDEAD) == 1000);
  CHECK(nd_anim_cancel(0xDEAD) == 0);

  /* Restarting a live id moves its start stamp without consuming a slot. */
  CHECK(nd_anim_start(0x1002, ND_ANIM_CAT_WINDOW, 120) == 1);
  CHECK(nd_anim_tick() == 1);
  CHECK(nd_anim_progress(0x1002) == 83);
  CHECK(nd_anim_start(0x1002, ND_ANIM_CAT_TRANSITION, 160) == 1);
  CHECK(nd_anim_active() == 1);
  CHECK(nd_anim_progress(0x1002) == 0);
  CHECK(st->started == 3);
  CHECK(nd_anim_cancel(0x1002) == 1);
  CHECK(nd_anim_cancel(0x1002) == 0);
  CHECK(st->cancelled == 1);
  CHECK(nd_anim_active() == 0);
  CHECK(nd_anim_progress(0x1002) == 1000);

  /* Clear retires every live job and reports how many it removed. */
  CHECK(nd_anim_start(0x1101, ND_ANIM_CAT_WINDOW, 120) == 1);
  CHECK(nd_anim_start(0x1102, ND_ANIM_CAT_TRANSITION, 160) == 1);
  CHECK(nd_anim_start(0x1103, ND_ANIM_CAT_WIDGET, 80) == 1);
  CHECK(nd_anim_active() == 3);
  CHECK(nd_anim_clear() == 3);
  CHECK(nd_anim_active() == 0);
  CHECK(nd_anim_clear() == 0);
  CHECK(st->cancelled == 4);

  /* Fixed 16-slot table: the 17th job is dropped and the caller snaps. */
  CHECK(nd_anim_start(0x2000, ND_ANIM_CAT_WINDOW, 120) == 1);
  for (i = 1; i < ND_ANIM_MAX_JOBS; i++) {
    CHECK(nd_anim_start(0x2000 + i, ND_ANIM_CAT_WINDOW, 120) == 1);
  }
  CHECK(nd_anim_active() == ND_ANIM_MAX_JOBS);
  CHECK(st->max_active == ND_ANIM_MAX_JOBS);
  CHECK(nd_anim_start(0x2FFF, ND_ANIM_CAT_WINDOW, 120) == 0);
  CHECK(st->dropped == 1);
  CHECK(nd_anim_active() == ND_ANIM_MAX_JOBS);
  /* Restarting an existing id still works at capacity. */
  CHECK(nd_anim_start(0x2000, ND_ANIM_CAT_TRANSITION, 160) == 1);
  CHECK(st->dropped == 1);
  CHECK(nd_anim_cancel(0x2001) == 1);
  CHECK(nd_anim_start(0x2FFF, ND_ANIM_CAT_WINDOW, 120) == 1);
  CHECK(nd_anim_active() == ND_ANIM_MAX_JOBS);
  CHECK(nd_anim_clear() == ND_ANIM_MAX_JOBS);
  CHECK(nd_anim_tick() == 0);

  /* Tier presets. */
  v0 = nd_anim_version();
  CHECK(nd_anim_set_level(ND_ANIM_LEVEL_STANDARD) == 0);
  CHECK(nd_anim_version() == v0);
  CHECK(nd_anim_set_level(9) == -1);
  CHECK(nd_anim_version() == v0);
  CHECK(nd_anim_set_level(ND_ANIM_LEVEL_LOW) == 1);
  CHECK(c->level == ND_ANIM_LEVEL_LOW);
  CHECK(c->window == 1 && c->transition == 0 && c->widget == 0);
  CHECK(c->duration_pct == 50);
  CHECK(nd_anim_version() == v0 + 1);
  CHECK(nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WIDGET));
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WINDOW, 120) == 60);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WINDOW, 120) == 6);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_TRANSITION, 160) == 0);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WIDGET, 80) == 0);

  /* Disabled category refuses a job and counts it as skipped. */
  v0 = st->skipped;
  CHECK(nd_anim_start(0x3001, ND_ANIM_CAT_TRANSITION, 160) == 0);
  CHECK(st->skipped == v0 + 1);
  CHECK(nd_anim_active() == 0);
  /* LOW window fade runs at half duration. */
  CHECK(nd_anim_start(0x3002, ND_ANIM_CAT_WINDOW, 120) == 1);
  CHECK(nd_anim_tick() == 1);
  CHECK(nd_anim_progress(0x3002) == 166);
  /* Changing tier retires live jobs so callers finish immediately. */
  v0 = st->cancelled;
  CHECK(nd_anim_set_level(ND_ANIM_LEVEL_FULL) == 1);
  CHECK(st->cancelled == v0 + 1);
  CHECK(nd_anim_active() == 0);
  CHECK(nd_anim_progress(0x3002) == 1000);
  CHECK(c->level == ND_ANIM_LEVEL_FULL);
  CHECK(c->window == 1 && c->transition == 1 && c->widget == 1);
  CHECK(c->duration_pct == 130);
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WINDOW, 120) == 156);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WINDOW, 120) == 16);
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_TRANSITION, 160) == 208);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_TRANSITION, 160) == 21);
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WIDGET, 80) == 104);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WIDGET, 80) == 11);
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WIDGET, 30) == 39);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WIDGET, 30) == 4);
  CHECK(nd_anim_set_level(ND_ANIM_LEVEL_FULL) == 0);

  /* Per-category switches at a non-OFF tier. */
  CHECK(nd_anim_set_level(ND_ANIM_LEVEL_STANDARD) == 1);
  CHECK(nd_anim_start(0x4001, ND_ANIM_CAT_WINDOW, 120) == 1);
  CHECK(nd_anim_start(0x4002, ND_ANIM_CAT_TRANSITION, 160) == 1);
  CHECK(nd_anim_start(0x4003, ND_ANIM_CAT_WIDGET, 80) == 1);
  v0 = st->cancelled;
  CHECK(nd_anim_set_enabled(ND_ANIM_CAT_WINDOW, 0) == 1);
  CHECK(c->window == 0 && c->transition == 1 && c->widget == 1);
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(st->cancelled == v0 + 1);
  CHECK(nd_anim_progress(0x4001) == 1000);
  CHECK(nd_anim_active() == 2);
  CHECK(nd_anim_progress(0x4002) < 1000);
  CHECK(nd_anim_set_enabled(ND_ANIM_CAT_WINDOW, 0) == 0);
  CHECK(nd_anim_set_enabled(ND_ANIM_CAT_WINDOW, 1) == 1);
  CHECK(c->window == 1);
  CHECK(nd_anim_set_enabled(9, 1) == -1);
  CHECK(nd_anim_clear() == 2);

  /* OFF is the master kill switch. */
  CHECK(nd_anim_start(0x5001, ND_ANIM_CAT_WINDOW, 120) == 1);
  v0 = st->cancelled;
  CHECK(nd_anim_set_level(ND_ANIM_LEVEL_OFF) == 1);
  CHECK(st->cancelled == v0 + 1);
  CHECK(c->level == ND_ANIM_LEVEL_OFF);
  CHECK(c->window == 0 && c->transition == 0 && c->widget == 0);
  CHECK(c->duration_pct == 0);
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WIDGET));
  CHECK(nd_anim_duration_ms(ND_ANIM_CAT_WINDOW, 120) == 0);
  CHECK(nd_anim_ticks(ND_ANIM_CAT_WINDOW, 120) == 0);
  CHECK(nd_anim_set_enabled(ND_ANIM_CAT_WINDOW, 1) == 0);
  CHECK(c->window == 0);
  v0 = st->skipped;
  CHECK(nd_anim_start(0x5002, ND_ANIM_CAT_WINDOW, 120) == 0);
  CHECK(st->skipped == v0 + 1);
  CHECK(nd_anim_active() == 0);

  /* Reset brings back STANDARD; a second reset is a no-op. */
  v0 = nd_anim_version();
  CHECK(nd_anim_reset() == 1);
  CHECK(nd_anim_version() == v0 + 1);
  CHECK(c->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(c->window == 1 && c->transition == 1 && c->widget == 1);
  CHECK(c->duration_pct == 100);
  CHECK(nd_anim_reset() == 0);

  /* apply_cfg validation. */
  {
    nd_anim_cfg_t x;

    CHECK(nd_anim_apply_cfg(NULL) == 0);
    memset(&x, 0, sizeof(x));
    x.level = 4;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.level = ND_ANIM_LEVEL_STANDARD;
    x.duration_pct = 100;
    x.window = 2;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.window = 1;
    x.transition = 1;
    x.widget = 1;
    x.duration_pct = 0;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.duration_pct = 24;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.duration_pct = 201;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.duration_pct = 150;
    x.window = 0;
    x.widget = 0;
    CHECK(nd_anim_apply_cfg(&x) == 1);
    CHECK(c->level == ND_ANIM_LEVEL_STANDARD);
    CHECK(c->window == 0 && c->transition == 1 && c->widget == 0);
    CHECK(c->duration_pct == 150);
    CHECK(nd_anim_duration_ms(ND_ANIM_CAT_TRANSITION, 160) == 240);
    CHECK(nd_anim_ticks(ND_ANIM_CAT_TRANSITION, 160) == 24);
    CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
    /* OFF is valid only with all switches and duration at zero. */
    memset(&x, 0, sizeof(x));
    x.level = ND_ANIM_LEVEL_OFF;
    x.window = 1;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.window = 0;
    x.duration_pct = 10;
    CHECK(nd_anim_apply_cfg(&x) == 0);
    x.duration_pct = 0;
    CHECK(nd_anim_apply_cfg(&x) == 1);
    CHECK(c->level == ND_ANIM_LEVEL_OFF && c->duration_pct == 0);
    CHECK(nd_anim_reset() == 1);
  }

  /* Ease-out cubic endpoints and midpoint. */
  CHECK(nd_anim_ease_out(0) == 0);
  CHECK(nd_anim_ease_out(1000) == 1000);
  CHECK(nd_anim_ease_out(2000) == 1000);
  CHECK(nd_anim_ease_out(500) == 875);
  CHECK(nd_anim_ease_out(250) == 579);
  CHECK(nd_anim_ease_out(750) == 985);
  CHECK(nd_anim_ease_out(100) < nd_anim_ease_out(200));
  CHECK(nd_anim_ease_out(800) < nd_anim_ease_out(900));
}

static void test_cfg(void) {
  UINT8 before[ANIM_CFG_BYTES];
  UINT32 w0;
  nd_anim_cfg_t x;

  /* Missing file: defaults and no write on init. */
  reset_medium(0, 1);
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(nd_anim_cfg()->window == 1 && nd_anim_cfg()->transition == 1 &&
        nd_anim_cfg()->widget == 1);
  CHECK(nd_anim_cfg()->duration_pct == 100);
  CHECK(g_writes == 0);
  CHECK(g_file_len == 0);

  /* Save FULL and inspect the exact 16-byte layout. */
  CHECK(anim_cfg_set_level(ND_ANIM_LEVEL_FULL) == 1);
  CHECK(g_writes == 1);
  CHECK(g_file_len == ANIM_CFG_BYTES);
  CHECK(g_file[0] == 'A' && g_file[1] == 'C' && g_file[2] == 'F' &&
        g_file[3] == 'G');
  CHECK(g_file[4] == 1 && g_file[5] == 0);
  CHECK(g_file[6] == ND_ANIM_LEVEL_FULL);
  CHECK(g_file[7] == 1 && g_file[8] == 1 && g_file[9] == 1);
  CHECK(g_file[10] == 130);
  CHECK(g_file[11] == 0 && g_file[12] == 0 && g_file[15] == 0);
  CHECK(anim_cfg_set_level(ND_ANIM_LEVEL_FULL) == 0);
  CHECK(g_writes == 1);
  CHECK(anim_cfg_set_level(9) == -1);
  CHECK(g_writes == 1);

  /* Category change persists; invalid category does not. */
  CHECK(anim_cfg_set_enabled(ND_ANIM_CAT_WINDOW, 0) == 1);
  CHECK(g_writes == 2);
  CHECK(g_file[7] == 0 && g_file[8] == 1 && g_file[9] == 1);
  CHECK(anim_cfg_set_enabled(ND_ANIM_CAT_WINDOW, 0) == 0);
  CHECK(g_writes == 2);
  CHECK(anim_cfg_set_enabled(9, 1) == -1);
  CHECK(g_writes == 2);

  /* Reload from disk restores level and overrides. */
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_FULL);
  CHECK(nd_anim_cfg()->window == 0);
  CHECK(nd_anim_cfg()->transition == 1);
  CHECK(nd_anim_cfg()->widget == 1);
  CHECK(nd_anim_cfg()->duration_pct == 130);
  CHECK(nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(nd_anim_active() == 0);
  CHECK(nd_anim_stats()->started == 0);

  /* Reset writes STANDARD back, second reset is a no-op. */
  w0 = g_writes;
  CHECK(anim_cfg_reset() == 1);
  CHECK(g_writes == w0 + 1);
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(nd_anim_cfg()->window == 1);
  CHECK(nd_anim_cfg()->duration_pct == 100);
  CHECK(anim_cfg_reset() == 0);
  CHECK(g_writes == w0 + 1);
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(nd_anim_cfg()->window == 1 && nd_anim_cfg()->transition == 1 &&
        nd_anim_cfg()->widget == 1);

  /* OFF persists as 0/0/0/0 pct and reloads as OFF. */
  CHECK(anim_cfg_set_level(ND_ANIM_LEVEL_OFF) == 1);
  CHECK(g_file[6] == ND_ANIM_LEVEL_OFF && g_file[10] == 0);
  CHECK(g_file[7] == 0 && g_file[8] == 0 && g_file[9] == 0);
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_OFF);
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(anim_cfg_set_enabled(ND_ANIM_CAT_WINDOW, 1) == 0);
  CHECK(anim_cfg_reset() == 1);

  /* Write failure keeps the in-memory change and reports failure. */
  reset_medium(0, 1);
  anim_cfg_init();
  g_write_fail = 1;
  CHECK(anim_cfg_set_level(ND_ANIM_LEVEL_LOW) == 1);
  CHECK(g_writes == 0);
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_LOW);
  CHECK(anim_cfg_save() == -1);
  g_write_fail = 0;
  CHECK(anim_cfg_save() == 0);
  CHECK(g_writes == 1);

  /* Live root: RAM only, no reads or writes. */
  reset_medium(0, 0);
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(anim_cfg_set_level(ND_ANIM_LEVEL_LOW) == 1);
  CHECK(anim_cfg_set_enabled(ND_ANIM_CAT_WINDOW, 0) == 1);
  CHECK(g_writes == 0);
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_LOW);
  CHECK(nd_anim_cfg()->window == 0);
  CHECK(anim_cfg_save() == 0);
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(nd_anim_cfg()->window == 1);

  /* Corrupt, out-of-range and truncated files fall back to STANDARD. */
  reset_medium(0, 1);
  anim_cfg_init();
  CHECK(anim_cfg_set_level(ND_ANIM_LEVEL_FULL) == 1);
  CHECK(anim_cfg_set_enabled(ND_ANIM_CAT_WINDOW, 0) == 1);
  memcpy(before, g_file, ANIM_CFG_BYTES);

  g_file[0] = 'X';
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(nd_anim_cfg()->window == 1);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[4] = 2;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[6] = 9;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[7] = 2;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[8] = 2;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[9] = 2;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[10] = 0;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[10] = 24;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  g_file[10] = 201;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  /* OFF on disk with a non-zero duration is rejected. */
  g_file[6] = ND_ANIM_LEVEL_OFF;
  g_file[7] = 0;
  g_file[8] = 0;
  g_file[9] = 0;
  g_file[10] = 10;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  memcpy(g_file, before, ANIM_CFG_BYTES);

  /* Truncated file is rejected. */
  g_file_len = ANIM_CFG_BYTES - 1;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);
  CHECK(nd_anim_cfg()->window == 1);

  /* Restore a valid file: FULL + window off loads again. */
  g_file_len = ANIM_CFG_BYTES;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_FULL);
  CHECK(nd_anim_cfg()->window == 0);
  CHECK(nd_anim_cfg()->transition == 1);
  CHECK(nd_anim_cfg()->widget == 1);
  CHECK(nd_anim_cfg()->duration_pct == 130);

  /* Valid OFF file with zeroed flags/duration is accepted. */
  memcpy(g_file, before, ANIM_CFG_BYTES);
  g_file[6] = ND_ANIM_LEVEL_OFF;
  g_file[7] = 0;
  g_file[8] = 0;
  g_file[9] = 0;
  g_file[10] = 0;
  anim_cfg_init();
  CHECK(nd_anim_cfg()->level == ND_ANIM_LEVEL_OFF);
  CHECK(nd_anim_cfg()->duration_pct == 0);
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WIDGET));

  /* apply_cfg path through the helper rejects inconsistent custom data. */
  memset(&x, 0, sizeof(x));
  x.level = ND_ANIM_LEVEL_STANDARD;
  x.transition = 1;
  x.duration_pct = 100;
  CHECK(nd_anim_apply_cfg(&x) == 1);
  CHECK(nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  CHECK(!nd_anim_enabled(ND_ANIM_CAT_WIDGET));
}

int main(void) {
  test_core();
  test_cfg();
  if (failures != 0) {
    fprintf(stderr, "anim-selftest: %u/%u checks failed\n",
            (unsigned)failures, (unsigned)checks);
    return 1;
  }
  printf("anim-selftest: %u checks passed\n", (unsigned)checks);
  return 0;
}
