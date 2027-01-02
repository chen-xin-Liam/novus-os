/* Host-side check for the global hotkey framework and its persistence.
 *
 * Covers: default bindings and chord text, validation, conflict detection,
 * re-enable/reset conflicts, event matching (exact modifiers, letter case,
 * capture mode), config parse/serialise round-trip, and the fixed-size
 * hotkeys.cfg persistence with corrupt/missing/live media fallbacks.
 *
 * Build/run: scripts/hotkey-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "uefi.h"
#include "nd_hotkey.h"
#include "hotkey_cfg.h"
#include "nvus_paths.h"
#include "vfs.h"

static vfs_fs_t g_fake_fs;
static char     g_file[HOTKEY_CFG_BYTES];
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
      strcmp(path, NVUS_HOTKEY_CFG_FILE) != 0) {
    return -1;
  }
  if (!g_present || len != HOTKEY_CFG_BYTES || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_HOTKEY_CFG_FILE) != 0) {
    return -1;
  }
  if (g_write_fail || len != HOTKEY_CFG_BYTES || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(g_file, buf, len);
  g_present = 1;
  g_writes++;
  return 0;
}

static void reset_medium(int present, int persistent) {
  memset(&g_fake_fs, 0, sizeof(g_fake_fs));
  memset(g_file, 0, sizeof(g_file));
  g_present = present;
  g_persistent = persistent;
  g_write_fail = 0;
  g_writes = 0;
}

static nd_event_t key_event(UINT32 key, UINT8 mods) {
  nd_event_t ev;

  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_KEY;
  ev.key = key;
  ev.mods = mods;
  return ev;
}

static int text_has(const char *text, const char *needle) {
  return strstr(text, needle) != NULL;
}

int main(void) {
  char        buf[64];
  char        cfg[600];
  char        text[512];
  UINT32      ver;
  nd_event_t  ev;
  int         i;
  int         n;

  /* ---- defaults and formatting -------------------------------------- */
  nd_hotkey_reset_all();
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->key == ' ');
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->mods == ND_MOD_ALT);
  CHECK(nd_hotkey_binding(ND_HOTKEY_CLOSE_WINDOW)->key == ND_KEY_F4);
  CHECK(nd_hotkey_binding(ND_HOTKEY_CLOSE_WINDOW)->mods == ND_MOD_ALT);
  CHECK(nd_hotkey_binding(ND_HOTKEY_WINDOW_PREV)->mods ==
        (ND_MOD_ALT | ND_MOD_SHIFT));
  CHECK(nd_hotkey_binding(ND_HOTKEY_SHOW_DESKTOP)->key == 'd');
  CHECK(nd_hotkey_binding(ND_HOTKEY_SHOW_DESKTOP)->mods ==
        (ND_MOD_CTRL | ND_MOD_ALT));
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');
  CHECK(nd_hotkey_binding(ND_HOTKEY_IME_TOGGLE)->key == ' ');
  CHECK(nd_hotkey_binding(ND_HOTKEY_IME_TOGGLE)->mods == ND_MOD_CTRL);
  CHECK(nd_hotkey_version() == 1u);

  nd_hotkey_format(ND_HOTKEY_LAUNCHER, buf, sizeof(buf));
  CHECK(strcmp(buf, "Alt+Space") == 0);
  nd_hotkey_format(ND_HOTKEY_CLOSE_WINDOW, buf, sizeof(buf));
  CHECK(strcmp(buf, "Alt+F4") == 0);
  nd_hotkey_format(ND_HOTKEY_WINDOW_NEXT, buf, sizeof(buf));
  CHECK(strcmp(buf, "Alt+Tab") == 0);
  nd_hotkey_format(ND_HOTKEY_WINDOW_PREV, buf, sizeof(buf));
  CHECK(strcmp(buf, "Alt+Shift+Tab") == 0);
  nd_hotkey_format(ND_HOTKEY_SHOW_DESKTOP, buf, sizeof(buf));
  CHECK(strcmp(buf, "Ctrl+Alt+D") == 0);
  nd_hotkey_format(ND_HOTKEY_PREVIEW, buf, sizeof(buf));
  CHECK(strcmp(buf, "Ctrl+Alt+K") == 0);
  nd_hotkey_format(ND_HOTKEY_IME_TOGGLE, buf, sizeof(buf));
  CHECK(strcmp(buf, "Ctrl+Space") == 0);
  CHECK(nd_hotkey_format_chord(ND_KEY_F12, ND_MOD_CTRL | ND_MOD_SHIFT,
                               buf, sizeof(buf)) > 0);
  CHECK(strcmp(buf, "Ctrl+Shift+F12") == 0);
  CHECK(nd_hotkey_format_chord('Z', ND_MOD_ALT, buf, sizeof(buf)) == 5u);
  CHECK(strcmp(buf, "Alt+Z") == 0);
  /* Small buffers still NUL-terminate and report the stored length. */
  memset(buf, 'x', sizeof(buf));
  CHECK(nd_hotkey_format_chord(ND_KEY_F4, ND_MOD_ALT, buf, 4u) == 3u);
  CHECK(strcmp(buf, "Alt") == 0);
  CHECK(nd_hotkey_format(99, buf, sizeof(buf)) == 0u && buf[0] == '\0');

  /* ---- validation --------------------------------------------------- */
  CHECK(nd_hotkey_validate('k', ND_MOD_CTRL));
  CHECK(nd_hotkey_validate(ND_KEY_F4, ND_MOD_ALT));
  CHECK(nd_hotkey_validate('k', ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT));
  CHECK(!nd_hotkey_validate('k', 0u));
  CHECK(!nd_hotkey_validate('k', ND_MOD_SHIFT));
  CHECK(!nd_hotkey_validate('+', ND_MOD_CTRL));
  CHECK(!nd_hotkey_validate(0x1100u, ND_MOD_CTRL));
  CHECK(!nd_hotkey_validate('\n', ND_MOD_CTRL));
  CHECK(!nd_hotkey_validate('k', (UINT8)(ND_MOD_CTRL | 0x80u)));

  /* ---- matching ----------------------------------------------------- */
  ev = key_event(' ', ND_MOD_ALT);
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_LAUNCHER);
  CHECK(nd_hotkey_matches(ND_HOTKEY_LAUNCHER, &ev));
  CHECK(!nd_hotkey_matches(ND_HOTKEY_IME_TOGGLE, &ev));
  ev.key = ND_KEY_TAB;
  ev.mods = (UINT8)(ND_MOD_ALT | ND_MOD_SHIFT);
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_WINDOW_PREV);
  ev.mods = ND_MOD_ALT;
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_WINDOW_NEXT);
  ev.key = 'k';
  ev.mods = (UINT8)(ND_MOD_CTRL | ND_MOD_ALT);
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_PREVIEW);
  ev.key = 'K'; /* Shift-capitalised event still matches lowercase binding */
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_PREVIEW);
  ev.mods = (UINT8)(ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT);
  CHECK(nd_hotkey_match(&ev) == -1);
  ev.key = ND_KEY_F4;
  ev.mods = ND_MOD_ALT;
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_CLOSE_WINDOW);
  ev.type = ND_EV_MOUSE_DOWN;
  CHECK(nd_hotkey_match(&ev) == -1);
  ev.type = ND_EV_KEY;
  ev.mods = 0u;
  CHECK(nd_hotkey_match(&ev) == -1);

  /* ---- capture mode suppresses global matching ---------------------- */
  CHECK(nd_hotkey_set_capture(1) == 1);
  CHECK(nd_hotkey_capture() == 1);
  ev = key_event('k', (UINT8)(ND_MOD_CTRL | ND_MOD_ALT));
  CHECK(nd_hotkey_match(&ev) == -1);
  CHECK(nd_hotkey_matches(ND_HOTKEY_PREVIEW, &ev));
  CHECK(nd_hotkey_set_capture(0) == 0);
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_PREVIEW);

  /* ---- conflict detection and rebinding ----------------------------- */
  ver = nd_hotkey_version();
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_SHOW_DESKTOP, 'k',
                              (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1) ==
        ND_HOTKEY_ECONFLICT);
  CHECK(nd_hotkey_last_conflict() == ND_HOTKEY_PREVIEW);
  CHECK(nd_hotkey_version() == ver);
  CHECK(nd_hotkey_binding(ND_HOTKEY_SHOW_DESKTOP)->key == 'd');

  CHECK(nd_hotkey_set_binding(ND_HOTKEY_SHOW_DESKTOP, 'k',
                              (UINT8)(ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT),
                              1) == ND_HOTKEY_OK);
  CHECK(nd_hotkey_version() == ver + 1u);
  CHECK(nd_hotkey_last_conflict() == ND_HOTKEY_NO_CONFLICT);
  CHECK(nd_hotkey_binding(ND_HOTKEY_SHOW_DESKTOP)->key == 'k');
  ev = key_event('K', (UINT8)(ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT));
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_SHOW_DESKTOP);
  ev = key_event('d', (UINT8)(ND_MOD_CTRL | ND_MOD_ALT));
  CHECK(nd_hotkey_match(&ev) == -1);

  CHECK(nd_hotkey_set_binding(ND_HOTKEY_LAUNCHER, ' ', ND_MOD_ALT, 0) ==
        ND_HOTKEY_OK);
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->enabled == 0u);
  ev = key_event(' ', ND_MOD_ALT);
  CHECK(nd_hotkey_match(&ev) == -1);
  nd_hotkey_format(ND_HOTKEY_LAUNCHER, buf, sizeof(buf));
  CHECK(buf[0] == '\0');

  /* A disabled action no longer owns its chord: preview may take it. */
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_PREVIEW, ' ', ND_MOD_ALT, 1) ==
        ND_HOTKEY_OK);
  CHECK(nd_hotkey_match(&ev) == ND_HOTKEY_PREVIEW);
  /* Re-enabling launcher now collides with preview. */
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_LAUNCHER, ' ', ND_MOD_ALT, 1) ==
        ND_HOTKEY_ECONFLICT);
  CHECK(nd_hotkey_last_conflict() == ND_HOTKEY_PREVIEW);
  /* Resetting launcher to its default also collides until preview moves. */
  CHECK(nd_hotkey_reset_action(ND_HOTKEY_LAUNCHER) == ND_HOTKEY_ECONFLICT);
  CHECK(nd_hotkey_last_conflict() == ND_HOTKEY_PREVIEW);
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->enabled == 0u);
  CHECK(nd_hotkey_reset_action(ND_HOTKEY_PREVIEW) == ND_HOTKEY_OK);
  CHECK(nd_hotkey_reset_action(ND_HOTKEY_LAUNCHER) == ND_HOTKEY_OK);
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->key == ' ');
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->enabled == 1u);
  CHECK(nd_hotkey_reset_action(ND_HOTKEY_SHOW_DESKTOP) == ND_HOTKEY_OK);
  CHECK(nd_hotkey_binding(ND_HOTKEY_SHOW_DESKTOP)->key == 'd');

  CHECK(nd_hotkey_set_binding(99, 'k', ND_MOD_CTRL, 1) ==
        ND_HOTKEY_EBADACTION);
  CHECK(nd_hotkey_reset_action(-1) == ND_HOTKEY_EBADACTION);
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_PREVIEW, 'k', ND_MOD_SHIFT, 1) ==
        ND_HOTKEY_EINVAL);
  CHECK(nd_hotkey_last_conflict() == ND_HOTKEY_NO_CONFLICT);
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');

  /* reset_all restores every default and leaves capture mode. */
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_PREVIEW, 'p',
                              (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1) ==
        ND_HOTKEY_OK);
  nd_hotkey_set_capture(1);
  ver = nd_hotkey_version();
  nd_hotkey_reset_all();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');
  CHECK(nd_hotkey_capture() == 0);
  CHECK(nd_hotkey_version() > ver);

  /* ---- config parse -------------------------------------------------- */
  nd_hotkey_reset_all();
  ver = nd_hotkey_version();
  n = snprintf(text, sizeof(text),
               "# test config\r\n"
               "preview = Ctrl+Alt+Shift+P\r\n"
               "launcher=off\r\n"
               "close_window=Alt+F4\r\n"
               "window_next=Alt+Tab\r\n"
               "unknown_action=Ctrl+Alt+Q\r\n"
               "show_desktop=Ctrl+Alt+Q\r\n"
               "ime_toggle=Ctrl\r\n"
               "show_desktop=Alt+F4\r\n");
  CHECK(nd_hotkey_parse_config(text, (UINT32)n) == 5);
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'p');
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->mods ==
        (ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT));
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->enabled == 0u);
  CHECK(nd_hotkey_binding(ND_HOTKEY_CLOSE_WINDOW)->key == ND_KEY_F4);
  CHECK(nd_hotkey_binding(ND_HOTKEY_WINDOW_NEXT)->key == ND_KEY_TAB);
  /* show_desktop took Ctrl+Alt+Q; the later Alt+F4 line lost to close_window. */
  CHECK(nd_hotkey_binding(ND_HOTKEY_SHOW_DESKTOP)->key == 'q');
  CHECK(nd_hotkey_last_conflict() == ND_HOTKEY_CLOSE_WINDOW);
  CHECK(nd_hotkey_version() > ver);

  /* A NUL inside the fixed-size file ends parsing (padding). */
  reset_medium(0, 1);
  memset(cfg, 0, sizeof(cfg));
  strcpy(cfg, "preview=Ctrl+Alt+P\n");
  /* append trailing NUL padding already there; len includes padding */
  nd_hotkey_reset_all();
  CHECK(nd_hotkey_parse_config(cfg, (UINT32)sizeof(cfg)) == 1);
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'p');

  /* Serialise then parse back into a clean table: every binding round-trips. */
  n = (int)nd_hotkey_serialize(cfg, sizeof(cfg));
  CHECK(n > 0 && n < (int)sizeof(cfg));
  CHECK(text_has(cfg, "# Novus OS global hotkeys v1"));
  CHECK(text_has(cfg, "preview=Ctrl+Alt+P\n"));
  CHECK(text_has(cfg, "launcher=Alt+Space\n"));
  {
    nd_hotkey_binding_t saved[ND_HOTKEY_ACTION_COUNT];
    char tmp[32];

    for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
      saved[i] = *nd_hotkey_binding(i);
    }
    nd_hotkey_reset_all();
    CHECK(nd_hotkey_set_binding(ND_HOTKEY_CLOSE_WINDOW, 'x',
                                (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 0) ==
          ND_HOTKEY_OK);
    CHECK(nd_hotkey_parse_config(cfg, (UINT32)n) == ND_HOTKEY_ACTION_COUNT);
    for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
      const nd_hotkey_binding_t *b = nd_hotkey_binding(i);

      CHECK(b->key == saved[i].key && b->mods == saved[i].mods &&
            b->enabled == saved[i].enabled);
    }
    nd_hotkey_format(ND_HOTKEY_CLOSE_WINDOW, tmp, sizeof(tmp));
    CHECK(strcmp(tmp, "Alt+F4") == 0);
  }

  /* All seven actions disabled serialise as off and parse back disabled. */
  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    CHECK(nd_hotkey_set_binding(i, nd_hotkey_binding(i)->key,
                                nd_hotkey_binding(i)->mods, 0) ==
          ND_HOTKEY_OK);
  }
  n = (int)nd_hotkey_serialize(cfg, sizeof(cfg));
  CHECK(text_has(cfg, "preview=off\n"));
  nd_hotkey_reset_all();
  CHECK(nd_hotkey_parse_config(cfg, (UINT32)n) == ND_HOTKEY_ACTION_COUNT);
  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    CHECK(nd_hotkey_binding(i)->enabled == 0u);
  }

  /* ---- persistence: hotkeys.cfg ------------------------------------- */
  reset_medium(0, 1);
  nd_hotkey_reset_all();
  hotkey_cfg_init();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');
  CHECK(g_writes == 0u);
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_PREVIEW, 'p',
                              (UINT8)(ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT),
                              1) == ND_HOTKEY_OK);
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_LAUNCHER, ' ', ND_MOD_ALT, 0) ==
        ND_HOTKEY_OK);
  CHECK(hotkey_cfg_save() == 0);
  CHECK(g_writes == 1u);
  CHECK(g_present == 1);
  CHECK(memcmp(g_file, "# Novus OS global hotkeys v1\n", 28) == 0);
  CHECK(g_file[HOTKEY_CFG_BYTES - 1u] == '\0');

  /* A fresh boot (reset RAM table, init reads the file) keeps the changes. */
  nd_hotkey_reset_all();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');
  hotkey_cfg_init();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'p');
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->mods ==
        (ND_MOD_CTRL | ND_MOD_ALT | ND_MOD_SHIFT));
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->enabled == 0u);
  CHECK(nd_hotkey_binding(ND_HOTKEY_CLOSE_WINDOW)->key == ND_KEY_F4);

  /* Save failure is reported and leaves the previous file intact. */
  g_write_fail = 1;
  nd_hotkey_reset_all(); /* reset RAM only */
  CHECK(hotkey_cfg_save() == -1);
  g_write_fail = 0;
  nd_hotkey_reset_all();
  hotkey_cfg_init();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'p');

  /* Corrupt/garbage file: no valid line, defaults remain. */
  reset_medium(1, 1);
  memset(g_file, 'g', sizeof(g_file));
  hotkey_cfg_init();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');
  CHECK(nd_hotkey_binding(ND_HOTKEY_LAUNCHER)->enabled == 1u);
  CHECK(g_writes == 0u);

  /* Live media (non-persistent root): loads nothing, keeps RAM, no writes. */
  reset_medium(0, 0);
  nd_hotkey_reset_all();
  CHECK(nd_hotkey_set_binding(ND_HOTKEY_PREVIEW, 'q',
                              (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1) ==
        ND_HOTKEY_OK);
  CHECK(hotkey_cfg_save() == 0);
  CHECK(g_writes == 0u);
  CHECK(g_present == 0);
  hotkey_cfg_init();
  CHECK(nd_hotkey_binding(ND_HOTKEY_PREVIEW)->key == 'k');

  printf("hotkey-selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
