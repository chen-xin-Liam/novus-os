/* Host-side regression for the touch gesture recogniser, digitizer mapper
 * and touch.cfg persistence.
 *
 * Covers:
 *   - coordinate mapping for 0/90/180/270 rotation, axis inversion and
 *     reversed/equal logical ranges;
 *   - tap, long press (fired from tick without a new report), drag, left and
 *     right edge swipe, two-finger scroll, horizontal swipe, pinch and
 *     two-finger tap (including staggered lift and timeout);
 *   - tablet modes (auto / full / pointer / disabled);
 *   - TCFG 64-byte persistence: round trip, corrupt / truncated fallback,
 *     write failure and non-persistent live root.
 *
 * Build/run: scripts/touch-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "nd_touch.h"
#include "nd_input.h"
#include "touch_cfg.h"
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
      strcmp(path, NVUS_TOUCH_CFG_FILE) != 0) {
    return -1;
  }
  if (!g_present || len > g_file_len || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_TOUCH_CFG_FILE) != 0) {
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

/* ---- captured output --------------------------------------------------- */

static nd_touch_out_t g_ev[96];
static int g_nev;
static nd_touch_state_t g_st;

static void emit_cb(void *user, const nd_touch_out_t *ev) {
  (void)user;
  if (g_nev < (int)(sizeof(g_ev) / sizeof(g_ev[0]))) {
    g_ev[g_nev++] = *ev;
  }
}

static void reset_engine(void) {
  nd_touch_config_reset();
  nd_touch_config_t c;
  nd_touch_config_defaults(&c);
  (void)nd_touch_config_set(&c);
  nd_touch_stats_reset();
  nd_touch_state_init(&g_st, emit_cb, 0);
  g_nev = 0;
}

static void clear_events(void) { g_nev = 0; }

static void f1(UINT32 ms, INT32 x, INT32 y, int down) {
  nd_touch_contact_t c;

  c.x = x;
  c.y = y;
  c.id = 0;
  memset(c.pad, 0, sizeof(c.pad));
  nd_touch_frame(&g_st, ms, down ? &c : NULL, down ? 1 : 0, 1280u, 720u);
}

static void f2(UINT32 ms, INT32 x1, INT32 y1, INT32 x2, INT32 y2, int n) {
  nd_touch_contact_t c[2];

  memset(c, 0, sizeof(c));
  c[0].x = x1;
  c[0].y = y1;
  c[0].id = 0;
  c[1].x = x2;
  c[1].y = y2;
  c[1].id = 1;
  nd_touch_frame(&g_st, ms, n > 0 ? c : NULL, n, 1280u, 720u);
}

static int count_kind(UINT8 kind) {
  int i;
  int n = 0;

  for (i = 0; i < g_nev; i++) {
    if (g_ev[i].kind == kind) {
      n++;
    }
  }
  return n;
}

static int has_button(UINT8 button, UINT8 down) {
  int i;

  for (i = 0; i < g_nev; i++) {
    if (g_ev[i].kind == ND_TOUCH_OUT_BUTTON &&
        g_ev[i].button == button && g_ev[i].down == down) {
      return 1;
    }
  }
  return 0;
}

static int last_kind(void) {
  return g_nev > 0 ? g_ev[g_nev - 1].kind : 0;
}

/* ---- mapping ----------------------------------------------------------- */

