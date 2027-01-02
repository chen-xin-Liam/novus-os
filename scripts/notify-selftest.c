/* Host-side check for the notification center core and notify.cfg persistence.
 *
 * Covers:
 *   - per-app permission table (allow / silent / deny) and argument checks;
 *   - post -> history + popup rules, popup cap and expiry;
 *   - unread accounting, mark one / mark all / clear;
 *   - ring buffer wrap at 32 entries and UTF-8-safe truncation;
 *   - persisted 20-byte NCFG file: round trip, corrupt/truncated fallback,
 *     write failure, live non-persistent root and reset.
 *
 * Build/run: scripts/notify-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "nd_notify.h"
#include "notify_cfg.h"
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
      strcmp(path, NVUS_NOTIFY_CFG_FILE) != 0) {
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
      strcmp(path, NVUS_NOTIFY_CFG_FILE) != 0) {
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
  const nd_notify_t *h;
  const nd_notify_popup_t *p;
  char out[8];
  char big[128];
  UINT32 i;
  UINT32 v0;

  nd_notify_init();
  CHECK(nd_notify_app_count() == ND_NOTIFY_APP_COUNT);
  CHECK(strcmp(nd_notify_app_key(3), "settings") == 0);
  CHECK(strcmp(nd_notify_app_zh(3), "设置") == 0);
  CHECK(strcmp(nd_notify_app_en(9), "Security") == 0);
  CHECK(strcmp(nd_notify_app_key(99), "") == 0);
  for (i = 0; i < ND_NOTIFY_APP_COUNT; i++) {
    CHECK(nd_notify_perm(i) == ND_NOTIFY_PERM_ALLOW);
  }

  /* Invalid arguments. */
  CHECK(nd_notify_set_perm(ND_NOTIFY_APP_COUNT, 0) == -1);
  CHECK(nd_notify_set_perm(0, ND_NOTIFY_PERM_DENY + 1) == -1);
  CHECK(nd_notify_post(ND_NOTIFY_APP_COUNT, "t", "b", 0, 0) == ND_NOTIFY_EINVAL);
  CHECK(nd_notify_post(0, "", "", 0, 0) == ND_NOTIFY_EINVAL);
  CHECK(nd_notify_post(0, NULL, NULL, 0, 0) == ND_NOTIFY_EINVAL);
  CHECK(nd_notify_set_perm(0, ND_NOTIFY_PERM_ALLOW) == 0);

  /* Allow: history + popup. */
  v0 = nd_notify_version();
  CHECK(nd_notify_post(3, "测试标题", "测试正文", 9 * 60 + 5, 1000) == ND_NOTIFY_OK);
  CHECK(nd_notify_version() != v0);
  CHECK(nd_notify_history_count() == 1);
  CHECK(nd_notify_unread() == 1);
  CHECK(nd_notify_unread_for_app(3) == 1);
  CHECK(nd_notify_unread_for_app(0) == 0);
  CHECK(nd_notify_popup_count() == 1);
  h = nd_notify_history_get(0);
  CHECK(h != NULL);
  if (h != NULL) {
    CHECK(h->id == 1);
    CHECK(h->app == 3);
    CHECK(h->read == 0);
    CHECK(h->time_hm == 9 * 60 + 5);
    CHECK(strcmp(h->title, "测试标题") == 0);
    CHECK(strcmp(h->body, "测试正文") == 0);
    CHECK(nd_notify_mark_read(h->id) == 1);
    CHECK(nd_notify_mark_read(h->id) == 0);
  }
  CHECK(nd_notify_unread() == 0);
  CHECK(nd_notify_mark_all_read() == 0);
  p = nd_notify_popup_at(0);
  CHECK(p != NULL);
  if (p != NULL) {
    CHECK(p->id == 1);
    CHECK(p->app == 3);
    CHECK(p->expire_tick == 1000u + ND_NOTIFY_POPUP_TICKS);
    CHECK(strcmp(p->title, "测试标题") == 0);
  }
  CHECK(nd_notify_popup_at(1) == NULL);
  nd_notify_format_time(9 * 60 + 5, out);
  CHECK(strcmp(out, "09:05") == 0);
  nd_notify_format_time(0xFFFF, out);
  CHECK(strcmp(out, "--:--") == 0);
  nd_notify_format_time(24 * 60, out);
  CHECK(strcmp(out, "--:--") == 0);

  /* Mark all read across two unread entries. */
  CHECK(nd_notify_post(1, "a", "b", 60, 1000) == ND_NOTIFY_OK);
  CHECK(nd_notify_post(2, "c", "d", 60, 1000) == ND_NOTIFY_OK);
  CHECK(nd_notify_unread() == 2);
  CHECK(nd_notify_mark_all_read() == 1);
  CHECK(nd_notify_unread() == 0);
  CHECK(nd_notify_mark_all_read() == 0);

  /* Silent: history only. */
  CHECK(nd_notify_set_perm(3, ND_NOTIFY_PERM_SILENT) == 1);
  CHECK(nd_notify_post(3, "silent", "body", 60, 1000) == ND_NOTIFY_SILENT);
  CHECK(nd_notify_history_count() == 4);
  CHECK(nd_notify_popup_count() == 3);
  CHECK(nd_notify_unread() == 1);
  /* Deny: dropped completely. */
  CHECK(nd_notify_set_perm(3, ND_NOTIFY_PERM_DENY) == 1);
  CHECK(nd_notify_post(3, "denied", "body", 60, 1000) == ND_NOTIFY_DENIED);
  CHECK(nd_notify_history_count() == 4);
  CHECK(nd_notify_popup_count() == 3);
  CHECK(nd_notify_unread() == 1);
  CHECK(nd_notify_perm_reset() == 1);
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);
  CHECK(nd_notify_perm_reset() == 0);

  /* Popup dismiss / clear. */
  nd_notify_popup_dismiss();
  CHECK(nd_notify_popup_count() == 2);
  nd_notify_popup_clear();
  CHECK(nd_notify_popup_count() == 0);
  nd_notify_popup_dismiss();

  /* Clear history also drops popups. */
  CHECK(nd_notify_post(0, "x", "y", 60, 2000) == ND_NOTIFY_OK);
  CHECK(nd_notify_history_count() == 5);
  CHECK(nd_notify_popup_count() == 1);
  nd_notify_clear_history();
  CHECK(nd_notify_history_count() == 0);
  CHECK(nd_notify_popup_count() == 0);
  CHECK(nd_notify_unread() == 0);
  CHECK(nd_notify_history_get(0) == NULL);

  /* Popup expiry: expires exactly at expire_tick. */
  CHECK(nd_notify_post(0, "exp", "x", 60, 3000) == ND_NOTIFY_OK);
  CHECK(nd_notify_popup_count() == 1);
  nd_notify_tick(3000u + ND_NOTIFY_POPUP_TICKS - 1u);
  CHECK(nd_notify_popup_count() == 1);
  nd_notify_tick(3000u + ND_NOTIFY_POPUP_TICKS);
  CHECK(nd_notify_popup_count() == 0);
  nd_notify_tick(999999u);
  CHECK(nd_notify_popup_count() == 0);

  /* Popup queue caps at 4, dropping the oldest, newest visible. */
  nd_notify_init();
  for (i = 1; i <= 5; i++) {
    memset(big, 0, sizeof(big));
    sprintf(big, "popup-%u", (unsigned)i);
    CHECK(nd_notify_post(0, big, "b", 60, 5000) == ND_NOTIFY_OK);
  }
  CHECK(nd_notify_popup_count() == ND_NOTIFY_POPUP_MAX);
  p = nd_notify_popup_at(0);
  CHECK(p != NULL && p->id == 2);
  p = nd_notify_popup_at(ND_NOTIFY_POPUP_MAX - 1);
  CHECK(p != NULL && p->id == 5);

  /* History ring: 40 posts -> 32 kept, newest index 0, oldest index 31. */
  nd_notify_init();
  for (i = 1; i <= 40; i++) {
    sprintf(big, "n%u", (unsigned)i);
    CHECK(nd_notify_post(0, big, "b", 60, 5000) == ND_NOTIFY_OK);
  }
  CHECK(nd_notify_history_count() == ND_NOTIFY_HISTORY_MAX);
  h = nd_notify_history_get(0);
  CHECK(h != NULL && strcmp(h->title, "n40") == 0);
  h = nd_notify_history_get(ND_NOTIFY_HISTORY_MAX - 1);
  CHECK(h != NULL && strcmp(h->title, "n9") == 0);
  CHECK(nd_notify_history_get(ND_NOTIFY_HISTORY_MAX) == NULL);
  CHECK(nd_notify_unread() == ND_NOTIFY_HISTORY_MAX);
  CHECK(nd_notify_mark_all_read() == 1);
  CHECK(nd_notify_unread() == 0);
  CHECK(nd_notify_unread_for_app(0) == 0);

  /* UTF-8 safe truncation: 15 x 3-byte CJK in a 44-byte title keeps 14,
   * 22 x 3-byte CJK in a 64-byte body keeps 21. */
  nd_notify_clear_history();
  for (i = 0; i < 22; i++) {
    big[i * 3] = (char)0xE4;
    big[i * 3 + 1] = (char)0xB8;
    big[i * 3 + 2] = (char)0xAD; /* U+4E2D */
  }
  big[66] = 0;
  {
    char title[64];

    memset(title, 0, sizeof(title));
    for (i = 0; i < 15; i++) {
      title[i * 3] = (char)0xE4;
      title[i * 3 + 1] = (char)0xB8;
      title[i * 3 + 2] = (char)0xAD;
    }
    title[45] = 0;
    CHECK(nd_notify_post(0, title, big, 60, 6000) == ND_NOTIFY_OK);
    h = nd_notify_history_get(0);
    CHECK(h != NULL);
    if (h != NULL) {
      CHECK(strlen(h->title) == 42);
      CHECK(strlen(h->body) == 63);
    }
  }
  p = nd_notify_popup_at(0);
  CHECK(p != NULL);
  if (p != NULL) {
    CHECK(strlen(p->title) == 42);
  }
}

