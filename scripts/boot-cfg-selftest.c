/* Host-side check for boot.cfg preferences and failed-boot diagnostics.
 *
 * The boot menu runs before the scheduler and before most of the kernel, so
 * its persistence rules are kept in a small standalone module:
 *   - first boot uses defaults (3 s timeout, desktop) and writes a running
 *     attempt marker;
 *   - a reboot while the marker is still running reports prev_failed with the
 *     last recorded boot stage and increments the consecutive failure count;
 *   - boot_cfg_mark_ok() clears the marker on the next boot;
 *   - timeout is clamped to 1..30 s and the default item remembers desktop or
 *     shell across simulated reboots;
 *   - corrupt or out-of-range files fall back to defaults;
 *   - live/non-persistent roots keep values in memory and never write files.
 *
 * Build/run: scripts/boot-cfg-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "boot_cfg.h"
#include "nvus_paths.h"
#include "vfs.h"

#define CFG_SIZE 12u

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
      strcmp(path, NVUS_BOOT_CFG_FILE) != 0) {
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
      strcmp(path, NVUS_BOOT_CFG_FILE) != 0) {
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

int main(void) {
  UINT8 stage;

  /* First boot without boot.cfg: defaults, running marker written. */
  reset_medium(0, 1);
  boot_cfg_init();
  CHECK(boot_cfg_timeout_sec() == BOOT_CFG_TIMEOUT_DEFAULT);
  CHECK(boot_cfg_default_choice() == BOOT_CFG_CHOICE_DESKTOP);
  CHECK(boot_cfg_prev_failed() == 0);
  CHECK(boot_cfg_fail_count() == 0);
  CHECK(g_present == 1);
  CHECK(g_file_len == CFG_SIZE);
  CHECK(g_writes == 1u);

  /* Fail during desktop init: next boot detects stage and failure count. */
  boot_cfg_set_stage(BOOT_STAGE_DISPLAY);
  boot_cfg_init();
  CHECK(boot_cfg_prev_failed() == 1);
  CHECK(boot_cfg_prev_stage() == BOOT_STAGE_DISPLAY);
  CHECK(boot_cfg_fail_count() == 1);
  CHECK(boot_cfg_default_choice() == BOOT_CFG_CHOICE_DESKTOP);

  /* Fail again later: count increases and latest stage wins. */
  boot_cfg_set_stage(BOOT_STAGE_FIRST_FRAME);
  boot_cfg_init();
  CHECK(boot_cfg_prev_failed() == 1);
  CHECK(boot_cfg_prev_stage() == BOOT_STAGE_FIRST_FRAME);
  CHECK(boot_cfg_fail_count() == 2);

  /* Successful boot clears the marker; following boot is clean. */
  boot_cfg_mark_ok(BOOT_STAGE_FIRST_FRAME);
  boot_cfg_init();
  CHECK(boot_cfg_prev_failed() == 0);
  CHECK(boot_cfg_fail_count() == 0);
  CHECK(boot_cfg_prev_stage() == BOOT_STAGE_NONE);

  /* Timeout clamping and persistence across reboot. */
  CHECK(boot_cfg_set_timeout_sec(0) == BOOT_CFG_TIMEOUT_MIN);
  CHECK(boot_cfg_set_timeout_sec(7) == 7);
  CHECK(boot_cfg_set_timeout_sec(200) == BOOT_CFG_TIMEOUT_MAX);
  CHECK(boot_cfg_set_timeout_sec(5) == 5);
  CHECK(boot_cfg_set_default_choice(BOOT_CFG_CHOICE_SHELL) ==
        BOOT_CFG_CHOICE_SHELL);
  boot_cfg_mark_ok(BOOT_STAGE_SHELL);
  boot_cfg_init();
  CHECK(boot_cfg_timeout_sec() == 5);
  CHECK(boot_cfg_default_choice() == BOOT_CFG_CHOICE_SHELL);
  CHECK(boot_cfg_prev_failed() == 0);

  /* Non-one choice normalises to desktop. */
  CHECK(boot_cfg_set_default_choice(9) == BOOT_CFG_CHOICE_DESKTOP);
  CHECK(boot_cfg_set_default_choice(0) == BOOT_CFG_CHOICE_DESKTOP);

  /* Corrupt magic falls back to defaults and rewrites a valid marker. */
  reset_medium(1, 1);
  memset(g_file, 0xA5, CFG_SIZE);
  g_file_len = CFG_SIZE;
  boot_cfg_init();
  CHECK(boot_cfg_timeout_sec() == BOOT_CFG_TIMEOUT_DEFAULT);
  CHECK(boot_cfg_default_choice() == BOOT_CFG_CHOICE_DESKTOP);
  CHECK(boot_cfg_prev_failed() == 0);
  CHECK(g_writes == 1u);
  CHECK(g_file[0] == 0x42u && g_file[1] == 0x43u &&
        g_file[2] == 0x46u && g_file[3] == 0x47u);

  /* A structurally valid file with an out-of-range timeout is rejected. */
  g_file[6] = 0u;
  g_file[8] = 2u; /* running */
  boot_cfg_init();
  CHECK(boot_cfg_timeout_sec() == BOOT_CFG_TIMEOUT_DEFAULT);
  CHECK(boot_cfg_prev_failed() == 0);

  /* Write failure must not break boot or lose in-memory state. */
  reset_medium(0, 1);
  g_write_fail = 1;
  boot_cfg_init();
  CHECK(boot_cfg_set_timeout_sec(9) == 9);
  CHECK(boot_cfg_set_default_choice(BOOT_CFG_CHOICE_SHELL) ==
        BOOT_CFG_CHOICE_SHELL);
  CHECK(boot_cfg_timeout_sec() == 9);
  CHECK(boot_cfg_default_choice() == BOOT_CFG_CHOICE_SHELL);

  /* Live root: values work in memory, no persistence writes, no failure
   * history across a fresh init. */
  reset_medium(0, 0);
  boot_cfg_init();
  CHECK(g_writes == 0u);
  CHECK(boot_cfg_set_timeout_sec(11) == 11);
  CHECK(boot_cfg_set_default_choice(BOOT_CFG_CHOICE_SHELL) ==
        BOOT_CFG_CHOICE_SHELL);
  CHECK(g_writes == 0u);
  boot_cfg_set_stage(BOOT_STAGE_DISPLAY);
  boot_cfg_init();
  CHECK(boot_cfg_prev_failed() == 0);
  CHECK(boot_cfg_timeout_sec() == BOOT_CFG_TIMEOUT_DEFAULT);
  CHECK(boot_cfg_default_choice() == BOOT_CFG_CHOICE_DESKTOP);

  /* Every persisted stage has a distinct, non-empty human-readable name. */
  for (stage = BOOT_STAGE_NONE; stage <= BOOT_STAGE_MAX; stage++) {
    const char *name = boot_cfg_stage_name(stage);
    UINT8 other;
    CHECK(name != NULL);
    CHECK(name != NULL && name[0] != '\0');
    for (other = 0u; other < stage; other++) {
      CHECK(strcmp(name, boot_cfg_stage_name(other)) != 0);
    }
  }

  if (failures != 0u) {
    fprintf(stderr, "boot-cfg-selftest: %u/%u checks failed\n",
            failures, checks);
    return 1;
  }
  printf("boot-cfg-selftest: %u checks passed\n", checks);
  return 0;
}