static void test_mapping(void) {
  nd_touch_config_t c;
  INT32 x = -1;
  INT32 y = -1;

  nd_touch_config_reset();
  nd_touch_map_point(0, 0, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 0);
  nd_touch_map_point(1000, 500, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 1279 && y == 719);
  nd_touch_map_point(500, 250, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 639 && y == 359);
  /* Clamping outside the logical rectangle. */
  nd_touch_map_point(-50, 9999, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 719);
  /* Reversed ranges behave like the ordered range. */
  nd_touch_map_point(500, 250, 1000, 0, 500, 0, 1280, 720, &x, &y);
  CHECK(x == 639 && y == 359);
  /* Equal limits collapse to 0 instead of dividing by zero. */
  nd_touch_map_point(9, 9, 5, 5, 5, 5, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 0);

  /* 90 degrees clockwise: raw top-left -> top-right, raw bottom-right ->
   * bottom-left. */
  nd_touch_config_defaults(&c);
  c.orientation = 1u;
  (void)nd_touch_config_set(&c);
  nd_touch_map_point(0, 0, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 1279 && y == 0);
  nd_touch_map_point(1000, 500, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 719);
  nd_touch_map_point(0, 500, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 0);

  /* 180 degrees. */
  c.orientation = 2u;
  (void)nd_touch_config_set(&c);
  nd_touch_map_point(0, 0, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 1279 && y == 719);
  nd_touch_map_point(1000, 500, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 0);

  /* 270 degrees. */
  c.orientation = 3u;
  (void)nd_touch_config_set(&c);
  nd_touch_map_point(0, 0, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 719);
  nd_touch_map_point(1000, 500, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 1279 && y == 0);

  /* Invert X and Y with no rotation. */
  nd_touch_config_defaults(&c);
  c.invert_x = 1u;
  c.invert_y = 1u;
  (void)nd_touch_config_set(&c);
  nd_touch_map_point(0, 0, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 1279 && y == 719);
  nd_touch_map_point(1000, 500, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 0 && y == 0);

  /* Same transform combined with 90 degrees. */
  c.orientation = 1u;
  c.invert_x = 1u;
  c.invert_y = 0u;
  (void)nd_touch_config_set(&c);
  nd_touch_map_point(0, 0, 0, 1000, 0, 500, 1280, 720, &x, &y);
  CHECK(x == 1279 && y == 719);
}

/* ---- gestures ---------------------------------------------------------- */

static void test_tap_long_drag(void) {
  reset_engine();
  f1(0u, 100, 100, 1);
  CHECK(g_nev == 0); /* tap is resolved on release, not on press */
  f1(120u, 100, 100, 0);
  CHECK(g_nev == 3);
  CHECK(g_ev[0].kind == ND_TOUCH_OUT_MOVE && g_ev[0].x == 100 && g_ev[0].y == 100);
  CHECK(g_ev[1].kind == ND_TOUCH_OUT_BUTTON && g_ev[1].button == ND_BUTTON_LEFT && g_ev[1].down == 1u);
  CHECK(g_ev[2].kind == ND_TOUCH_OUT_BUTTON && g_ev[2].button == ND_BUTTON_LEFT && g_ev[2].down == 0u);
  CHECK(nd_touch_stats()->taps == 1u);
  CHECK(nd_touch_stats()->long_presses == 0u);

  /* Long press fires from the tick without another contact frame. */
  reset_engine();
  f1(0u, 200, 150, 1);
  nd_touch_tick(&g_st, 499u);
  CHECK(g_nev == 0);
  nd_touch_tick(&g_st, 500u);
  CHECK(g_nev == 3);
  CHECK(has_button(ND_BUTTON_RIGHT, 1u));
  CHECK(has_button(ND_BUTTON_RIGHT, 0u));
  CHECK(!has_button(ND_BUTTON_LEFT, 1u));
  CHECK(nd_touch_stats()->long_presses == 1u);
  nd_touch_tick(&g_st, 800u); /* still held: must not fire again */
  CHECK(nd_touch_stats()->long_presses == 1u);
  f1(820u, 200, 150, 0);
  CHECK(nd_touch_stats()->taps == 0u);
  CHECK(!has_button(ND_BUTTON_LEFT, 1u));

  /* Release after the long threshold without an intervening tick still
   * counts as a long press, never as a tap. */
  reset_engine();
  f1(0u, 300, 200, 1);
  f1(700u, 300, 200, 0);
  CHECK(nd_touch_stats()->long_presses == 1u);
  CHECK(nd_touch_stats()->taps == 0u);

  /* Drag: press, move past slop, hold, release. */
  reset_engine();
  f1(0u, 100, 100, 1);
  f1(20u, 160, 100, 1);
  CHECK(has_button(ND_BUTTON_LEFT, 1u));
  CHECK(nd_touch_stats()->drags == 1u);
  clear_events();
  f1(40u, 200, 150, 1);
  CHECK(g_nev == 1 && g_ev[0].kind == ND_TOUCH_OUT_MOVE &&
        g_ev[0].x == 200 && g_ev[0].y == 150);
  clear_events();
  f1(60u, 200, 150, 0);
  CHECK(has_button(ND_BUTTON_LEFT, 0u));
  CHECK(last_kind() == ND_TOUCH_OUT_BUTTON);
  CHECK(nd_touch_stats()->drags == 1u);
  CHECK(nd_touch_stats()->taps == 0u);

  /* Movement inside the slop is still a tap. */
  reset_engine();
  f1(0u, 400, 300, 1);
  f1(30u, 408, 305, 1);
  f1(80u, 408, 305, 0);
  CHECK(nd_touch_stats()->taps == 1u);
  CHECK(nd_touch_stats()->drags == 0u);
  CHECK(g_nev >= 1 && g_ev[0].x == 408 && g_ev[0].y == 305);
}