static void test_cfg(void) {
  UINT8 before[NOTIFY_CFG_BYTES];
  UINT32 w0;
  UINT32 i;

  /* Missing file: allow-all, no write on init. */
  reset_medium(0, 1);
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);
  CHECK(g_writes == 0);
  CHECK(notify_cfg_set_perm(3, ND_NOTIFY_PERM_DENY) == 1);
  CHECK(g_writes == 1);
  CHECK(g_file_len == NOTIFY_CFG_BYTES);
  CHECK(g_file[0] == 'N' && g_file[1] == 'C' && g_file[2] == 'F' && g_file[3] == 'G');
  CHECK(g_file[4] == 1 && g_file[5] == 0);
  CHECK(g_file[6] == ND_NOTIFY_APP_COUNT);
  CHECK(g_file[8 + 3] == ND_NOTIFY_PERM_DENY);
  /* Setting the same value again does not rewrite. */
  CHECK(notify_cfg_set_perm(3, ND_NOTIFY_PERM_DENY) == 0);
  CHECK(g_writes == 1);
  CHECK(notify_cfg_set_perm(3, 99) == -1);
  CHECK(notify_cfg_set_perm(99, 0) == -1);
  CHECK(notify_cfg_set_perm(4, ND_NOTIFY_PERM_SILENT) == 1);
  CHECK(g_writes == 2);
  CHECK(g_file[8 + 4] == ND_NOTIFY_PERM_SILENT);

  /* Round trip through notify_cfg_init. */
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_DENY);
  CHECK(nd_notify_perm(4) == ND_NOTIFY_PERM_SILENT);
  CHECK(nd_notify_perm(0) == ND_NOTIFY_PERM_ALLOW);
  CHECK(nd_notify_post(3, "blocked", "x", 60, 0) == ND_NOTIFY_DENIED);
  CHECK(nd_notify_history_count() == 0);

  /* Reset back to allow and persist. */
  w0 = g_writes;
  CHECK(notify_cfg_reset_perms() == 1);
  CHECK(g_writes == w0 + 1);
  CHECK(notify_cfg_reset_perms() == 0);
  CHECK(g_writes == w0 + 1);
  notify_cfg_init();
  for (i = 0; i < ND_NOTIFY_APP_COUNT; i++) {
    CHECK(nd_notify_perm(i) == ND_NOTIFY_PERM_ALLOW);
  }

  /* Write failure keeps the in-memory change and reports changed. */
  reset_medium(0, 1);
  notify_cfg_init();
  g_write_fail = 1;
  CHECK(notify_cfg_set_perm(5, ND_NOTIFY_PERM_SILENT) == 1);
  CHECK(g_writes == 0);
  CHECK(nd_notify_perm(5) == ND_NOTIFY_PERM_SILENT);

  /* Live (non-persistent) root: no read, no writes, RAM only. */
  reset_medium(0, 0);
  notify_cfg_init();
  CHECK(notify_cfg_set_perm(6, ND_NOTIFY_PERM_DENY) == 1);
  CHECK(g_writes == 0);
  CHECK(nd_notify_perm(6) == ND_NOTIFY_PERM_DENY);
  notify_cfg_init();
  CHECK(nd_notify_perm(6) == ND_NOTIFY_PERM_ALLOW);

  /* Corrupt magic / version / count / perm and truncated file -> defaults. */
  reset_medium(0, 1);
  notify_cfg_init();
  CHECK(notify_cfg_set_perm(3, ND_NOTIFY_PERM_DENY) == 1);
  memcpy(before, g_file, NOTIFY_CFG_BYTES);

  g_file[0] = 'X';
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);
  memcpy(g_file, before, NOTIFY_CFG_BYTES);

  g_file[4] = 2;
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);
  memcpy(g_file, before, NOTIFY_CFG_BYTES);

  g_file[6] = 9;
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);
  memcpy(g_file, before, NOTIFY_CFG_BYTES);

  g_file[8 + 3] = 7;
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);
  memcpy(g_file, before, NOTIFY_CFG_BYTES);

  g_file_len = NOTIFY_CFG_BYTES - 1;
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_ALLOW);

  /* Valid file again loads correctly. */
  g_file_len = NOTIFY_CFG_BYTES;
  notify_cfg_init();
  CHECK(nd_notify_perm(3) == ND_NOTIFY_PERM_DENY);
}

int main(void) {
  test_core();
  test_cfg();
  if (failures != 0) {
    fprintf(stderr, "notify-selftest: %u/%u checks failed\n",
            (unsigned)failures, (unsigned)checks);
    return 1;
  }
  printf("notify-selftest: %u checks passed\n", (unsigned)checks);
  return 0;
}