static void test_edges(void) {
  /* Left edge sweep inward -> Alt+Left. */
  reset_engine();
  f1(0u, 10, 300, 1);
  f1(10u, 40, 300, 1);   /* enters edge state, below threshold */
  CHECK(g_nev == 0);
  f1(20u, 90, 300, 1);   /* 80 px from start -> fires */
  CHECK(g_nev == 1);
  CHECK(g_ev[0].kind == ND_TOUCH_OUT_KEY && g_ev[0].key == ND_KEY_LEFT &&
        g_ev[0].mods == ND_MOD_ALT);
  CHECK(nd_touch_stats()->edge_backs == 1u);
  CHECK(nd_touch_stats()->swipes == 1u);
  CHECK(count_kind(ND_TOUCH_OUT_BUTTON) == 0);
  f1(30u, 120, 300, 1);  /* only one event per edge gesture */
  CHECK(count_kind(ND_TOUCH_OUT_KEY) == 1);
  f1(40u, 120, 300, 0);
  CHECK(count_kind(ND_TOUCH_OUT_BUTTON) == 0);
  CHECK(nd_touch_stats()->taps == 0u);

  /* Right edge sweep inward -> Alt+Right. */
  reset_engine();
  f1(0u, 1270, 300, 1);
  f1(10u, 1240, 300, 1);
  f1(20u, 1180, 300, 1);
  CHECK(g_nev == 1);
  CHECK(g_ev[0].kind == ND_TOUCH_OUT_KEY && g_ev[0].key == ND_KEY_RIGHT &&
        g_ev[0].mods == ND_MOD_ALT);
  CHECK(nd_touch_stats()->edge_forwards == 1u);
  f1(30u, 1180, 300, 0);
  CHECK(count_kind(ND_TOUCH_OUT_BUTTON) == 0);

  /* A click near the edge without a sweep is still a tap. */
  reset_engine();
  f1(0u, 10, 300, 1);
  f1(80u, 10, 300, 0);
  CHECK(nd_touch_stats()->taps == 1u);
  CHECK(nd_touch_stats()->edge_backs == 0u);

  /* Edge gesture can be disabled in config. */
  reset_engine();
  {
    nd_touch_config_t c;
    nd_touch_config_defaults(&c);
    c.edge_swipe = 0u;
    (void)nd_touch_config_set(&c);
  }
  f1(0u, 10, 300, 1);
  f1(20u, 120, 300, 1);
  CHECK(count_kind(ND_TOUCH_OUT_KEY) == 0);
  CHECK(nd_touch_stats()->drags == 1u); /* falls back to drag */
}

static void test_multi(void) {
  const nd_touch_stats_t *s = nd_touch_stats();

  /* Two-finger vertical scroll: finger moves up -> negative wheel notches. */
  reset_engine();
  f2(0u, 400, 400, 500, 400, 2);
  CHECK(g_nev == 0);
  f2(10u, 400, 371, 500, 371, 2);
  CHECK(g_nev == 1);
  CHECK(g_ev[0].kind == ND_TOUCH_OUT_WHEEL && g_ev[0].value == -1 &&
        g_ev[0].mods == 0u);
  CHECK(g_ev[0].x == 450 && g_ev[0].y == 371);
  f2(20u, 400, 342, 500, 342, 2);
  CHECK(nd_touch_stats()->scroll_notches == 2u);
  CHECK(nd_touch_stats()->swipes == 1u);
  clear_events();
  f2(30u, 400, 342, 500, 342, 0);
  CHECK(count_kind(ND_TOUCH_OUT_BUTTON) == 0);
  CHECK(s->two_finger_taps == 0u);

  /* Horizontal two-finger swipe right -> back (Alt+Left). */
  reset_engine();
  f2(0u, 400, 400, 500, 400, 2);
  f2(10u, 470, 400, 570, 400, 2);
  CHECK(g_nev == 1);
  CHECK(g_ev[0].kind == ND_TOUCH_OUT_KEY && g_ev[0].key == ND_KEY_LEFT &&
        g_ev[0].mods == ND_MOD_ALT);
  CHECK(nd_touch_stats()->swipes == 1u);
  f2(20u, 470, 400, 570, 400, 0);
  CHECK(nd_touch_stats()->two_finger_taps == 0u);

  /* Spreading fingers -> Ctrl+wheel positive notch (zoom in). */
  reset_engine();
  f2(0u, 500, 400, 600, 400, 2);
  f2(10u, 480, 400, 620, 400, 2);
  CHECK(g_nev == 1);
  CHECK(g_ev[0].kind == ND_TOUCH_OUT_WHEEL && g_ev[0].value == 1 &&
        g_ev[0].mods == ND_MOD_CTRL);
  f2(20u, 460, 400, 640, 400, 2);
  CHECK(nd_touch_stats()->pinch_notches == 3u);
  f2(30u, 460, 400, 640, 400, 0);
  CHECK(nd_touch_stats()->two_finger_taps == 0u);
  CHECK(nd_touch_stats()->scroll_notches == 0u);

  /* Two-finger tap -> right click at the midpoint. */
  reset_engine();
  f2(0u, 400, 400, 500, 400, 2);
  clear_events();
  f2(80u, 400, 400, 500, 400, 0);
  CHECK(has_button(ND_BUTTON_RIGHT, 1u));
  CHECK(has_button(ND_BUTTON_RIGHT, 0u));
  CHECK(nd_touch_stats()->two_finger_taps == 1u);
  CHECK(nd_touch_stats()->taps == 0u);

  /* Staggered lift of a two-finger tap still counts if quick. */
  reset_engine();
  f2(0u, 400, 400, 500, 400, 2);
  {
    nd_touch_contact_t one;
    memset(&one, 0, sizeof(one));
    one.x = 400;
    one.y = 400;
    nd_touch_frame(&g_st, 10u, &one, 1, 1280u, 720u);
  }
  clear_events();
  f2(80u, 0, 0, 0, 0, 0);
  CHECK(has_button(ND_BUTTON_RIGHT, 1u));
  CHECK(nd_touch_stats()->two_finger_taps == 1u);

  /* Holding one finger too long after the lift is not a tap. */
  reset_engine();
  f2(0u, 400, 400, 500, 400, 2);
  {
    nd_touch_contact_t one;
    memset(&one, 0, sizeof(one));
    one.x = 400;
    one.y = 400;
    nd_touch_frame(&g_st, 10u, &one, 1, 1280u, 720u);
  }
  clear_events();
  f2(300u, 0, 0, 0, 0, 0);
  CHECK(!has_button(ND_BUTTON_RIGHT, 1u));
  CHECK(nd_touch_stats()->two_finger_taps == 0u);

  /* Lifting one finger and moving it cancels the tap and never produces a
   * single-finger click. */
  reset_engine();
  f2(0u, 400, 400, 500, 400, 2);
  {
    nd_touch_contact_t one;
    memset(&one, 0, sizeof(one));
    one.x = 400;
    one.y = 400;
    nd_touch_frame(&g_st, 10u, &one, 1, 1280u, 720u);
    one.x = 480;
    nd_touch_frame(&g_st, 20u, &one, 1, 1280u, 720u);
  }
  f2(30u, 0, 0, 0, 0, 0);
  CHECK(nd_touch_stats()->taps == 0u);
  CHECK(nd_touch_stats()->two_finger_taps == 0u);
  CHECK(count_kind(ND_TOUCH_OUT_BUTTON) == 0);

  /* Second finger during a drag lifts the left button before the multi
   * gesture starts. */
  reset_engine();
  f1(0u, 100, 100, 1);
  f1(20u, 160, 100, 1); /* left pressed + drag */
  clear_events();
  f2(40u, 200, 100, 260, 100, 2);
  CHECK(has_button(ND_BUTTON_LEFT, 0u));
}

static void test_modes(void) {
  nd_touch_config_t c;

  reset_engine();
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_SCREEN) == 1);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_PAD) == 0);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_NONE) == 0);
  nd_touch_config_defaults(&c);
  c.mode = ND_TOUCH_MODE_FULL;
  (void)nd_touch_config_set(&c);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_PAD) == 1);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_SCREEN) == 1);
  nd_touch_config_defaults(&c);
  c.mode = ND_TOUCH_MODE_POINTER;
  (void)nd_touch_config_set(&c);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_SCREEN) == 0);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_PAD) == 0);
  nd_touch_config_defaults(&c);
  c.enabled = 0u;
  (void)nd_touch_config_set(&c);
  CHECK(nd_touch_uses_gestures(ND_TOUCH_KIND_SCREEN) == 0);
  nd_touch_note_kind(ND_TOUCH_KIND_SCREEN);
  nd_touch_note_kind(ND_TOUCH_KIND_PAD);
  CHECK(nd_touch_stats()->screens == 1u);
  CHECK(nd_touch_stats()->pads == 1u);
}

static void test_config(void) {
  nd_touch_config_t c;
  nd_touch_config_t bad;

  nd_touch_config_reset();
  CHECK(nd_touch_config()->long_press_ms == 500u);
  CHECK(nd_touch_config_valid(nd_touch_config()));
  nd_touch_config_defaults(&c);
  CHECK(nd_touch_config_valid(&c));

  /* Out-of-range values are clamped by config_set. */
  c.long_press_ms = 1u;
  c.tap_slop = 999u;
  c.swipe_threshold = 1u;
  c.edge_width = 999u;
  c.scroll_step = 1u;
  c.pinch_step = 999u;
  c.orientation = 7u;
  c.mode = 9u;
  CHECK(nd_touch_config_set(&c) == 1);
  CHECK(nd_touch_config()->long_press_ms == 200u);
  CHECK(nd_touch_config()->tap_slop == 48u);
  CHECK(nd_touch_config()->swipe_threshold == 16u);
  CHECK(nd_touch_config()->edge_width == 96u);
  CHECK(nd_touch_config()->scroll_step == 8u);
  CHECK(nd_touch_config()->pinch_step == 96u);
  CHECK(nd_touch_config()->orientation == 3u);
  CHECK(nd_touch_config()->mode == ND_TOUCH_MODE_AUTO);
  CHECK(nd_touch_config_set(&c) == 0); /* same again: unchanged */

  /* Strict validator rejects each bad field. */
  bad = c;
  bad.enabled = 2u;
  CHECK(!nd_touch_config_valid(&bad));
  bad = c;
  bad.long_press_ms = 100u;
  CHECK(!nd_touch_config_valid(&bad));
  bad = c;
  bad.tap_slop = 2u;
  CHECK(!nd_touch_config_valid(&bad));
  bad = c;
  bad.orientation = 4u;
  CHECK(!nd_touch_config_valid(&bad));
  CHECK(!nd_touch_config_valid(NULL));
  nd_touch_config_reset();
}

/* ---- persistence ------------------------------------------------------- */

static void test_persistence(void) {
  nd_touch_config_t c;
  nd_touch_config_t def;
  UINT8 before[TOUCH_CFG_BYTES];
  UINT32 w;

  nd_touch_config_defaults(&def);
  reset_medium(0, 1);
  touch_cfg_init();
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  CHECK(g_writes == 0u);

  /* Save a non-default configuration. */
  nd_touch_config_defaults(&c);
  c.enabled = 1u;
  c.two_finger_scroll = 0u;
  c.pinch_zoom = 1u;
  c.edge_swipe = 0u;
  c.mode = ND_TOUCH_MODE_FULL;
  c.orientation = 2u;
  c.invert_x = 1u;
  c.invert_y = 1u;
  c.long_press_ms = 650u;
  c.tap_slop = 18u;
  c.swipe_threshold = 72u;
  c.edge_width = 36u;
  c.scroll_step = 40u;
  c.pinch_step = 32u;
  CHECK(nd_touch_config_set(&c) == 1);
  CHECK(touch_cfg_save() == 0);
  CHECK(g_writes == 1u);
  CHECK(g_file_len == TOUCH_CFG_BYTES);
  CHECK(g_file[0] == 'T' && g_file[1] == 'C' && g_file[2] == 'F' &&
        g_file[3] == 'G');
  CHECK(g_file[4] == TOUCH_CFG_VERSION);
  CHECK((g_file[5] & 0x01u) != 0u);      /* enabled */
  CHECK((g_file[5] & 0x02u) == 0u);      /* two-finger scroll off */
  CHECK((g_file[5] & 0x04u) != 0u);      /* pinch on */
  CHECK((g_file[5] & 0x08u) == 0u);      /* edge off */
  CHECK(((g_file[5] >> 4) & 3u) == ND_TOUCH_MODE_FULL);
  CHECK(g_file[6] == 2u);
  CHECK(g_file[7] == 0x03u);
  CHECK(g_file[8] == (UINT8)(650u & 0xFFu) && g_file[9] == (UINT8)(650u >> 8));
  CHECK(g_file[18] == 32u && g_file[19] == 0u);

  /* Reload through touch_cfg_init. */
  nd_touch_config_reset();
  touch_cfg_init();
  CHECK(nd_touch_config()->enabled == 1u);
  CHECK(nd_touch_config()->two_finger_scroll == 0u);
  CHECK(nd_touch_config()->pinch_zoom == 1u);
  CHECK(nd_touch_config()->edge_swipe == 0u);
  CHECK(nd_touch_config()->mode == ND_TOUCH_MODE_FULL);
  CHECK(nd_touch_config()->orientation == 2u);
  CHECK(nd_touch_config()->invert_x == 1u);
  CHECK(nd_touch_config()->invert_y == 1u);
  CHECK(nd_touch_config()->long_press_ms == 650u);
  CHECK(nd_touch_config()->tap_slop == 18u);
  CHECK(nd_touch_config()->swipe_threshold == 72u);
  CHECK(nd_touch_config()->edge_width == 36u);
  CHECK(nd_touch_config()->scroll_step == 40u);
  CHECK(nd_touch_config()->pinch_step == 32u);

  /* Corrupt header / version / reserved bits / bad values -> defaults. */
  memcpy(before, g_file, TOUCH_CFG_BYTES);
  g_file[0] = 'X';
  touch_cfg_init();
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  memcpy(g_file, before, TOUCH_CFG_BYTES);

  g_file[4] = 9u;
  touch_cfg_init();
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  memcpy(g_file, before, TOUCH_CFG_BYTES);

  g_file[5] |= 0x80u;
  touch_cfg_init();
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  memcpy(g_file, before, TOUCH_CFG_BYTES);

  g_file[6] = 4u;
  touch_cfg_init();
  CHECK(nd_touch_config()->orientation == 0u);
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  memcpy(g_file, before, TOUCH_CFG_BYTES);

  g_file[7] |= 0x80u;
  touch_cfg_init();
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  memcpy(g_file, before, TOUCH_CFG_BYTES);

  g_file[8] = 0x01u;
  g_file[9] = 0x00u; /* long_press_ms = 1: out of range */
  touch_cfg_init();
  CHECK(nd_touch_config()->long_press_ms == def.long_press_ms);
  memcpy(g_file, before, TOUCH_CFG_BYTES);

  /* Truncated buffer is rejected by unpack. */
  {
    nd_touch_config_t out;
    CHECK(touch_cfg_unpack(before, 19u, &out) != 0);
    CHECK(touch_cfg_unpack(before, TOUCH_CFG_BYTES, &out) == 0);
    CHECK(out.pinch_step == 32u);
  }

  /* Write failure: returns -1, RAM change kept. */
  reset_medium(0, 1);
  touch_cfg_init();
  g_write_fail = 1;
  nd_touch_config_defaults(&c);
  c.tap_slop = 24u;
  (void)nd_touch_config_set(&c);
  CHECK(touch_cfg_save() == -1);
  CHECK(nd_touch_config()->tap_slop == 24u);
  CHECK(g_writes == 0u);

  /* Live media: save reports success without touching the disk. */
  reset_medium(0, 0);
  touch_cfg_init();
  nd_touch_config_defaults(&c);
  c.tap_slop = 24u;
  (void)nd_touch_config_set(&c);
  w = g_writes;
  CHECK(touch_cfg_save() == 0);
  CHECK(g_writes == w);
  touch_cfg_init();
  CHECK(nd_touch_config()->tap_slop == def.tap_slop);
}

int main(void) {
  test_mapping();
  test_tap_long_drag();
  test_edges();
  test_multi();
  test_modes();
  test_config();
  test_persistence();
  if (failures != 0u) {
    fprintf(stderr, "touch-selftest: %u failures / %u checks\n",
            (unsigned)failures, (unsigned)checks);
    return 1;
  }
  printf("touch-selftest: %u checks, 0 failures\n", (unsigned)checks);
  return 0;
}
