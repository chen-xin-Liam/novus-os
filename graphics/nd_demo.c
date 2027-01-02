/**
 * Novus OS - M5 demo desktop and NovusDisplay self test.
 *
 * Two jobs in one file because they share the same widget code:
 *
 *   nd_selftest() draws on an off-screen surface and checks exact pixels,
 *   then drives the controls with synthetic events. It needs no display at
 *   all, so M5 is verifiable on a headless boot: the PASS/FAIL lines come
 *   out on COM1.
 *
 *   nd_demo_init() builds the desktop that is shown on the framebuffer,
 *   and nd_demo_tick() (timer context) polls input, routes events, and
 *   redraws only the damage rectangle. The pointer is save-under, so a
 *   mouse move costs a few hundred bytes of copying rather than a frame.
 */

#include "kernel.h"
#include "klog.h"
#include "nvgui.h"
#include "nd_theme.h"
#include "nd_dock.h"
#include "nd_hotkey.h"
#include "nd_wallpaper.h"
#include "nd_input.h"
#include "nd_ime.h"
#include "rtc.h"
#include "apps.h"
#include "session.h"
#include "nd_lang.h"
#include "media_event.h"
#include "fbcon.h"
#include "sched.h"
#include "serial.h"
#include "nwm.h"
#include "power.h"
#include "install.h"
#include "nd_icon.h"
#include "net.h"
#include "nd_notify.h"

#if CONFIG_NOVUS_GUI

/* ---- self test -------------------------------------------------------- */

static UINT32 g_pass;
static UINT32 g_fail;

#define CHECK(cond, what)              \
  do {                                 \
    if (cond) {                        \
      g_pass++;                        \
    } else {                           \
      g_fail++;                        \
      klog_emit(KLOG_ERR, "[ND] FAIL: " what);  \
    }                                  \
  } while (0)

static UINT32 pixel(nd_surface_t *s, INT32 x, INT32 y) {
  return s->px[(UINT32)y * s->stride + (UINT32)x];
}

/* ---- widget probes ---------------------------------------------------- */

static int g_probe_clicks;
static int g_probe_value;
static char g_probe_buf[16];

static void probe_ok(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  g_probe_clicks++;
}

static void probe_value(ng_ctx_t *ctx, ng_widget_t *w, INT32 v) {
  (void)ctx;
  (void)w;
  g_probe_value = v;
}

static void send_mouse(UINT8 type, UINT8 button, INT32 x, INT32 y) {
  nd_event_t ev;

  memset(&ev, 0, sizeof(ev));
  ev.type = type;
  ev.button = button;
  ev.x = (INT16)x;
  ev.y = (INT16)y;
  nd_input_push(&ev);
  ng_dispatch(&ev);
}

static void send_key(UINT32 key) {
  nd_event_t ev;

  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_KEY;
  ev.key = key;
  nd_input_push(&ev);
  ng_dispatch(&ev);
}

/* The self-test deliberately uses a heap-backed surface and synthetic input,
 * so its pixel and widget assertions do not depend on firmware graphics or
 * a physical keyboard. It exercises the same renderer and dispatcher used
 * by the visible desktop. */
void nd_selftest(void) {
  nd_surface_t s;
  ng_ctx_t    *ctx;
  ng_widget_t *win;
  ng_widget_t *btn;
  ng_widget_t *icon;
  ng_widget_t *edit;
  ng_widget_t *slider;
  ng_widget_t *list;
  ng_widget_t *tree;
  static const char *items[3] = {"alpha", "beta", "gamma"};
  static ng_tnode_t nodes[4];
  nd_rect_t item;

  g_pass = 0;
  g_fail = 0;

  if (nd_surface_create(&s, 320, 240) != 0) {
    kputs("[ND] selftest FAIL (no surface)\n");
    return;
  }

  /* clipped fill */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_fill_rect(&s, nd_rect(10, 10, 20, 10), ND_RGB(255, 0, 0));
  CHECK(pixel(&s, 10, 10) == ND_RGB(255, 0, 0), "fill start");
  CHECK(pixel(&s, 29, 19) == ND_RGB(255, 0, 0), "fill end");
  CHECK(pixel(&s, 30, 10) == ND_RGB(0, 0, 0), "fill width");
  nd_surface_set_clip(&s, nd_rect(0, 0, 50, 50));
  nd_fill_rect(&s, nd_rect(0, 0, 100, 100), ND_RGB(0, 255, 0));
  CHECK(pixel(&s, 49, 49) == ND_RGB(0, 255, 0), "clip inside");
  CHECK(pixel(&s, 60, 10) == ND_RGB(0, 0, 0), "clip outside");
  nd_surface_reset_clip(&s);

  /* Damage region. The compositor presents these rectangles one by one, so
   * the list must keep far-apart patches apart, fold overlaps, and never grow
   * past its fixed size - a timer-interrupt compositor cannot allocate. */
  {
    nd_damage_t d;
    nd_rect_t  b;
    UINT32     i;

    nd_damage_reset(&d);
    nd_damage_add(&d, nd_rect(0, 0, 32, 32));
    nd_damage_add(&d, nd_rect(900, 700, 32, 32));
    CHECK(d.n == 2u, "damage keeps far rects apart");
    CHECK(nd_damage_area(&d) == 2048u, "damage area is the sum");
    b = nd_damage_bounds(&d);
    CHECK(b.x == 0 && b.y == 0 && b.w == 932 && b.h == 732,
          "damage bounds");

    nd_damage_add(&d, nd_rect(4, 4, 8, 8)); /* inside the first */
    CHECK(d.n == 2u, "damage drops a contained rect");

    nd_damage_add(&d, nd_rect(28, 28, 12, 12)); /* touches it by 4 px */
    CHECK(d.n == 2u, "damage merges a near neighbour");
    CHECK(nd_damage_area(&d) == (UINT64)(40 * 40) + 1024u,
          "damage merged area");

    nd_damage_reset(&d);
    for (i = 0u; i < 16u; i++) { /* more patches than the list holds */
      nd_damage_add(&d, nd_rect((INT32)i * 60, (INT32)i * 40, 16, 16));
    }
    CHECK(d.n <= ND_DAMAGE_MAX, "damage list stays bounded");
    CHECK(!nd_damage_empty(&d), "damage never empties itself");
    nd_damage_reset(&d);
    CHECK(nd_damage_empty(&d), "damage resets");
  }

  /* line, circle, rounded rect */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_line(&s, 10, 100, 50, 100, ND_RGB(0, 0, 255));
  CHECK(pixel(&s, 10, 100) == ND_RGB(0, 0, 255), "line start");
  CHECK(pixel(&s, 50, 100) == ND_RGB(0, 0, 255), "line end");
  nd_fill_circle(&s, 160, 120, 20, ND_RGB(0, 255, 255));
  CHECK(pixel(&s, 160, 100) == ND_RGB(0, 255, 255), "circle top");
  CHECK(pixel(&s, 160, 99) == ND_RGB(0, 0, 0), "circle radius");
  CHECK(pixel(&s, 160, 120) == ND_RGB(0, 255, 255), "circle centre");
  nd_round_rect(&s, nd_rect(220, 60, 60, 60), 12, ND_RGB(255, 128, 0));
  CHECK(pixel(&s, 220, 60) == ND_RGB(0, 0, 0), "round corner");
  CHECK(pixel(&s, 250, 90) == ND_RGB(255, 128, 0), "round centre");

  /* alpha blend: 0xFF over 0x00 at 128/255 lands exactly on 128 */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_blend_rect(&s, nd_rect(0, 0, 10, 10), ND_RGB(255, 255, 255), 128);
  CHECK(pixel(&s, 5, 5) == ND_RGB(128, 128, 128), "alpha 50%");
  nd_blend_rect(&s, nd_rect(0, 0, 10, 10), ND_RGB(255, 255, 255), 0);
  CHECK(pixel(&s, 5, 5) == ND_RGB(128, 128, 128), "alpha 0");

  /* text: a glyph must light pixels, and advance by 6 per character */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text(&s, 10, 10, "I", ND_RGB(255, 255, 255), 1);
  CHECK(nd_text_width("AB", 1) == 12u, "text width");
  CHECK(nd_font_height(1) == 7u, "font height");
  CHECK(nd_text_width("AB", 2) == 24u, "text width 2x");
  CHECK(nd_text_width_n("AB", 2, 1) == nd_text_width("AB", 1),
        "text range width");
  CHECK(nd_text_width("A\xE4\xB8\xAD", 1) == 22u, "mixed text width");
  CHECK(nd_text_height("A\xE4\xB8\xAD", 1) == 16u, "mixed text height");
  {
    UINT32 lit = 0;
    INT32  y;
    INT32  x;
    for (y = 10; y < 10 + 16; y++) {
      for (x = 10; x < 15; x++) {
        if (pixel(&s, x, y) != ND_RGB(0, 0, 0)) {
          lit++;
        }
      }
    }
    CHECK(lit == 11u, "glyph pixels");
  }

  /* off-screen blit */
  {
    nd_surface_t src;
    if (nd_surface_create(&src, 8, 8) != 0) {
      CHECK(0, "blit surface");
    } else {
      nd_clear(&src, ND_RGB(9, 9, 9));
      nd_blit(&s, 100, 200, &src, nd_rect(0, 0, 8, 8));
      CHECK(pixel(&s, 100, 200) == ND_RGB(9, 9, 9), "blit");
      nd_surface_destroy(&src);
    }
  }

  /* Mirroring copies the picture between framebuffers that may disagree
   * about the byte order, so the conversion has to round-trip exactly. */
  {
    nd_surface_t rgb;
    nd_surface_t bgr;
    UINT32        words[4];
    nd_color_t    c = ND_RGB(0x12, 0x34, 0x56);
    UINT32        w_bgr;
    UINT32        w_rgb;
    UINT32        mirrored;

    memset(&rgb, 0, sizeof(rgb));
    memset(&bgr, 0, sizeof(bgr));
    rgb.px = words; rgb.w = 2; rgb.h = 2; rgb.stride = 2;
    rgb.fb = 1; rgb.bgr = 0; rgb.clip = nd_rect(0, 0, 2, 2);
    bgr.px = words; bgr.w = 2; bgr.h = 2; bgr.stride = 2;
    bgr.fb = 1; bgr.bgr = 1; bgr.clip = nd_rect(0, 0, 2, 2);
    w_bgr = nd_hw_pixel(&bgr, c);
    w_rgb = nd_hw_pixel(&rgb, c);
    mirrored = (w_rgb & 0xFF00FF00u) | ((w_rgb & 0x000000FFu) << 16) |
               ((w_rgb & 0x00FF0000u) >> 16);
    CHECK(w_bgr == 0xFF123456u, "bgr keeps the canonical word");
    CHECK(w_rgb == 0xFF563412u, "rgb swaps red and blue");
    CHECK(mirrored == w_bgr, "mirror conversion round-trips");
  }

  /* ---- widgets ---- */
  ctx = ng_init(&s);
  if (ctx == 0) {
    CHECK(0, "gui init");
    ng_shutdown();
    nd_surface_destroy(&s);
    kputs("[ND] selftest FAIL\n");
    return;
  }
  ng_render_all();

  g_probe_clicks = 0;
  win = ng_create(ctx->root, NG_WINDOW, 10, 10, 220, 190);
  ng_window(win, "probe", 0);
  btn = ng_create(win, NG_BUTTON, 20, 40, 90, 32);
  ng_button(btn, "OK", probe_ok);
  ng_layout();
  /* window abs (10,10); client (11,40); button abs (31,80) */
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 66, 96);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 66, 96);
  CHECK(g_probe_clicks == 1, "button click");
  CHECK(ng_focus_get() == btn, "button focus");
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 66, 96);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 66, 20);
  CHECK(g_probe_clicks == 1, "release outside");

  icon = ng_icon(ng_create(ctx->root, NG_ICON, 250, 110, 40, 40),
                NG_ICON_START, 20, probe_ok);
  ng_layout();
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 270, 130);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 270, 130);
  CHECK(g_probe_clicks == 2, "taskbar icon click");
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 270, 130);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 310, 130);
  CHECK(g_probe_clicks == 2, "icon release outside");
  icon->flags &= ~NG_WF_ENABLED;
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 270, 130);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 270, 130);
  CHECK(g_probe_clicks == 2, "disabled icon");
  ng_show(icon, 0);
  icon = ng_swatch(ng_create(ctx->root, NG_SWATCH, 250, 160, 40, 40),
                  ND_RGB(0, 100, 200), 0, probe_ok);
  ng_layout();
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 270, 180);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 270, 180);
  CHECK(g_probe_clicks == 3, "wallpaper swatch click");
  ng_show(icon, 0);

  g_probe_buf[0] = '\0';
  edit = ng_create(win, NG_TEXTBOX, 20, 90, 160, 30);
  ng_textbox(edit, g_probe_buf, sizeof(g_probe_buf), "type");
  ng_layout();
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, 40, 40 + 90 + 10);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, 40, 40 + 90 + 10);
  CHECK(ng_focus_get() == edit, "textbox focus");
  /* The edit tests exercise plain Latin input; run them in Latin
   * passthrough mode so the pinyin IME does not start a composition. */
  nd_ime_set_en(1);
  send_key('h');
  send_key('i');
  CHECK(g_probe_buf[0] == 'h' && g_probe_buf[1] == 'i' &&
            g_probe_buf[2] == '\0',
        "textbox typing");
  send_key(ND_KEY_BACK);
  CHECK(g_probe_buf[0] == 'h' && g_probe_buf[1] == '\0', "textbox backspace");
  send_key(ND_KEY_LEFT);
  send_key('X');
  CHECK(g_probe_buf[0] == 'X' && g_probe_buf[1] == 'h' &&
            g_probe_buf[2] == '\0',
        "textbox insert at caret");
  nd_ime_set_en(0); /* restore the default Chinese mode for the desktop */

  g_probe_value = -1;
  slider = ng_create(win, NG_SLIDER, 20, 130, 160, 30);
  ng_slider(slider, 0, 100, 10, probe_value);
  ng_layout();
  item = slider->abs;
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, item.x + item.w - 2,
             item.y + item.h / 2);
  CHECK(g_probe_value == 100, "slider max");
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, item.x + 8, item.y + item.h / 2);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, item.x + 8, item.y + item.h / 2);
  CHECK(g_probe_value == 0, "slider min");

  g_probe_value = -1;
  list = ng_create(ctx->root, NG_LIST, 250, 10, 60, 80);
  ng_list(list, items, 3, probe_value);
  ng_layout();
  item = list->abs;
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, item.x + 10,
             item.y + 1 + NG_ROW_H + 2);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, item.x + 10,
             item.y + 1 + NG_ROW_H + 2);
  CHECK(g_probe_value == 1, "list row");
  CHECK(list->u.list.sel == 1, "list selection");

  /* tree: row 3 is hidden behind a collapsed node 2 until it expands */
  nodes[0].text = "root";
  nodes[0].depth = 0;
  nodes[0].has_children = 1;
  nodes[0].expanded = 1;
  nodes[1].text = "child";
  nodes[1].depth = 1;
  nodes[1].has_children = 0;
  nodes[1].expanded = 0;
  nodes[2].text = "closed";
  nodes[2].depth = 1;
  nodes[2].has_children = 1;
  nodes[2].expanded = 0;
  nodes[3].text = "hidden";
  nodes[3].depth = 2;
  nodes[3].has_children = 0;
  nodes[3].expanded = 0;

  tree = ng_create(ctx->root, NG_TREE, 250, 100, 60, 130);
  ng_tree(tree, nodes, 4, probe_value);
  ng_layout();
  item = tree->abs;
  /* row 3 does not exist while "closed" is collapsed */
  send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, item.x + 40,
             item.y + 1 + 3 * NG_ROW_H + 2);
  send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, item.x + 40,
             item.y + 1 + 3 * NG_ROW_H + 2);
  CHECK(tree->u.tree.sel < 0, "tree hidden row");
  /* chevron of row 2: x = abs.x + 2 + 6 + depth(1) * 16 */
  {
    INT32 cx = item.x + 2 + 6 + 16 + 4;
    INT32 cy = item.y + 1 + 2 * NG_ROW_H + 8;
    send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, cx, cy);
    send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, cx, cy);
    CHECK(nodes[2].expanded == 1, "tree expand");
    send_mouse(ND_EV_MOUSE_DOWN, ND_BUTTON_LEFT, item.x + 40,
               item.y + 1 + 3 * NG_ROW_H + 2);
    send_mouse(ND_EV_MOUSE_UP, ND_BUTTON_LEFT, item.x + 40,
               item.y + 1 + 3 * NG_ROW_H + 2);
    CHECK(tree->u.tree.sel == 3, "tree visible row");
  }

  /* focus traversal */
  ng_focus_set(btn);
  send_key(ND_KEY_TAB);
  CHECK(ng_focus_get() == edit, "tab order");

  ng_shutdown();
  CHECK(ng_ctx_get() == 0, "selftest context released");
  {
    nd_event_t ev;
    while (nd_input_pop(&ev)) {}
  }
  nd_surface_destroy(&s);

  kputs("[ND] selftest: ");
  kputs_hex(g_pass);
  kputs(" checks passed, ");
  kputs_hex(g_fail);
  kputs(" failed\n");
  kputs(g_fail == 0u ? "[ND] selftest PASS\n" : "[ND] selftest FAIL\n");
}

/* ---- demo desktop ----------------------------------------------------- */

#ifndef ND_SELFTEST_ONLY
static int          g_demo_ready;

static char         g_status[80];
static char         g_slider_text[24];
static char         g_input[48];
static ng_widget_t *g_status_label;
static ng_widget_t *g_slider_label;

static void set_status(const char *s) {
  UINT32 i;

  for (i = 0; i + 1u < sizeof(g_status) && s[i] != '\0'; i++) {
    g_status[i] = s[i];
  }
  g_status[i] = '\0';
  if (g_status_label != 0) {
    g_status_label->u.label.text = g_status;
    ng_damage_widget(g_status_label);
  }
}

/* Public hook for a one-off status line, used by the pointer diagnosis so the
 * verdict stays on the desktop instead of vanishing with the splash. */
void nd_demo_status(const char *s) { set_status(s); }

/* A one-off strip across the top of the desktop. The status label sits in the
 * corner where a window will happily cover it, so a pointer that is missing
 * altogether also gets a bar nobody can hide, held only as long as the text
 * needs to be read. */
void nd_demo_banner(const char *text, UINT32 hold_ms) {
  nd_surface_t *c = nd_canvas();
  nd_rect_t     r;
  char          one[192];
  const char   *two = 0;
  UINT32        i = 0u;

  if (c == 0 || text == 0) {
    return;
  }
  /* Two lines, split on the first newline: a real machine reports more
   * verdicts than fit across one 1080p strip. */
  while (text[i] != '\0' && text[i] != '\n' && i + 1u < sizeof(one)) {
    one[i] = text[i];
    i++;
  }
  one[i] = '\0';
  if (text[i] == '\n') {
    two = text + i + 1u;
  }
  r = nd_rect(0, 0, c->w, (two != 0) ? 60 : 36);
  nd_blend_rect(c, r, ND_RGB(0x0B, 0x14, 0x20), 240u);
  nd_text_limit(c, 16, 8, one, (UINT32)(c->w - 32),
                ND_RGB(0xFF, 0xFF, 0xFF), 1u);
  if (two != 0) {
    nd_text_limit(c, 16, 32, two, (UINT32)(c->w - 32),
                  ND_RGB(0xFF, 0xFF, 0xFF), 1u);
  }
  nd_present(r);
  if (hold_ms != 0u) {
    nd_wait_ms(hold_ms);
  }
  nd_demo_paint(r);
  nd_present(r);
}

/* B-55: the blue screen. Windows-shaped on purpose - deep blue, big ":(", one
 * line that says what happened, the stop code, and the collecting-progress
 * line - because a fatal stop is read by a human at arm's length, and the
 * layout everybody already knows needs no explanation. Drawn with the same
 * primitive calls the boot pages use, so it works with no window manager, no
 * allocation, no font loading: a panic can happen anywhere, including inside
 * the scheduler. */
void nd_bsod(const char *code, const char *detail) {
  nd_surface_t *c = nd_canvas();
  nd_rect_t     r;
  INT32         y;
  UINT32        at = 0u;

  if (c == 0) {
    return; /* no framebuffer yet: the serial log is all there can be */
  }
  r = nd_rect(0, 0, c->w, c->h);
  nd_fill_rect(c, r, ND_RGB(0x00, 0x5A, 0xB4));
  nd_fill_rect(c, nd_rect(0, 0, c->w, 8u), ND_RGB(0x00, 0x3D, 0x7C));

  nd_text(c, 32, 40, ":(", ND_RGB(0xFF, 0xFF, 0xFF), 6u);
  nd_text_limit(c, 32, 150, "你的设备遇到问题，需要重新启动。系统已停止。",
                (UINT32)(c->w - 64), ND_RGB(0xFF, 0xFF, 0xFF), 2u);
  nd_text_limit(c, 32, 200,
                "如果这是第一次看到这个画面，请重启；重复出现说明硬件或内核有问题。",
                (UINT32)(c->w - 64), ND_RGB(0xDD, 0xEB, 0xFF), 1u);
  nd_text_limit(c, 32, 240, "我们只收集某些错误信息，然后为你重新启动。",
                (UINT32)(c->w - 64), ND_RGB(0xDD, 0xEB, 0xFF), 1u);

  nd_text(c, 32, 300, "停止代码：", ND_RGB(0xFF, 0xFF, 0xFF), 2u);
  nd_text_limit(c, 200, 302, (code != 0) ? code : "UNKNOWN",
                (UINT32)(c->w - 232), ND_RGB(0xFF, 0xFF, 0xFF), 2u);

  y = 356;
  while (detail != 0 && detail[at] != '\0' &&
         y + (INT32)(ND_CJK_H) < (INT32)c->h - 60) {
    char   line[128];
    UINT32 n = 0u;
    UINT32 max_px = (UINT32)(c->w - 64);

    while (detail[at] != '\0' && detail[at] != '\n' && n + 1u < sizeof(line)) {
      line[n++] = detail[at++];
    }
    line[n] = '\0';
    if (detail[at] == '\n') {
      at++;
    }
    nd_text_limit(c, 32, y, line, max_px, ND_RGB(0xDD, 0xEB, 0xFF), 1u);
    y += (INT32)ND_CJK_H + 4;
  }

  nd_text_limit(c, 32, (INT32)c->h - 44, "完成 0%　·　这一屏不会自行消失",
                (UINT32)(c->w - 64), ND_RGB(0xCE, 0xE1, 0xFA), 1u);
  nd_present(r);
}

static void on_apply(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  set_status("已应用设置");
  kputs("[ND] GUI: Apply pressed\n");
}

static void on_cancel(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  set_status("已取消");
}

static void on_nx(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  set_status(w->u.check.checked != 0u ? "已启用 NX 保护"
                                     : "已关闭 NX 保护");
}

static void on_slider(ng_ctx_t *ctx, ng_widget_t *w, INT32 value) {
  (void)ctx;
  (void)w;
  {
    UINT32 i = 0;
    char   tmp[12];
    UINT32 n = 0;
    UINT32 v = (UINT32)value;

    if (v == 0u) {
      tmp[n++] = '0';
    }
    while (v > 0u) {
      tmp[n++] = (char)('0' + (v % 10u));
      v /= 10u;
    }
    while (n > 0u) {
      g_slider_text[i++] = tmp[--n];
    }
    g_slider_text[i] = '\0';
  }
  if (g_slider_label != 0) {
    g_slider_label->u.label.text = g_slider_text;
    ng_damage_widget(g_slider_label);
  }
}

static void on_list(ng_ctx_t *ctx, ng_widget_t *w, INT32 row) {
  (void)ctx;
  set_status(w->u.list.items[row]);
}

static void on_tree(ng_ctx_t *ctx, ng_widget_t *w, INT32 row) {
  (void)ctx;
  set_status(w->u.tree.nodes[row].text);
}

static void on_close(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  ng_show(w, 0);
  set_status("窗口已关闭");
  kputs("[ND] GUI: window closed\n");
}

static ng_widget_t *add_label(ng_widget_t *p, INT32 x, INT32 y, const char *text,
                              nd_color_t c) {
  return ng_label(ng_create(p, NG_LABEL, x, y, 400, 16), text, c,
                  NG_TEXT_SCALE);
}

/* ---- Novus Fluent shell ----------------------------------------------- */

static ng_widget_t *g_win_demo;
static ng_widget_t *g_win_widgets;
static ng_widget_t *g_start_menu;
static ng_widget_t *g_quick;
static ng_widget_t *g_hotkey_card;
static int          g_hotkey_open;
static UINT32       g_hotkey_seen;
static char         g_hotkey_chords[ND_HOTKEY_ACTION_COUNT][40];
static ng_widget_t *g_menu;
static UINT32       g_menu_win;       /* window the title-bar menu acts on */
static ng_widget_t *g_menu_shell_win; /* shell demo window, not a WM one */
static ng_widget_t *g_clock_label;
static ng_widget_t *g_date_label;
static ng_widget_t *g_run_dot[7];
/* Shortcut tiles owned by the shell scene, so a right click on an icon opens
 * that application's own menu instead of a generic desktop list. */
static ng_widget_t *g_desktop_tiles[7];
static UINT32       g_desktop_n;
static ng_widget_t *g_start_tiles[6];
static UINT32       g_start_tile_app[6];
static UINT32       g_start_tile_n;
static UINT32       g_theme_seen;
static UINT32       g_lang_seen;
static UINT32       g_dock_seen;
static INT32        g_autohide_y;    /* current downward shift, 0 = shown */
static int          g_reopen_quick;  /* keep quick card open across dock rebuild */
static int          g_session_pending; /* 1 lock, 2 switch user, 3 logout */
static char         g_clock[8] = "00:00";
static char         g_date[12] = "----/--/--";
static char         g_search[48];
static ng_widget_t *g_notify_btn;
static int          g_notify_open;
static UINT32       g_notify_scroll;
static UINT32       g_notify_seen;

/* Taskbar running indicators follow the scheduler, not a private list:
 * an app started from the start menu lights its dot, one that exits
 * clears it. Names, not table indices - the installer moved the table. */
static const char *const g_app_names[7] = {"fileman", "taskman", "settings",
                                           "netman", "nsh", "devmgmt",
                                           "browser"};

/* The dock is one unit: 1 + 2 taskbar buttons + 6 apps + 6 run dots + 2
 * tray icons + 2 clock rows = 19, with room for the dock to grow. */
#define ND_DOCK_MAX 24

/* Shell geometry. The pill, the quick-settings card and the context-menu
 * hit regions all read these, so a change moves the drawing and the hit
 * test together. The old literals (660, H - 66, tx + 660 - 220) were
 * duplicated in three places and drifted from the widgets they described. */
#define ND_DOCK_W       660
#define ND_DOCK_H       56
#define ND_DOCK_GAP     10   /* gap between the pill and the bottom edge */
#define ND_TRAY_W       220  /* net + volume + clock cluster, right aligned */
#define ND_QUICK_W      340
#define ND_QUICK_H      596
#define ND_QUICK_GAP    8    /* gap between the card and the pill */
#define ND_QUICK_DOCK_Y 306  /* "Dock 栏" section caption */
#define ND_QUICK_ROW_Y  326  /* first dock option row; rows are 36 px apart */
#define ND_QUICK_ROW_GAP 36
#define ND_QUICK_SESSION_Y 510 /* lock / switch / logout row */
#define ND_QUICK_BTN_Y  552  /* power row below the session actions */
#define ND_QUICK_BTN_W  100
#define ND_QUICK_BTN_H  32
#define ND_QUICK_POWER  32   /* the round power icon shares the button row */

static nd_rect_t quick_power_rect(INT32 qx, INT32 qy) {
  return nd_rect(qx + ND_QUICK_W - 68, qy + ND_QUICK_BTN_Y,
                 ND_QUICK_POWER, ND_QUICK_POWER);
}

/* One scaled layout for the floating dock. Both the painter
 * (build_desktop) and the hit tester (on_menu_context) read it: keeping
 * the two on separate literals is how a resized shell ends up with a
 * right-click menu that no longer matches the icons on screen. */
typedef struct {
  INT32 x, y, w, h;     /* pill */
  INT32 gap;
  INT32 icon;           /* square icon box */
  INT32 glyph;          /* icon image / vector glyph size */
  INT32 step;           /* app icon pitch */
  INT32 app_x;          /* first app icon, relative to pill */
  INT32 start_x;
  INT32 search_x;
  INT32 tray_x;         /* right-click hit region, relative to pill */
  INT32 tray_icon_x;    /* first tray image, relative to pill */
  INT32 tray_icon;
  INT32 clock_x;
  INT32 clock_w;
  INT32 clock_h;
  INT32 notify_x;      /* bell button, right of the clock */
} nd_dock_geom_t;

/* Scale one design-space length by the interface scale and then by the
 * dock's own size preference. Every item in the pill (icon boxes, gaps,
 * tray cluster, clock) goes through this single helper, so the painter and
 * hit tester stay aligned for small/medium/large. */
static INT32 dock_s(INT32 v, INT32 permille) {
  INT32 p = ng_ui_px(v);

  p = (p * permille + 500) / 1000;
  if (v > 0 && p < 1) {
    p = 1;
  }
  return p;
}

static void dock_geom(nd_dock_geom_t *g, INT32 screen_w, INT32 screen_h) {
  const nd_dock_cfg_t *cfg = nd_dock_cfg();
  INT32 k = (INT32)nd_dock_scale();
  INT32 x;

  g->gap = dock_s(ND_DOCK_GAP, k);
  g->h = dock_s(ND_DOCK_H, k);
  g->icon = dock_s(44, k);
  g->glyph = dock_s(24, k);
  g->step = dock_s(46, k);
  g->tray_icon = dock_s(36, k);
  /* Clock text is drawn at 1x, so its box keeps the interface scale and is
   * not shrunk below what a full date string needs. */
  g->clock_w = ng_ui_px(96);
  g->clock_h = ng_ui_px(18);
  g->search_x = -1;
  g->tray_icon_x = -1;
  g->clock_x = -1;
  g->notify_x = -1;

  x = dock_s(8, k);
  g->start_x = x;
  x += g->icon + dock_s(4, k);
  if (cfg->show_search) {
    g->search_x = x;
    x += g->icon + dock_s(16, k);
  } else {
    x += dock_s(8, k);
  }
  g->app_x = x;
  x += 7 * g->step;
  if (cfg->show_tray || cfg->show_clock) {
    x += dock_s(8, k);
    g->tray_x = x;
    if (cfg->show_tray) {
      x += dock_s(8, k);
      g->tray_icon_x = x;
      x += g->tray_icon + dock_s(4, k) + g->tray_icon;
    }
    if (cfg->show_clock) {
      if (cfg->show_tray) {
        x += dock_s(12, k);
      }
      g->clock_x = x;
      x += g->clock_w;
    }
    x += dock_s(8, k);
  } else {
    g->tray_x = x;
    x += dock_s(8, k);
  }
  /* The notification bell follows the clock (Windows 11 order) and stays
   * visible even when the tray/clock components are switched off: without
   * it there would be no way to open the notification center again. */
  g->notify_x = x;
  x += g->tray_icon + dock_s(8, k);
  g->w = x + dock_s(12, k);
  if (cfg->align == ND_DOCK_ALIGN_LEFT) {
    g->x = dock_s(12, k);
  } else if (cfg->align == ND_DOCK_ALIGN_RIGHT) {
    g->x = screen_w - g->w - dock_s(12, k);
  } else {
    g->x = (screen_w - g->w) / 2;
  }
  if (g->x < 0) {
    g->x = 0;
  }
  if (g->x + g->w > screen_w) {
    g->x = screen_w - g->w;
    if (g->x < 0) {
      g->x = 0;
    }
  }
  g->y = screen_h - g->h - g->gap;
}

static ng_widget_t *g_dock[ND_DOCK_MAX];
static nd_rect_t   g_dock_base[ND_DOCK_MAX];
static INT32       g_dock_n;
/* Everything that belongs to the dock: the floating pill, six app icons,
 * their running dots, the start and search buttons, the network and volume
 * glyphs, and the two clock rows. They are built as siblings of the desktop
 * root with absolute rectangles (that is how the shell lays out), so moving
 * the dock means moving all of them by the same offset - which is exactly
 * what the boot slide-in and the shutdown slide-out do. The positions are
 * remembered as built, so a shift is always relative to the resting place
 * and never accumulates drift across frames. */
static void dock_add(ng_widget_t *w) {
  if (w == 0 || g_dock_n >= ND_DOCK_MAX) {
    return;
  }
  g_dock[g_dock_n] = w;
  g_dock_base[g_dock_n] = w->rect;
  g_dock_n++;
}

/* The RTC is optional: without one the taskbar just keeps the placeholder. */
static void clock_refresh(void) {
  UINT8  h = 0;
  UINT8  m = 0;
  UINT16 y = 0;
  UINT8  mo = 0;
  UINT8  d = 0;
  char   buf[8];
  char   dstr[12];
  UINT32 i;
  int    changed = 0;

  if (rtc_now(&h, &m)) {
    buf[0] = (char)('0' + (h / 10u) % 10u);
    buf[1] = (char)('0' + h % 10u);
    buf[2] = ':';
    buf[3] = (char)('0' + (m / 10u) % 10u);
    buf[4] = (char)('0' + m % 10u);
    buf[5] = '\0';
    for (i = 0; i < sizeof(g_clock); i++) {
      if (g_clock[i] != buf[i]) {
        changed = 1;
      }
      g_clock[i] = buf[i];
      if (buf[i] == '\0') {
        break;
      }
    }
  }
  /* The second line mirrors Windows 11: year/month/day, right aligned,
   * dimmed against the time above it. */
  if (rtc_now_date(&y, &mo, &d)) {
    UINT32 n = 0;
    UINT32 k;

    for (k = 0; k < 4u; k++) {
      UINT32 div = 1000u;

      if (k == 1u) {
        div = 100u;
      } else if (k == 2u) {
        div = 10u;
      } else if (k == 3u) {
        div = 1u;
      }
      dstr[n++] = (char)('0' + (y / div) % 10u);
    }
    dstr[n++] = '/';
    dstr[n++] = (char)('0' + (mo / 10u) % 10u);
    dstr[n++] = (char)('0' + mo % 10u);
    dstr[n++] = '/';
    dstr[n++] = (char)('0' + (d / 10u) % 10u);
    dstr[n++] = (char)('0' + d % 10u);
    dstr[n] = '\0';
    for (i = 0; i < sizeof(g_date); i++) {
      if (g_date[i] != dstr[i]) {
        changed = 1;
      }
      g_date[i] = dstr[i];
      if (dstr[i] == '\0') {
        break;
      }
    }
  }
  if (!changed) {
    return;
  }
  if (g_clock_label != 0) {
    ng_damage_widget(g_clock_label);
  }
  if (g_date_label != 0) {
    ng_damage_widget(g_date_label);
  }
}

static void running_refresh(void) {
  UINT32 i;

  for (i = 0; i < 7u; i++) {
    if (g_run_dot[i] != 0) {
      ng_show(g_run_dot[i], sched_find_name(g_app_names[i]) != 0);
    }
  }
}

/* ---- taskbar status icons --------------------------------------------- */

/* Nothing in the tree drives a speaker yet (there is no AC'97 / HDA
 * driver), so the level is the shell's own state: 0 is muted, 1..3 is the
 * number of arcs the icon draws. Clicking the taskbar icon steps it, which
 * keeps the picture honest about what the setting actually is. */
static UINT32       g_volume = 2u;
static ng_widget_t *g_start_btn;
static ng_widget_t *g_net_icon_w;
static ng_widget_t *g_vol_icon_w;
static char         g_net_icon_name[16] = "";
static char         g_vol_icon_name[16] = "";

/* Which picture describes the link right now: Wi-Fi arcs on an associated
 * wireless link, a monitor with its cable on a wired one, and the crossed
 * globe whenever there is nothing usable underneath. */
static const char *net_icon_name(void) {
  netdev_t *d = net_active();

  if (d == 0) {
    return "wifi-off";
  }
  if (d->state != NET_STATE_UP || net_dhcp_state() != NET_DHCP_BOUND) {
    return "wifi-off";
  }
  if (d->link == NET_LINK_WIFI) {
    return "wifi";
  }
  return "net-wired";
}

static const char *volume_icon_name(void) {
  switch (g_volume) {
    case 0: return "volume-mute";
    case 1: return "volume-1";
    case 2: return "volume-2";
    default: return "volume-3";
  }
}

static int same_name(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static void copy_name(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;

  while (src[i] != '\0' && i + 1u < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

/* ---- start menu search --------------------------------------------------
 *
 * The card's search box had nothing behind it: it took a click and a caret,
 * and no code ever read the buffer, so "搜索应用、设置与文件" was a promise the
 * shell did not keep. Every app entry the card offers registers here with the
 * name a user would type; a query disables the entries that do not match.
 *
 * Disabling rather than hiding is deliberate: the grid keeps its layout, so a
 * match stays where the user already knows it is instead of the whole card
 * reshuffling under the pointer while they are still typing. */
#define MENU_SEARCH_MAX 16
typedef struct {
  ng_widget_t *w;
  const char  *name;
  const char  *name_en;
} menu_entry_t;

static menu_entry_t g_menu_entries[MENU_SEARCH_MAX];
static UINT32       g_menu_entry_n;
static char         g_menu_query_seen[48];
/* The box and the "已固定" caption: Enter in the box launches the first
 * match, and the caption says so when the query matches nothing - the grid
 * stays in place (greyed) either way, so without that line an all-grey card
 * reads as "the launcher lost my apps" rather than "nothing matched". */
static ng_widget_t *g_search_box;
static ng_widget_t *g_menu_section;

static void menu_entry_add(ng_widget_t *w, const char *name,
                           const char *name_en) {
  if (w == 0 || name == 0 || g_menu_entry_n >= MENU_SEARCH_MAX) {
    return;
  }
  g_menu_entries[g_menu_entry_n].w = w;
  g_menu_entries[g_menu_entry_n].name = name;
  g_menu_entries[g_menu_entry_n].name_en = name_en;
  g_menu_entry_n++;
}

/* Case-insensitive substring, so "files" finds "文件管理器"? no - it finds the
 * Latin names the card carries ("Novus", "Live"), and a UTF-8 needle matches
 * byte for byte, which is what a Chinese app name wants. */
static int text_has(const char *hay, const char *needle) {
  UINT32 i;

  if (needle[0] == '\0') {
    return 1;
  }
  for (i = 0; hay[i] != '\0'; i++) {
    UINT32 j = 0;

    while (hay[i + j] != '\0' && needle[j] != '\0') {
      char a = hay[i + j];
      char b = needle[j];

      if (a >= 'A' && a <= 'Z') {
        a = (char)(a - 'A' + 'a');
      }
      if (b >= 'A' && b <= 'Z') {
        b = (char)(b - 'A' + 'a');
      }
      if (a != b) {
        break;
      }
      j++;
    }
    if (needle[j] == '\0') {
      return 1;
    }
  }
  return 0;
}

/* Apply the box's text to the entries, but only when it actually changed: this
 * runs from the idle hook, and ng_set_enabled() damages a widget on every
 * call. */
static void menu_section_refresh(UINT32 matches) {
  if (g_menu_section == 0) {
    return;
  }
  if (g_search[0] != '\0' && matches == 0u) {
    ng_set_label_text(g_menu_section, ND_L("没有匹配的应用", "No matching apps"));
  } else {
    ng_set_label_text(g_menu_section, ND_L("已固定", "Pinned"));
  }
}

/* Enter in the search box launches what the query matched - the click a user
 * would have made on that tile, without moving the pointer. The tile's own
 * action closes the card through launch(). */
static void on_menu_search_enter(ng_ctx_t *ctx, ng_widget_t *w) {
  UINT32 i;

  (void)ctx;
  (void)w;
  if (g_search[0] == '\0') {
    return;
  }
  for (i = 0; i < g_menu_entry_n; i++) {
    if ((g_menu_entries[i].w->flags & NG_WF_ENABLED) == 0u) {
      continue;
    }
    if (text_has(g_menu_entries[i].name, g_search) ||
        text_has(g_menu_entries[i].name_en, g_search)) {
      (void)ng_fire(g_menu_entries[i].w);
      return;
    }
  }
}

static void menu_search_apply(void) {
  UINT32 i;
  UINT32 matches = 0u;

  /* A query belongs to the visit, not to the box. The card closed with the
   * text still in it and reopened filtered: three apps greyed out and a
   * half-typed word nobody asked to keep, which reads as the launcher having
   * lost them. While the card is off screen, forget the query and put every
   * entry back, so the next open shows the launcher whole. */
  if (g_start_menu == 0 ||
      (g_start_menu->flags & NG_WF_VISIBLE) == 0u) {
    if (g_menu_query_seen[0] != '\0' || g_search[0] != '\0') {
      g_menu_query_seen[0] = '\0';
      g_search[0] = '\0';
      for (i = 0; i < g_menu_entry_n; i++) {
        ng_set_enabled(g_menu_entries[i].w, 1);
      }
      menu_section_refresh(0u);
    }
    return;
  }
  if (same_name(g_search, g_menu_query_seen)) {
    return;
  }
  copy_name(g_menu_query_seen, sizeof(g_menu_query_seen), g_search);
  for (i = 0; i < g_menu_entry_n; i++) {
    int hit = text_has(g_menu_entries[i].name, g_search) ||
              text_has(g_menu_entries[i].name_en, g_search);

    ng_set_enabled(g_menu_entries[i].w, hit);
    if (hit) {
      matches++;
    }
  }
  menu_section_refresh(matches);
}

/* The quick-settings card states the same two facts the icons do, so the
 * icons never claim something the card contradicts. */
static char         g_status_text[64] = "";
static ng_widget_t *g_status_label;

static UINT32 put_text(char *dst, UINT32 n, UINT32 cap, const char *src) {
  while (*src != '\0' && n + 1u < cap) {
    dst[n++] = *src++;
  }
  dst[n] = '\0';
  return n;
}

static UINT32 put_char(char *dst, UINT32 n, UINT32 cap, char c) {
  if (n + 1u < cap) {
    dst[n++] = c;
    dst[n] = '\0';
  }
  return n;
}

static void status_text_refresh(const char *net_name, const char *vol_name) {
  char  buf[64];
  UINT32 n = 0;

  buf[0] = '\0';
  if (same_name(net_name, "wifi")) {
    n = put_text(buf, n, sizeof(buf), "网络：Wi-Fi 已连接");
  } else if (same_name(net_name, "net-wired")) {
    n = put_text(buf, n, sizeof(buf), "网络：有线已连接");
  } else {
    n = put_text(buf, n, sizeof(buf), "网络：未连接");
  }
  n = put_text(buf, n, sizeof(buf), "  |  ");
  if (same_name(vol_name, "volume-mute")) {
    n = put_text(buf, n, sizeof(buf), "音量：静音");
  } else {
    char digit = (char)('0' + (char)g_volume);

    n = put_text(buf, n, sizeof(buf), "音量：");
    n = put_char(buf, n, sizeof(buf), digit);
    (void)n;
  }
  if (same_name(g_status_text, buf)) {
    return;
  }
  copy_name(g_status_text, sizeof(g_status_text), buf);
  if (g_status_label != 0) {
    ng_damage_widget(g_status_label);
  }
}

static void status_refresh(void) {
  const char *nn = net_icon_name();
  const char *vn = volume_icon_name();
  UINT32      icon_px = (UINT32)ng_ui_px(20);

  if (!same_name(g_net_icon_name, nn)) {
    copy_name(g_net_icon_name, sizeof(g_net_icon_name), nn);
    if (g_net_icon_w != 0) {
      ng_icon_image(g_net_icon_w, nd_icon_get(g_net_icon_name, icon_px));
      ng_damage_widget(g_net_icon_w);
    }
  }
  if (!same_name(g_vol_icon_name, vn)) {
    copy_name(g_vol_icon_name, sizeof(g_vol_icon_name), vn);
    if (g_vol_icon_w != 0) {
      ng_icon_image(g_vol_icon_w, nd_icon_get(g_vol_icon_name, icon_px));
      ng_damage_widget(g_vol_icon_w);
    }
  }
  status_text_refresh(g_net_icon_name, g_vol_icon_name);
}

/* ---- notification center overlay --------------------------------------- */

#define ND_NOTIFY_PANEL_W  360
#define ND_NOTIFY_PANEL_H  456
#define ND_NOTIFY_TOAST_W  356
#define ND_NOTIFY_TOAST_H  92
#define ND_NOTIFY_ROW_H    72
#define ND_NOTIFY_ROW_PITCH 76

static UINT32 notify_append_u32(char *buf, UINT32 n, UINT32 cap, UINT32 v) {
  char tmp[12];
  UINT32 k = 0;

  do {
    tmp[k++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u && k < sizeof(tmp));
  while (k > 0u && n + 1u < cap) {
    buf[n++] = tmp[--k];
  }
  if (n < cap) {
    buf[n] = 0;
  }
  return n;
}

static UINT32 notify_append_text(char *buf, UINT32 n, UINT32 cap,
                                 const char *text) {
  while (text != 0 && *text != 0 && n + 1u < cap) {
    buf[n++] = *text++;
  }
  if (n < cap) {
    buf[n] = 0;
  }
  return n;
}

static nd_surface_t *notify_surface(void) {
  ng_ctx_t *ctx = ng_ctx_get();

  if (ctx != 0 && ctx->surf != 0) {
    return ctx->surf;
  }
  return nd_canvas() != 0 ? nd_canvas() : nd_screen();
}

static nd_rect_t notify_panel_rect(nd_surface_t *s) {
  INT32 w = ND_NOTIFY_PANEL_W;
  INT32 h = ND_NOTIFY_PANEL_H;
  INT32 x;
  INT32 y;

  if (w > s->w - 16) {
    w = s->w - 16;
  }
  if (w < 240) {
    w = s->w - 8;
  }
  if (h > s->h - 72) {
    h = s->h - 72;
  }
  if (h < 300) {
    h = s->h - 16;
  }
  x = s->w - w - 12;
  if (x < 6) {
    x = 6;
  }
  y = 56;
  if (y + h > s->h - 12) {
    y = s->h - h - 12;
  }
  if (y < 8) {
    y = 8;
  }
  return nd_rect(x, y, w, h);
}

static nd_rect_t notify_toast_rect(nd_surface_t *s) {
  INT32 w = ND_NOTIFY_TOAST_W;
  INT32 x;

  if (w > s->w - 24) {
    w = s->w - 24;
  }
  x = s->w - w - 12;
  if (x < 6) {
    x = 6;
  }
  return nd_rect(x, 56, w, ND_NOTIFY_TOAST_H);
}

static UINT32 notify_visible_rows(nd_rect_t r) {
  INT32 rows = (r.h - 96 - 52) / ND_NOTIFY_ROW_PITCH;

  if (rows > 4) {
    rows = 4;
  }
  if (rows < 1) {
    rows = 1;
  }
  return (UINT32)rows;
}

static nd_rect_t notify_close_rect(nd_rect_t r) {
  return nd_rect(r.x + r.w - 42, r.y + 12, 30, 24);
}

static nd_rect_t notify_readall_rect(nd_rect_t r) {
  return nd_rect(r.x + 14, r.y + 56, 96, 26);
}

static nd_rect_t notify_clear_rect(nd_rect_t r) {
  return nd_rect(r.x + 116, r.y + 56, 96, 26);
}

static nd_rect_t notify_prev_rect(nd_rect_t r) {
  return nd_rect(r.x + 14, r.y + r.h - 38, 72, 24);
}

static nd_rect_t notify_next_rect(nd_rect_t r) {
  return nd_rect(r.x + r.w - 86, r.y + r.h - 38, 72, 24);
}

static nd_rect_t notify_row_rect(nd_rect_t r, UINT32 i) {
  return nd_rect(r.x + 10, r.y + 96 + (INT32)i * ND_NOTIFY_ROW_PITCH,
                 r.w - 20, ND_NOTIFY_ROW_H);
}

static nd_rect_t notify_toast_close_rect(nd_rect_t r) {
  return nd_rect(r.x + r.w - 30, r.y + 8, 22, 22);
}

static void notify_damage_all(void) {
  nd_surface_t *s = notify_surface();

  if (s == 0) {
    return;
  }
  {
    nd_rect_t r = notify_panel_rect(s);

    ng_damage(nd_rect(r.x - 8, r.y - 8, r.w + 16, r.h + 16));
  }
  {
    nd_rect_t t = notify_toast_rect(s);

    ng_damage(nd_rect(t.x - 8, t.y - 8, t.w + 16, t.h + 16));
  }
}

static void notify_set_open(int open) {
  if (open != 0) {
    open = 1;
  }
  if (g_notify_open == open) {
    return;
  }
  g_notify_open = open;
  if (open != 0) {
    g_notify_scroll = 0u;
  }
  notify_damage_all();
}

static void on_notify(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  if (g_start_menu != 0) {
    ng_show(g_start_menu, 0);
  }
  if (g_quick != 0) {
    ng_show(g_quick, 0);
  }
  notify_set_open(g_notify_open == 0);
}

static void notify_draw_button(nd_surface_t *s, nd_rect_t r, const char *text,
                               int accent, int enabled,
                               const ng_theme_t *t) {
  nd_color_t bg = accent ? t->accent : t->ctrl_bg;
  nd_color_t fg = accent ? t->accent_text : t->text;
  UINT32 tw;
  UINT32 th;

  if (!enabled) {
    fg = t->text_dim;
  }
  nd_round_rect(s, r, 6, bg);
  nd_round_frame(s, r, 6, 1, t->ctrl_border);
  tw = nd_text_width(text, 1u);
  th = nd_text_height(text, 1u);
  nd_text_limit(s, r.x + (INT32)(r.w - (INT32)tw) / 2,
                r.y + (INT32)(r.h - (INT32)th) / 2, text,
                (UINT32)(r.w > 8 ? r.w - 8 : 1), fg, 1u);
}

static void notify_draw_bell_badge(nd_surface_t *s, const ng_theme_t *t) {
  UINT32 unread;
  INT32 bx;
  INT32 by;
  char text[4];
  UINT32 tw;

  if (g_notify_btn == 0 || (g_notify_btn->flags & NG_WF_VISIBLE) == 0u) {
    return;
  }
  unread = nd_notify_unread();
  if (unread == 0u) {
    return;
  }
  bx = g_notify_btn->abs.x + g_notify_btn->abs.w - 10;
  by = g_notify_btn->abs.y + 9;
  nd_fill_circle(s, bx, by, 8, t->accent);
  if (unread > 9u) {
    text[0] = '9';
    text[1] = '+';
    text[2] = 0;
  } else {
    text[0] = (char)('0' + unread);
    text[1] = 0;
  }
  tw = nd_text_width(text, 1u);
  nd_text(s, bx - (INT32)tw / 2, by - 4, text, t->accent_text, 1u);
}

static void notify_draw_toast(nd_surface_t *s, const ng_theme_t *t,
                              nd_rect_t clip) {
  const nd_notify_popup_t *p = nd_notify_popup_at(0);
  nd_rect_t r;
  char tbuf[8];
  const char *app;
  UINT32 popups;

  if (p == 0 || g_notify_open) {
    return;
  }
  r = notify_toast_rect(s);
  if (!nd_rect_intersect(r, clip).w) {
    return;
  }
  nd_shadow_fluent(s, r, 3);
  nd_round_rect(s, r, 10, t->win_bg);
  nd_round_frame(s, r, 10, 1, t->win_border);
  nd_round_rim(s, r, 10, 150u, 40u);
  nd_round_rect(s, nd_rect(r.x + 1, r.y + 10, 4, r.h - 20), 2, t->accent);

  app = ND_L(nd_notify_app_zh(p->app), nd_notify_app_en(p->app));
  nd_notify_format_time(p->time_hm, tbuf);
  nd_text_limit(s, r.x + 16, r.y + 10, app, (UINT32)(r.w - 92), t->accent, 1u);
  nd_text(s, r.x + r.w - 78, r.y + 10, tbuf, t->text_dim, 1u);
  notify_draw_button(s, notify_toast_close_rect(r), "X", 0, 1, t);
  nd_text_limit(s, r.x + 16, r.y + 28, p->title, (UINT32)(r.w - 32),
                t->text, 1u);
  nd_text_limit(s, r.x + 16, r.y + 48, p->body, (UINT32)(r.w - 32),
                t->text_dim, 1u);
  popups = nd_notify_popup_count();
  if (popups > 1u) {
    char more[24];
    UINT32 n = 0;

    n = notify_append_text(more, n, sizeof(more), ND_L("还有 ", "+"));
    n = notify_append_u32(more, n, sizeof(more), popups - 1u);
    (void)notify_append_text(more, n, sizeof(more), ND_L(" 条通知", " more"));
    nd_text(s, r.x + r.w - 112, r.y + 68, more, t->text_dim, 1u);
  }
}

static void notify_draw_panel(nd_surface_t *s, const ng_theme_t *t,
                              nd_rect_t clip) {
  nd_rect_t r;
  UINT32 rows;
  UINT32 count;
  UINT32 unread;
  UINT32 total_pages;
  UINT32 page;
  char line[64];
  UINT32 n;
  UINT32 i;
  int have = 0;

  if (!g_notify_open) {
    return;
  }
  r = notify_panel_rect(s);
  if (!nd_rect_intersect(r, clip).w) {
    return;
  }
  nd_shadow_fluent(s, r, 4);
  nd_round_rect(s, r, 12, t->win_bg);
  nd_round_frame(s, r, 12, 1, t->win_border);
  nd_round_rim(s, r, 12, 170u, 50u);

  nd_text_limit(s, r.x + 16, r.y + 14, ND_L("通知中心", "Notification center"),
                (UINT32)(r.w - 64), t->text, 1u);
  notify_draw_button(s, notify_close_rect(r), "X", 0, 1, t);

  count = nd_notify_history_count();
  unread = nd_notify_unread();
  rows = notify_visible_rows(r);
  total_pages = (count + rows - 1u) / rows;
  if (total_pages == 0u) {
    total_pages = 1u;
  }
  if (g_notify_scroll >= count) {
    g_notify_scroll = count > 0u ? ((count - 1u) / rows) * rows : 0u;
  }
  page = g_notify_scroll / rows + 1u;

  n = 0;
  n = notify_append_text(line, n, sizeof(line), ND_L("未读 ", "Unread "));
  n = notify_append_u32(line, n, sizeof(line), unread);
  n = notify_append_text(line, n, sizeof(line), ND_L(" 条 · 历史 ", " · history "));
  n = notify_append_u32(line, n, sizeof(line), count);
  n = notify_append_text(line, n, sizeof(line), ND_L(" / 32", " / 32"));
  nd_text_limit(s, r.x + 16, r.y + 36, line, (UINT32)(r.w - 32),
                t->text_dim, 1u);

  notify_draw_button(s, notify_readall_rect(r), ND_L("全部已读", "Read all"),
                     unread > 0u, unread > 0u, t);
  notify_draw_button(s, notify_clear_rect(r), ND_L("清空历史", "Clear"),
                     count > 0u, count > 0u, t);

  for (i = 0u; i < rows; i++) {
    UINT32 idx = g_notify_scroll + i;
    const nd_notify_t *item = nd_notify_history_get(idx);
    nd_rect_t rr;
    char tbuf[8];
    const char *app;

    if (item == 0) {
      break;
    }
    have = 1;
    rr = notify_row_rect(r, i);
    nd_round_rect(s, rr, 8, item->read != 0u ? t->ctrl_bg : t->ctrl_hover);
    if (item->read == 0u) {
      nd_round_rect(s, nd_rect(rr.x + 6, rr.y + 10, 3, rr.h - 20), 2,
                    t->accent);
    }
    app = ND_L(nd_notify_app_zh(item->app), nd_notify_app_en(item->app));
    nd_notify_format_time(item->time_hm, tbuf);
    nd_text_limit(s, rr.x + 16, rr.y + 8, app, (UINT32)(rr.w - 86),
                  item->read != 0u ? t->text_dim : t->accent, 1u);
    nd_text(s, rr.x + rr.w - 64, rr.y + 8, tbuf, t->text_dim, 1u);
    nd_text_limit(s, rr.x + 16, rr.y + 27, item->title,
                  (UINT32)(rr.w - 28), item->read != 0u ? t->text_dim : t->text,
                  1u);
    nd_text_limit(s, rr.x + 16, rr.y + 46, item->body,
                  (UINT32)(rr.w - 28), t->text_dim, 1u);
  }
  if (!have) {
    nd_text_limit(s, r.x + 16, r.y + 174, ND_L("暂无通知", "No notifications"),
                  (UINT32)(r.w - 32), t->text_dim, 1u);
    nd_text_limit(s, r.x + 16, r.y + 198,
                  ND_L("应用发送的通知会记录在这里",
                       "Notifications from apps appear here"),
                  (UINT32)(r.w - 32), t->text_dim, 1u);
    nd_text_limit(s, r.x + 16, r.y + 222,
                  ND_L("权限可在 设置 → 通知 中单独管控",
                       "Manage per-app permissions in Settings > Notifications"),
                  (UINT32)(r.w - 32), t->text_dim, 1u);
  }

  notify_draw_button(s, notify_prev_rect(r), ND_L("上页", "Prev"), 0,
                     g_notify_scroll > 0u, t);
  notify_draw_button(s, notify_next_rect(r), ND_L("下页", "Next"), 0,
                     g_notify_scroll + rows < count, t);
  {
    char pbuf[24];
    UINT32 pn = 0;

    pn = notify_append_u32(pbuf, pn, sizeof(pbuf), page);
    pn = notify_append_text(pbuf, pn, sizeof(pbuf), " / ");
    (void)notify_append_u32(pbuf, pn, sizeof(pbuf), total_pages);
    nd_text(s, r.x + (r.w - (INT32)nd_text_width(pbuf, 1u)) / 2,
            r.y + r.h - 34, pbuf, t->text_dim, 1u);
  }
}

static void notify_overlay_paint(nd_rect_t clip) {
  ng_ctx_t *ctx;
  nd_surface_t *s;
  nd_rect_t c;

  if (!g_demo_ready) {
    return;
  }
  ctx = ng_ctx_get();
  if (ctx == 0 || ctx->surf == 0) {
    return;
  }
  s = ctx->surf;
  c = nd_rect_intersect(clip, nd_rect(0, 0, s->w, s->h));
  if (c.w <= 0 || c.h <= 0) {
    return;
  }
  nd_surface_set_clip(s, c);
  notify_draw_bell_badge(s, &ctx->theme);
  if (g_notify_open) {
    notify_draw_panel(s, &ctx->theme, c);
  } else {
    notify_draw_toast(s, &ctx->theme, c);
  }
  nd_surface_reset_clip(s);
}

int nd_demo_overlay_hit(INT32 x, INT32 y) {
  nd_surface_t *s;

  if (!g_demo_ready) {
    return 0;
  }
  if (g_notify_btn != 0 && (g_notify_btn->flags & NG_WF_VISIBLE) != 0u &&
      nd_rect_contains(g_notify_btn->abs, x, y)) {
    return 1;
  }
  s = notify_surface();
  if (s == 0) {
    return 0;
  }
  if (g_notify_open) {
    return nd_rect_contains(notify_panel_rect(s), x, y);
  }
  if (nd_notify_popup_count() > 0u) {
    return nd_rect_contains(notify_toast_rect(s), x, y);
  }
  return 0;
}

/* Handle mouse events over the custom overlay. Returns 1 when consumed. */
static int notify_handle_mouse(const nd_event_t *ev) {
  nd_surface_t *s = notify_surface();

  if (!g_demo_ready || s == 0) {
    return 0;
  }
  if (ev->type != ND_EV_MOUSE_MOVE && ev->type != ND_EV_MOUSE_DOWN &&
      ev->type != ND_EV_MOUSE_UP) {
    return 0;
  }
  if (g_notify_open) {
    nd_rect_t r = notify_panel_rect(s);

    if (!nd_rect_contains(r, ev->x, ev->y)) {
      return 0;
    }
    if (ev->type == ND_EV_MOUSE_DOWN) {
      if (nd_rect_contains(notify_close_rect(r), ev->x, ev->y)) {
        notify_set_open(0);
        return 1;
      }
      if (nd_rect_contains(notify_readall_rect(r), ev->x, ev->y)) {
        (void)nd_notify_mark_all_read();
        notify_damage_all();
        return 1;
      }
      if (nd_rect_contains(notify_clear_rect(r), ev->x, ev->y)) {
        nd_notify_clear_history();
        g_notify_scroll = 0u;
        notify_damage_all();
        return 1;
      }
      if (nd_rect_contains(notify_prev_rect(r), ev->x, ev->y)) {
        UINT32 rows = notify_visible_rows(r);

        if (g_notify_scroll >= rows) {
          g_notify_scroll -= rows;
        } else {
          g_notify_scroll = 0u;
        }
        notify_damage_all();
        return 1;
      }
      if (nd_rect_contains(notify_next_rect(r), ev->x, ev->y)) {
        UINT32 rows = notify_visible_rows(r);
        UINT32 count = nd_notify_history_count();

        if (g_notify_scroll + rows < count) {
          g_notify_scroll += rows;
          notify_damage_all();
        }
        return 1;
      }
      {
        UINT32 rows = notify_visible_rows(r);
        UINT32 i;

        for (i = 0u; i < rows; i++) {
          if (nd_rect_contains(notify_row_rect(r, i), ev->x, ev->y)) {
            const nd_notify_t *item =
                nd_notify_history_get(g_notify_scroll + i);

            if (item != 0) {
              (void)nd_notify_mark_read(item->id);
              notify_damage_all();
            }
            return 1;
          }
        }
      }
    }
    return 1;
  }
  if (nd_notify_popup_count() > 0u) {
    nd_rect_t t = notify_toast_rect(s);

    if (!nd_rect_contains(t, ev->x, ev->y)) {
      return 0;
    }
    if (ev->type == ND_EV_MOUSE_DOWN) {
      const nd_notify_popup_t *p = nd_notify_popup_at(0);

      if (nd_rect_contains(notify_toast_close_rect(t), ev->x, ev->y)) {
        nd_notify_popup_dismiss();
        notify_damage_all();
        return 1;
      }
      if (p != 0) {
        (void)nd_notify_mark_read(p->id);
      }
      nd_notify_popup_dismiss();
      notify_set_open(1);
      notify_damage_all();
      return 1;
    }
    return 1;
  }
  return 0;
}

/* Auto-hide: when enabled, the pill slides down by its own height and
 * leaves only its top lip at the bottom edge. Moving the pointer into the
 * bottom trigger band or having the start menu / quick settings open brings
 * it back. Movement is stepped one small increment per 100 Hz tick, using
 * nd_dock_shift so paint damage and the built-in boot/shutdown slide share
 * the same resting-position bookkeeping. */
static void dock_autohide_tick(void) {
  const nd_dock_cfg_t *cfg = nd_dock_cfg();
  nd_surface_t *s;
  nd_dock_geom_t dg;
  INT32 px = 0;
  INT32 py = 0;
  INT32 target;
  INT32 step;

  if (!cfg->auto_hide) {
    if (g_autohide_y != 0) {
      g_autohide_y = 0;
      nd_dock_shift(0);
    }
    return;
  }
  s = nd_screen();
  if (s == 0) {
    return;
  }
  dock_geom(&dg, s->w, s->h);
  nd_cursor_get(&px, &py);
  target = dg.h;
  if ((g_start_menu != 0 && (g_start_menu->flags & NG_WF_VISIBLE) != 0u) ||
      (g_quick != 0 && (g_quick->flags & NG_WF_VISIBLE) != 0u) ||
      (g_hotkey_card != 0 &&
       (g_hotkey_card->flags & NG_WF_VISIBLE) != 0u) ||
      g_notify_open ||
      /* The cursor is clamped to h - cursor_height, so an 8 px band at the
       * very bottom is unreachable; use a finger-friendly edge zone. */
      py >= s->h - ng_ui_px(40) ||
      (px >= dg.x && px < dg.x + dg.w && py >= dg.y)) {
    target = 0;
  }
  if (g_autohide_y == target) {
    return;
  }
  step = dg.h / 6;
  if (step < 1) {
    step = 1;
  }
  if (g_autohide_y < target) {
    g_autohide_y += step;
    if (g_autohide_y > target) {
      g_autohide_y = target;
    }
  } else {
    g_autohide_y -= step;
    if (g_autohide_y < target) {
      g_autohide_y = target;
    }
  }
  nd_dock_shift(g_autohide_y);
}

/* ---- media hotplug toast ---------------------------------------------- */

static char   g_media_title[64];
static char   g_media_line1[128];
static char   g_media_line2[128];
static UINT32 g_media_tone; /* 0 normal, 1 warning, 2 error */
static UINT64 g_media_until;
static int    g_media_toast_visible;

static UINTN media_txt(char *dst, UINTN n, UINTN cap, const char *s) {
  if (s != NULL) {
    while (*s != '\0' && n + 1u < cap) {
      dst[n++] = *s++;
    }
  }
  if (cap > 0u) {
    dst[n] = '\0';
  }
  return n;
}

static void media_copy(char *dst, UINTN cap, const char *src) {
  UINTN n = 0;

  if (dst == NULL || cap == 0u) {
    return;
  }
  if (src != NULL) {
    while (n + 1u < cap && src[n] != '\0') {
      dst[n] = src[n];
      n++;
    }
  }
  dst[n] = '\0';
}

static nd_rect_t media_toast_rect(nd_surface_t *s) {
  INT32 w = 420;

  if (s == NULL) {
    return nd_rect(0, 0, 0, 0);
  }
  if (s->w < w + 36) {
    w = s->w - 16;
  }
  if (w < 200) {
    w = 200;
  }
  return nd_rect(s->w - w - 18, 160, w, 94);
}

static void media_toast_damage(void) {
  nd_surface_t *s = nd_canvas();

  if (s != NULL && g_demo_ready) {
    ng_damage(media_toast_rect(s));
  }
}

static void media_toast_set(const media_event_t *ev) {
  UINTN n = 0;
  UINT64 hold = 500u; /* 5 s at 100 Hz */

  g_media_title[0] = '\0';
  g_media_line1[0] = '\0';
  g_media_line2[0] = '\0';
  g_media_tone = 0u;
  if (ev->kind == MEDIA_EVT_MOUNTED) {
    if (ev->readonly != 0u) {
      media_copy(g_media_title, sizeof(g_media_title),
                 ND_L("存储设备已挂载（只读）", "Storage mounted (read-only)"));
      g_media_tone = 1u;
      n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->path);
      if (ev->fstype[0] != '\0') {
        n = media_txt(g_media_line1, n, sizeof(g_media_line1), " · ");
        n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->fstype);
      }
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("介质写保护，已按只读挂载，不会写入数据",
                      "Medium is write-protected; mounted read-only"));
    } else {
      media_copy(g_media_title, sizeof(g_media_title),
                 ND_L("存储设备已挂载", "Storage mounted"));
      n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->path);
      if (ev->fstype[0] != '\0') {
        n = media_txt(g_media_line1, n, sizeof(g_media_line1), " · ");
        n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->fstype);
      }
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("可读写 · 每 2 秒自动刷新缓存",
                      "Read/write · cache flushed every 2 s"));
    }
  } else if (ev->kind == MEDIA_EVT_UNMOUNTED) {
    media_copy(g_media_title, sizeof(g_media_title),
               ND_L("存储设备已卸载", "Storage unmounted"));
    media_copy(g_media_line1, sizeof(g_media_line1), ev->path);
    media_copy(g_media_line2, sizeof(g_media_line2),
               ND_L("写入已刷新，可以安全拔出设备",
                    "Writes flushed; safe to unplug"));
    hold = 350u;
  } else if (ev->kind == MEDIA_EVT_REMOVED) {
    if (ev->busy != 0u) {
      g_media_tone = 2u;
      media_copy(g_media_title, sizeof(g_media_title),
                 ND_L("设备已拔出 · 存在未关闭的文件",
                      "Device removed while files were open"));
      n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->path);
      n = media_txt(g_media_line1, n, sizeof(g_media_line1),
                    ND_L(" 已转为只读", " switched read-only"));
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("请关闭占用文件的程序，随后将自动卸载",
                      "Close programs using the volume; it will detach"));
      hold = 800u;
    } else {
      g_media_tone = 1u;
      media_copy(g_media_title, sizeof(g_media_title),
                 ND_L("设备已拔出 · 已安全卸载",
                      "Device removed · detached safely"));
      n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->path);
      if (ev->path[0] != '\0') {
        n = media_txt(g_media_line1, n, sizeof(g_media_line1), " · ");
      }
      n = media_txt(g_media_line1, n, sizeof(g_media_line1),
                    ND_L("写入已停止", "writes stopped"));
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("卷已卸载，重新插入可再次自动挂载",
                      "Volume detached; reinsert to mount again"));
    }
  } else if (ev->kind == MEDIA_EVT_FAILED) {
    g_media_tone = 2u;
    media_copy(g_media_title, sizeof(g_media_title),
               ND_L("无法自动挂载存储设备", "Could not auto-mount device"));
    n = media_txt(g_media_line1, n, sizeof(g_media_line1),
                  ev->dev[0] != '\0' ? ev->dev : ev->path);
    if (ev->path[0] != '\0' && ev->dev[0] != '\0') {
      n = media_txt(g_media_line1, n, sizeof(g_media_line1), " · ");
      n = media_txt(g_media_line1, n, sizeof(g_media_line1), ev->path);
    }
    if (ev->reason == MEDIA_REASON_UNRECOGNISED) {
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("未识别的文件系统（支持 FAT/exFAT/NTFS/ext4/NovusFS/ISO）",
                      "Unrecognised filesystem (FAT/exFAT/NTFS/ext4/NovusFS/ISO)"));
    } else if (ev->reason == MEDIA_REASON_NO_SLOT) {
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("没有可用的挂载槽位，请先卸载其他卷",
                      "No free mount slot; unmount another volume"));
    } else if (ev->reason == MEDIA_REASON_NO_POINT) {
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("没有可用的挂载点（/media/usb0-3 或 cdrom0-1）",
                      "No free mount point (/media/usb0-3 or cdrom0-1)"));
    } else {
      media_copy(g_media_line2, sizeof(g_media_line2),
                 ND_L("文件系统拒绝挂载，请检查介质后重试",
                      "Filesystem refused the mount; check the medium"));
    }
    hold = 700u;
  } else {
    return;
  }
  g_media_toast_visible = 1;
  g_media_until = sched_ticks() + hold;
  media_toast_damage();
}

/* Drain the mount events and expire the toast. Called once per desktop tick
 * on both the WM and bare-display paths. */
static void media_toast_service(void) {
  media_event_t ev;
  int got = 0;

  if (!g_demo_ready) {
    return;
  }
  while (media_event_next(&ev) != 0) {
    media_toast_set(&ev);
    got = 1;
  }
  if (g_media_toast_visible && sched_ticks() >= g_media_until) {
    g_media_toast_visible = 0;
    media_toast_damage();
  }
  (void)got;
}

static void media_toast_draw(nd_surface_t *s, const ng_theme_t *t,
                             nd_rect_t clip) {
  nd_rect_t r;
  UINT32 bar;

  if (!g_media_toast_visible || s == NULL || t == NULL) {
    return;
  }
  r = media_toast_rect(s);
  if (nd_rect_intersect(r, clip).w <= 0) {
    return;
  }
  bar = (g_media_tone == 2u) ? ND_RGB(0xE6, 0x66, 0x66)
        : (g_media_tone == 1u) ? ND_RGB(0xF0, 0xB0, 0x40) : t->accent;
  nd_shadow_fluent(s, r, 3);
  nd_round_rect(s, r, 10, t->win_bg);
  nd_round_frame(s, r, 10, 1, t->win_border);
  nd_round_rim(s, r, 10, 150u, 40u);
  nd_round_rect(s, nd_rect(r.x + 1, r.y + 10, 4, r.h - 20), 2, bar);
  nd_text_limit(s, r.x + 16, r.y + 11, g_media_title,
                (UINT32)(r.w - 30), t->text, 1u);
  nd_text_limit(s, r.x + 16, r.y + 37, g_media_line1,
                (UINT32)(r.w - 30), t->text, 1u);
  nd_text_limit(s, r.x + 16, r.y + 57, g_media_line2,
                (UINT32)(r.w - 30), t->text_dim, 1u);
}

static void media_overlay_paint(nd_rect_t clip) {
  ng_ctx_t *ctx;
  nd_surface_t *s;
  nd_rect_t c;

  if (!g_demo_ready) {
    return;
  }
  ctx = ng_ctx_get();
  if (ctx == NULL || ctx->surf == NULL) {
    return;
  }
  s = ctx->surf;
  c = nd_rect_intersect(clip, nd_rect(0, 0, s->w, s->h));
  if (c.w <= 0 || c.h <= 0) {
    return;
  }
  nd_surface_set_clip(s, c);
  media_toast_draw(s, &ctx->theme, c);
  nd_surface_reset_clip(s);
}

void nd_demo_paint_overlay(nd_rect_t clip) {
  notify_overlay_paint(clip);
  media_overlay_paint(clip);
}

/* Called from the window manager's tick: the shell owns the clock, but the
 * WM owns the timer path once it is running. */
void nd_demo_idle(void) {
  if (g_session_pending != 0) {
    int act = g_session_pending;

    g_session_pending = 0;
    if (act == 1) (void)session_lock_request();
    else if (act == 2) (void)session_switch_request();
    else if (act == 3) (void)session_logout_request();
  }
  clock_refresh();
  running_refresh();
  status_refresh();
  nd_notify_tick((UINT32)sched_ticks());
  if (nd_notify_version() != g_notify_seen) {
    g_notify_seen = nd_notify_version();
    notify_damage_all();
  }
  /* Auto mode flips at 19:00 and 07:00; a manual change bumps the version
   * from the settings panel or the quick-settings card. Either way the
   * static widget tree is rebuilt once, not repainted colour by colour. */
  (void)nd_theme_resolve();
  if (nd_theme_version() != g_theme_seen || nd_dock_version() != g_dock_seen ||
      nd_hotkey_version() != g_hotkey_seen) {
    nd_demo_theme_sync();
  }
  dock_autohide_tick();
  /* Language needs no rebuild (the renderer resolves each label), only a
   * full repaint so every cached pixel is replaced. */
  if (nd_lang_version() != g_lang_seen) {
    nd_surface_t *s = nd_screen();

    g_lang_seen = nd_lang_version();
    if (s != 0) {
      ng_damage(nd_rect(0, 0, s->w, s->h));
    }
  }
  /* The search box writes into its own buffer; nothing else runs when it
   * changes, so the card reads it here, once per tick. */
  menu_search_apply();
  media_toast_service();
  /* Advance the widget state animations one tick (hover fade, press).
   * This runs at the shell's 100 Hz tick, which is what NG_ANIM_*_TICKS
   * are counted in; changed widgets add their own damage. */
  (void)ng_tick();
}

static const char *hotkey_action_label(int action) {
  switch (action) {
    case ND_HOTKEY_LAUNCHER:
      return ND_L("打开启动器", "Open launcher");
    case ND_HOTKEY_CLOSE_WINDOW:
      return ND_L("关闭当前窗口", "Close window");
    case ND_HOTKEY_WINDOW_NEXT:
      return ND_L("切换下一个窗口", "Next window");
    case ND_HOTKEY_WINDOW_PREV:
      return ND_L("切换上一个窗口", "Previous window");
    case ND_HOTKEY_SHOW_DESKTOP:
      return ND_L("显示桌面", "Show desktop");
    case ND_HOTKEY_PREVIEW:
      return ND_L("快捷键预览", "Shortcut preview");
    case ND_HOTKEY_IME_TOGGLE:
      return ND_L("切换输入法", "Switch input method");
    default:
      return "";
  }
}

static void hotkey_chord_text(int action, char *out, UINT32 cap) {
  const nd_hotkey_binding_t *b = nd_hotkey_binding(action);
  UINT32 n;
  UINT32 i = 0u;

  if (cap == 0u) {
    return;
  }
  if (b != 0 && b->enabled != 0u) {
    n = nd_hotkey_format(action, out, cap);
    if (n > 0u) {
      return;
    }
  }
  out[0] = '\0';
  {
    const char *s = ND_L("未绑定", "Unbound");

    while (s[i] != '\0' && i + 1u < cap) {
      out[i] = s[i];
      i++;
    }
    out[i] = '\0';
  }
}

static void on_hotkey_close(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  g_hotkey_open = 0;
  if (g_hotkey_card != 0) {
    ng_show(g_hotkey_card, 0);
  }
}

static void overlays_close(void) {
  if (g_start_menu != 0) {
    ng_show(g_start_menu, 0);
  }
  if (g_quick != 0) {
    ng_show(g_quick, 0);
  }
  g_hotkey_open = 0;
  if (g_hotkey_card != 0) {
    ng_show(g_hotkey_card, 0);
  }
  notify_set_open(0);
}

static void on_start(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  if (g_quick != 0) {
    ng_show(g_quick, 0);
  }
  g_hotkey_open = 0;
  if (g_hotkey_card != 0) {
    ng_show(g_hotkey_card, 0);
  }
  notify_set_open(0);
  if (g_start_menu != 0) {
    ng_show(g_start_menu, (g_start_menu->flags & NG_WF_VISIBLE) == 0u);
  }
}

static void on_quick(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  if (g_start_menu != 0) {
    ng_show(g_start_menu, 0);
  }
  g_hotkey_open = 0;
  if (g_hotkey_card != 0) {
    ng_show(g_hotkey_card, 0);
  }
  notify_set_open(0);
  if (g_quick != 0) {
    ng_show(g_quick, (g_quick->flags & NG_WF_VISIBLE) == 0u);
  }
}

/* A speaker click steps the level (3 -> muted -> 1 -> 2 -> 3) and the icon
 * follows in the same frame, so the taskbar always shows what is set. */
static void on_volume(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  g_volume = (g_volume >= 3u) ? 0u : g_volume + 1u;
  status_refresh();
}

static void on_open_demo(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  overlays_close();
  if (g_win_demo != 0) {
    ng_show(g_win_demo, 1);
    ng_raise(g_win_demo);
  }
}

static void on_open_widgets(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  overlays_close();
  if (g_win_widgets != 0) {
    ng_show(g_win_widgets, 1);
    ng_raise(g_win_widgets);
  }
}

static void launch(const char *name) {
  task_t *task;

  overlays_close();
  /* Switching to an app that is already running is the common case and must
   * be instant: it only restores, raises and focuses the window. Nothing
   * here may load an image. */
  task = sched_find_name(name);
  if (task != 0) {
    (void)nwm_activate_owner(task->pid);
    return;
  }
  /* First start: loading the image reads the file system, which must not
   * happen inside the timer tick that carried this click. The queue holds a
   * few requests, so a second icon clicked in the same tick still starts. */
  if (apps_defer_launch(name) != 0) {
    kputs("[ND] launch queue full, dropped: ");
    kputs(name);
    kputs("\n");
  }
}

static void on_launch_files(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("fileman");
}

static void on_launch_tasks(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("taskman");
}

static void on_launch_settings(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("settings");
}

static void on_launch_net(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("netman");
}

static void on_launch_install(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("setup");
}

static void on_launch_terminal(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("nsh");
}

static void on_launch_devmgmt(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("devmgmt");
}

static void on_launch_browser(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  launch("browser");
}

static void on_about(ng_ctx_t *ctx, ng_widget_t *w) {
  set_status("Novus OS：内核 C + 用户态 Rust，Liquid Glass 桌面");
  on_open_demo(ctx, w);
}

static void on_mode_light(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  nwm_theme_set_mode(ND_THEME_LIGHT);
}

static void on_mode_dark(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  nwm_theme_set_mode(ND_THEME_DARK);
}

static void on_mode_auto(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  nwm_theme_set_mode(ND_THEME_AUTO);
}

/* One callback per preset: the widget id is a pool slot, not a colour
 * index, so the mapping lives here where it is visible. */
static const UINT32 g_accents[8] = {
    0x000067C0u, 0x00107C10u, 0x00B45309u, 0x007C3AEDu,
    0x00C42B1Cu, 0x000E7490u, 0x00BE185Du, 0x004B5563u,
};

static void on_accent0(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[0]); }
static void on_accent1(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[1]); }
static void on_accent2(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[2]); }
static void on_accent3(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[3]); }
static void on_accent4(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[4]); }
static void on_accent5(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[5]); }
static void on_accent6(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[6]); }
static void on_accent7(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_accent_set(g_accents[7]); }

static void on_paper0(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(0); }
static void on_paper1(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(1); }
static void on_paper2(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(2); }
static void on_paper3(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(3); }
static void on_paper4(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(4); }
static void on_paper5(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(5); }
static void on_paper6(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(6); }
static void on_paper7(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(7); }
static void on_paper8(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(8); }
static void on_paper9(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(9); }
static void on_paper10(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(10); }
static void on_paper11(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; nwm_wallpaper_set(11); }

/* Dock configuration actions. The setting lives in graphics/nd_dock.c;
 * bumping its version makes nd_demo_idle rebuild the shell once with the
 * new geometry/material, while g_reopen_quick keeps this very card open so
 * several options can be adjusted in a row. */
static void dock_apply(UINT32 id, UINT32 value) {
  g_reopen_quick = 1;
  (void)nd_dock_set(id, value);
}

static void on_dock_align_l(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_ALIGN, ND_DOCK_ALIGN_LEFT); }
static void on_dock_align_c(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_ALIGN, ND_DOCK_ALIGN_CENTER); }
static void on_dock_align_r(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_ALIGN, ND_DOCK_ALIGN_RIGHT); }
static void on_dock_size_s(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_SIZE, ND_DOCK_SIZE_SMALL); }
static void on_dock_size_m(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_SIZE, ND_DOCK_SIZE_MEDIUM); }
static void on_dock_size_l(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_SIZE, ND_DOCK_SIZE_LARGE); }
static void on_dock_op_g(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_OPACITY, ND_DOCK_GLASS); }
static void on_dock_op_f(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_OPACITY, ND_DOCK_FROSTED); }
static void on_dock_op_s(ng_ctx_t *c, ng_widget_t *w) { (void)c; (void)w; dock_apply(ND_DOCK_SET_OPACITY, ND_DOCK_SOLID); }

static void on_dock_autohide(ng_ctx_t *c, ng_widget_t *w) {
  (void)c; (void)w;
  dock_apply(ND_DOCK_SET_AUTO_HIDE, nd_dock_cfg()->auto_hide ? 0u : 1u);
}

static void on_dock_search(ng_ctx_t *c, ng_widget_t *w) {
  (void)c; (void)w;
  dock_apply(ND_DOCK_SET_SHOW_SEARCH, nd_dock_cfg()->show_search ? 0u : 1u);
}

static void on_dock_tray(ng_ctx_t *c, ng_widget_t *w) {
  (void)c; (void)w;
  dock_apply(ND_DOCK_SET_SHOW_TRAY, nd_dock_cfg()->show_tray ? 0u : 1u);
}

static void on_dock_clock(ng_ctx_t *c, ng_widget_t *w) {
  (void)c; (void)w;
  dock_apply(ND_DOCK_SET_SHOW_CLOCK, nd_dock_cfg()->show_clock ? 0u : 1u);
}

static void on_dock_dots(ng_ctx_t *c, ng_widget_t *w) {
  (void)c; (void)w;
  dock_apply(ND_DOCK_SET_SHOW_DOTS, nd_dock_cfg()->show_dots ? 0u : 1u);
}

static void on_dock_reset(ng_ctx_t *c, ng_widget_t *w) {
  (void)c; (void)w;
  g_reopen_quick = 1;
  nd_dock_reset();
}

static void on_shutdown(ng_ctx_t *c, ng_widget_t *w) {
  (void)c;
  (void)w;
  /* The shell's windows fade out together, then the dock drops away, then
   * the wallpaper goes to black, and only then does the platform get the
   * S5 request: a shut down that shows what is happening instead of
   * cutting the picture the moment the user clicks.
   *
   * The animation is not played here. This callback runs inside the shell's
   * own event dispatch, i.e. while a frame is being composed, and painting a
   * whole frame from there re-enters the renderer and wedges it. So all this
   * does is leave the request; the WM tick plays it out and powers off. */
#if CONFIG_NOVUS_WM
  nwm_request_shutdown();
#else
  power_off();
#endif
}

static void on_reboot(ng_ctx_t *c, ng_widget_t *w) {
  (void)c;
  (void)w;
  power_reboot();
}

/* Session actions from the quick-settings card and desktop context menu.
 * The actual lock/logout runs on the next shell tick so this callback never
 * kills desktop tasks in the middle of a widget dispatch. */
static void session_action_request(int act) {
  if (session_live()) {
    nd_demo_status(ND_L("Live 会话不支持锁定或注销",
                        "Live session cannot lock or log out"));
    return;
  }
  overlays_close();
  g_session_pending = act;
}

static void on_session_lock(ng_ctx_t *c, ng_widget_t *w) {
  (void)c;
  (void)w;
  session_action_request(1);
}

static void on_session_switch(ng_ctx_t *c, ng_widget_t *w) {
  (void)c;
  (void)w;
  session_action_request(2);
}

static void on_session_logout(ng_ctx_t *c, ng_widget_t *w) {
  (void)c;
  (void)w;
  session_action_request(3);
}

/* ---- desktop context menu --------------------------------------------- */

enum {
  CM_NONE = 0,
  CM_REFRESH,
  CM_FILES,
  CM_TASKS,
  CM_SETTINGS,
  CM_TERMINAL,
  CM_DEVMGR,
  CM_BROWSER,
  CM_NET,
  CM_SETUP,
  CM_START,
  CM_QUICK,
  CM_VOLUME,
  CM_LIGHT,
  CM_DARK,
  CM_AUTO,
  CM_REBOOT,
  CM_SHUTDOWN,
  CM_CLOSE_MENU,
  CM_ABOUT,
  CM_WIN_RESTORE,
  CM_WIN_MIN,
  CM_WIN_MAX,
  CM_WIN_CLOSE,
  CM_WIN_CLOSE_SHELL,
  CM_WALL_NEXT,
  CM_DISKMGR,
  CM_PERFMON,
  CM_RESMON,
  CM_DISPLAY,
  CM_CONTROL,
  CM_DXDIAG,
  CM_DEMO,
  CM_WIDGETS,
  CM_CLOCK,
  CM_CALENDAR,
  CM_CMD,
  CM_NOTIFY_OPEN,
  CM_NOTIFY_READ_ALL,
  CM_NOTIFY_CLEAR,
  CM_LOCK,
  CM_SWITCH,
  CM_LOGOUT
};

static void on_menu_select(ng_ctx_t *c, ng_widget_t *w, INT32 value) {
  (void)c;
  (void)w;
  switch (value) {
  case CM_REFRESH: {
    nd_surface_t *s = nd_screen();

    status_refresh();
    set_status("桌面已刷新");
    if (s != 0) {
      ng_damage(nd_rect(0, 0, s->w, s->h));
    }
    break;
  }
  case CM_FILES: launch("fileman"); break;
  case CM_TASKS: launch("taskman"); break;
  case CM_SETTINGS: launch("settings"); break;
  case CM_TERMINAL: launch("nsh"); break;
  case CM_BROWSER: launch("browser"); break;
  case CM_DEVMGR: launch("devmgmt"); break;
  case CM_NET: launch("netman"); break;
  case CM_SETUP: launch("setup"); break;
  case CM_START: on_start(0, 0); break;
  case CM_QUICK: on_quick(0, 0); break;
  case CM_VOLUME: on_volume(0, 0); break;
  case CM_LIGHT: on_mode_light(0, 0); break;
  case CM_DARK: on_mode_dark(0, 0); break;
  case CM_AUTO: on_mode_auto(0, 0); break;
  case CM_REBOOT: on_reboot(0, 0); break;
  case CM_SHUTDOWN: on_shutdown(0, 0); break;
  case CM_CLOSE_MENU: overlays_close(); break;
  case CM_ABOUT: on_about(0, 0); break;
  case CM_WIN_RESTORE: nwm_window_command(g_menu_win, 0u); break;
  case CM_WIN_MIN: nwm_window_command(g_menu_win, 1u); break;
  case CM_WIN_MAX: nwm_window_command(g_menu_win, 2u); break;
  case CM_WIN_CLOSE: nwm_window_command(g_menu_win, 3u); break;
  case CM_WIN_CLOSE_SHELL:
    if (g_menu_shell_win != 0) {
      ng_show(g_menu_shell_win, 0);
    }
    break;
  case CM_WALL_NEXT:
    nwm_wallpaper_set((nwm_wallpaper_get() + 1u) %
                      (UINT32)ND_WALLPAPER_COUNT);
    set_status("壁纸已切换");
    break;
  case CM_DISKMGR: launch("diskmgmt"); break;
  case CM_PERFMON: launch("perfmon"); break;
  case CM_RESMON: launch("resmon"); break;
  case CM_DISPLAY: launch("display"); break;
  case CM_CONTROL: launch("control"); break;
  case CM_DXDIAG: launch("dxdiag"); break;
  case CM_DEMO: on_open_demo(0, 0); break;
  case CM_WIDGETS: on_open_widgets(0, 0); break;
  case CM_CLOCK: launch("clock"); break;
  case CM_CALENDAR: launch("calendar"); break;
  case CM_CMD: launch("cmd"); break;
  case CM_NOTIFY_OPEN:
    overlays_close();
    notify_set_open(1);
    break;
  case CM_NOTIFY_READ_ALL:
    (void)nd_notify_mark_all_read();
    notify_damage_all();
    break;
  case CM_NOTIFY_CLEAR:
    nd_notify_clear_history();
    g_notify_scroll = 0u;
    notify_damage_all();
    break;
  case CM_LOCK: on_session_lock(0, 0); break;
  case CM_SWITCH: on_session_switch(0, 0); break;
  case CM_LOGOUT: on_session_logout(0, 0); break;
  default: break;
  }
}

static void menu_entries(const char **labels, INT32 *ids, UINT8 *flags,
                         const char *const *texts, const INT32 *values,
                         const UINT8 *bits, UINT32 count) {
  UINT32 i;

  for (i = 0; i < count; i++) {
    labels[i] = texts[i];
    ids[i] = values[i];
    flags[i] = bits[i];
  }
}

/* The shell's own demo windows live in the widget tree, not in the WM, so
 * their captions need the same right-click handling. The widgets window is
 * created later and therefore sits above the demo on a tie. */
static ng_widget_t *shell_window_at(INT32 x, INT32 y) {
  ng_widget_t *cand[2];
  UINT32 i;

  cand[0] = g_win_widgets;
  cand[1] = g_win_demo;
  for (i = 0; i < 2u; i++) {
    ng_widget_t *win = cand[i];

    if (win != 0 && (win->flags & NG_WF_VISIBLE) != 0u &&
        y >= win->abs.y && y < win->abs.y + NG_TITLE_H &&
        x >= win->abs.x && x < win->abs.x + win->abs.w) {
      return win;
    }
  }
  return 0;
}

static int tile_at(ng_widget_t *const *tiles, const UINT32 *apps, UINT32 n,
                   INT32 x, INT32 y) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    ng_widget_t *w = tiles[i];

    if (w != 0 && (w->flags & NG_WF_VISIBLE) != 0u &&
        nd_rect_contains(w->abs, x, y)) {
      return (int)(apps != 0 ? apps[i] : i);
    }
  }
  return -1;
}

static void on_menu_context(ng_ctx_t *c, ng_widget_t *w) {
  static const char *desktop_text[] = {
      "刷新桌面", "",
      "下一张壁纸", "浅色", "深色", "跟随时间", "",
      "文件管理器", "终端", "任务管理器", "设置", "设备管理器", "网络管理",
      "浏览器", "",
      "开始菜单", "快速设置", "关于本系统", "",
      "锁定", "切换用户", "注销"};
  static const INT32 desktop_ids[] = {
      CM_REFRESH, 0,
      CM_WALL_NEXT, CM_LIGHT, CM_DARK, CM_AUTO, 0,
      CM_FILES, CM_TERMINAL, CM_TASKS, CM_SETTINGS, CM_DEVMGR, CM_NET,
      CM_BROWSER, 0,
      CM_START, CM_QUICK, CM_ABOUT, 0,
      CM_LOCK, CM_SWITCH, CM_LOGOUT};
  static const UINT8 desktop_flags[] = {0, NG_MENU_SEPARATOR, 0, 0, 0, 0,
      NG_MENU_SEPARATOR, 0, 0, 0, 0, 0, 0, 0, NG_MENU_SEPARATOR, 0, 0, 0,
      NG_MENU_SEPARATOR, 0, 0, NG_MENU_DANGER};
  static const char *start_text[] = {"文件管理器", "终端", "设备管理器", "设置",
                                     "", "关闭开始菜单"};
  static const INT32 start_ids[] = {CM_FILES, CM_TERMINAL, CM_DEVMGR,
                                    CM_SETTINGS, 0, CM_CLOSE_MENU};
  static const UINT8 start_flags[] = {0, 0, 0, 0, NG_MENU_SEPARATOR, 0};
  static const char *quick_text[] = {"浅色", "深色", "跟随时间", "",
                                     "下一张壁纸", "", "重启", "关机"};
  static const INT32 quick_ids[] = {CM_LIGHT, CM_DARK, CM_AUTO, 0,
                                    CM_WALL_NEXT, 0, CM_REBOOT, CM_SHUTDOWN};
  static const UINT8 quick_flags[] = {0, 0, 0, NG_MENU_SEPARATOR, 0,
                                      NG_MENU_SEPARATOR, 0, NG_MENU_DANGER};
  static const char *task_text[] = {"任务管理器", "设置", "浏览器", "刷新桌面"};
  static const INT32 task_ids[] = {CM_TASKS, CM_SETTINGS, CM_BROWSER, CM_REFRESH};
  static const UINT8 task_flags[] = {0, 0, 0, 0};
  static const char *tray_text[] = {"快速设置", "音量", "网络", "刷新桌面"};
  static const INT32 tray_ids[] = {CM_QUICK, CM_VOLUME, CM_NET, CM_REFRESH};
  static const UINT8 tray_flags[] = {0, 0, 0, 0};
  static const char *shell_win_text[] = {"关闭窗口"};
  static const INT32 shell_win_ids[] = {CM_WIN_CLOSE_SHELL};
  static const UINT8 shell_win_flags[] = {NG_MENU_DANGER};
  static const char *files_text[] = {"打开文件管理器", "打开磁盘管理", "",
                                     "在终端中打开"};
  static const INT32 files_ids[] = {CM_FILES, CM_DISKMGR, 0, CM_TERMINAL};
  static const UINT8 files_flags[] = {0, 0, NG_MENU_SEPARATOR, 0};
  static const char *tasks_text[] = {"打开任务管理器", "打开性能监视器",
                                     "打开资源监视器"};
  static const INT32 tasks_ids[] = {CM_TASKS, CM_PERFMON, CM_RESMON};
  static const UINT8 tasks_flags[] = {0, 0, 0};
  static const char *settings_text[] = {"打开设置", "打开显示设置",
                                        "打开控制面板"};
  static const INT32 settings_ids[] = {CM_SETTINGS, CM_DISPLAY, CM_CONTROL};
  static const UINT8 settings_flags[] = {0, 0, 0};
  static const char *net_text[] = {"打开网络管理", "快速设置", "打开设备管理器"};
  static const INT32 net_ids[] = {CM_NET, CM_QUICK, CM_DEVMGR};
  static const UINT8 net_flags[] = {0, 0, 0};
  static const char *term_text[] = {"打开终端", "打开命令提示符", "打开文件管理器"};
  static const INT32 term_ids[] = {CM_TERMINAL, CM_CMD, CM_FILES};
  static const UINT8 term_flags[] = {0, 0, 0};
  static const char *dev_text[] = {"打开设备管理器", "打开 DX 诊断",
                                   "打开性能监视器"};
  static const INT32 dev_ids[] = {CM_DEVMGR, CM_DXDIAG, CM_PERFMON};
  static const UINT8 dev_flags[] = {0, 0, 0};
  static const char *browser_text[] = {"打开浏览器", "打开网络管理", "打开设置"};
  static const INT32 browser_ids[] = {CM_BROWSER, CM_NET, CM_SETTINGS};
  static const UINT8 browser_flags[] = {0, 0, 0};
  static const char *widgets_text[] = {"打开控件演示", "打开控件与列表", "",
                                       "关于本系统"};
  static const INT32 widgets_ids[] = {CM_DEMO, CM_WIDGETS, 0, CM_ABOUT};
  static const UINT8 widgets_flags[] = {0, 0, NG_MENU_SEPARATOR, 0};
  static const char *install_text[] = {"启动安装程序", "", "关于本系统"};
  static const INT32 install_ids[] = {CM_SETUP, 0, CM_ABOUT};
  static const UINT8 install_flags[] = {0, NG_MENU_SEPARATOR, 0};
  static const char *start_btn_text[] = {"开始菜单", "", "终端", "文件管理器",
                                         "关于本系统"};
  static const INT32 start_btn_ids[] = {CM_START, 0, CM_TERMINAL, CM_FILES,
                                        CM_ABOUT};
  static const UINT8 start_btn_flags[] = {0, NG_MENU_SEPARATOR, 0, 0, 0};
  static const char *search_btn_text[] = {"搜索（打开开始菜单）", "终端",
                                          "文件管理器"};
  static const INT32 search_btn_ids[] = {CM_START, CM_TERMINAL, CM_FILES};
  static const UINT8 search_btn_flags[] = {0, 0, 0};
  static const char *tray_net_text[] = {"快速设置", "打开网络管理", "刷新桌面"};
  static const INT32 tray_net_ids[] = {CM_QUICK, CM_NET, CM_REFRESH};
  static const UINT8 tray_net_flags[] = {0, 0, 0};
  static const char *tray_vol_text[] = {"快速设置", "切换音量档位", "刷新桌面"};
  static const INT32 tray_vol_ids[] = {CM_QUICK, CM_VOLUME, CM_REFRESH};
  static const UINT8 tray_vol_flags[] = {0, 0, 0};
  static const char *tray_clock_text[] = {"快速设置", "打开时钟", "打开日历",
                                          "关于本系统"};
  static const INT32 tray_clock_ids[] = {CM_QUICK, CM_CLOCK, CM_CALENDAR,
                                         CM_ABOUT};
  static const UINT8 tray_clock_flags[] = {0, 0, 0, 0};
  static const char *tray_notify_text[] = {"打开通知中心", "全部标为已读",
                                           "清空通知历史"};
  static const INT32 tray_notify_ids[] = {CM_NOTIFY_OPEN, CM_NOTIFY_READ_ALL,
                                          CM_NOTIFY_CLEAR};
  static const UINT8 tray_notify_flags[] = {0, 0, NG_MENU_DANGER};
  const char *labels[NG_MENU_MAX];
  INT32 ids[NG_MENU_MAX];
  UINT8 flags[NG_MENU_MAX];
  const char **texts = desktop_text;
  const INT32 *values = desktop_ids;
  const UINT8 *bits = desktop_flags;
  UINT32 count = 22u;
  nd_surface_t *s;
  INT32 W;
  INT32 H;
  INT32 tx;
  nd_dock_geom_t dg;
  int app = -1;
  int have = 0;
  UINT32 i;

  if (w == 0 || c == 0) {
    return;
  }
  g_menu_shell_win = 0;
  if (g_quick != 0 &&
      (g_quick->flags & NG_WF_VISIBLE) != 0u &&
      nd_rect_contains(g_quick->abs, c->mouse_x, c->mouse_y)) {
    texts = quick_text; values = quick_ids; bits = quick_flags; count = 8u;
    have = 1;
  } else if (g_start_menu != 0 &&
             (g_start_menu->flags & NG_WF_VISIBLE) != 0u &&
             nd_rect_contains(g_start_menu->abs, c->mouse_x, c->mouse_y)) {
    app = tile_at(g_start_tiles, g_start_tile_app, g_start_tile_n,
                  c->mouse_x, c->mouse_y);
    if (app < 0) {
      texts = start_text; values = start_ids; bits = start_flags; count = 6u;
      have = 1;
    }
  } else if ((g_menu_shell_win = shell_window_at(c->mouse_x,
                                                 c->mouse_y)) != 0) {
    ng_raise(g_menu_shell_win);
    texts = shell_win_text; values = shell_win_ids;
    bits = shell_win_flags; count = 1u;
    have = 1;
  } else {
    s = nd_screen();
    if (s == 0) {
      return;
    }
    W = s->w;
    H = s->h;
    dock_geom(&dg, W, H);
    tx = dg.x;
    app = tile_at(g_desktop_tiles, 0, g_desktop_n, c->mouse_x, c->mouse_y);
    if (app == 6) {
      app = 8; /* desktop tile 7 is the installer, not the browser slot */
    }
    if (app < 0 && c->mouse_y >= dg.y) {
      INT32 lx = c->mouse_x - tx;

      if (lx >= dg.app_x && lx < dg.app_x + 7 * dg.step) {
        INT32 k = (lx - dg.app_x) / dg.step;

        app = k < 0 ? 0 : (k > 6 ? 6 : k);
      } else if (lx >= dg.start_x && lx < dg.start_x + dg.icon) {
        app = 9;
      } else if (lx >= dg.search_x && lx < dg.search_x + dg.icon) {
        app = 10;
      } else if (lx >= dg.tray_x) {
        if (dg.notify_x >= 0 && lx >= dg.notify_x) {
          app = 14;
        } else if (lx >= dg.tray_icon_x && lx < dg.tray_icon_x + dg.tray_icon) {
          app = 11;
        } else if (lx >= dg.tray_icon_x + ng_ui_px(40) &&
                   lx < dg.tray_icon_x + ng_ui_px(40) + dg.tray_icon) {
          app = 12;
        } else if (dg.clock_x >= 0 && lx >= dg.clock_x &&
                   lx < dg.clock_x + dg.clock_w) {
          app = 13;
        } else {
          texts = tray_text; values = tray_ids; bits = tray_flags;
          count = 4u; have = 1;
        }
      } else {
        texts = task_text; values = task_ids; bits = task_flags;
        count = 4u; have = 1;
      }
    }
  }
  if (app >= 0) {
    have = 1;
    switch (app) {
    case 0: texts = files_text; values = files_ids; bits = files_flags; count = 4u; break;
    case 1: texts = tasks_text; values = tasks_ids; bits = tasks_flags; count = 3u; break;
    case 2: texts = settings_text; values = settings_ids; bits = settings_flags; count = 3u; break;
    case 3: texts = net_text; values = net_ids; bits = net_flags; count = 3u; break;
    case 4: texts = term_text; values = term_ids; bits = term_flags; count = 3u; break;
    case 5: texts = dev_text; values = dev_ids; bits = dev_flags; count = 3u; break;
    case 6: texts = browser_text; values = browser_ids; bits = browser_flags; count = 3u; break;
    case 7: texts = widgets_text; values = widgets_ids; bits = widgets_flags; count = 4u; break;
    case 8: texts = install_text; values = install_ids; bits = install_flags; count = 3u; break;
    case 9: texts = start_btn_text; values = start_btn_ids; bits = start_btn_flags; count = 5u; break;
    case 10: texts = search_btn_text; values = search_btn_ids; bits = search_btn_flags; count = 3u; break;
    case 11: texts = tray_net_text; values = tray_net_ids; bits = tray_net_flags; count = 3u; break;
    case 12: texts = tray_vol_text; values = tray_vol_ids; bits = tray_vol_flags; count = 3u; break;
    case 13: texts = tray_clock_text; values = tray_clock_ids; bits = tray_clock_flags; count = 4u; break;
    case 14: texts = tray_notify_text; values = tray_notify_ids; bits = tray_notify_flags; count = 3u; break;
    default: break;
    }
  }
  if (!have) {
    texts = desktop_text; values = desktop_ids; bits = desktop_flags;
    count = 22u;
  }
  menu_entries(labels, ids, flags, texts, values, bits, count);
  {
    UINT32 mode = nwm_theme_mode();

    for (i = 0; i < count; i++) {
      if ((ids[i] == CM_LIGHT && mode == ND_THEME_LIGHT) ||
          (ids[i] == CM_DARK && mode == ND_THEME_DARK) ||
          (ids[i] == CM_AUTO && mode == ND_THEME_AUTO)) {
        flags[i] = (UINT8)(flags[i] | NG_MENU_CHECKED);
      }
    }
  }
  ng_menu_items(w, labels, ids, flags, count);
  {
    nd_surface_t *screen = nd_screen();

    ng_menu_open(w, c->mouse_x, c->mouse_y,
                 screen != 0 ? screen->w : 1280,
                 screen != 0 ? screen->h : 720);
  }
}

void nd_shell_window_menu(INT32 x, INT32 y, UINT32 win_id, UINT8 state) {
  static const char *normal_text[] = {"最大化", "最小化", "", "关闭"};
  static const INT32 normal_ids[] = {CM_WIN_MAX, CM_WIN_MIN, 0, CM_WIN_CLOSE};
  static const UINT8 normal_flags[] = {0, 0, NG_MENU_SEPARATOR, NG_MENU_DANGER};
  static const char *max_text[] = {"还原", "最小化", "", "关闭"};
  static const INT32 max_ids[] = {CM_WIN_RESTORE, CM_WIN_MIN, 0, CM_WIN_CLOSE};
  static const UINT8 max_flags[] = {0, 0, NG_MENU_SEPARATOR, NG_MENU_DANGER};
  nd_surface_t *s;

  if (g_menu == 0) {
    return;
  }
  g_menu_win = win_id;
  if (state == 2u) {
    ng_menu_items(g_menu, max_text, max_ids, max_flags, 4u);
  } else {
    ng_menu_items(g_menu, normal_text, normal_ids, normal_flags, 4u);
  }
  s = nd_screen();
  ng_menu_open(g_menu, x, y, s != 0 ? s->w : 1280, s != 0 ? s->h : 720);
}

void nd_shell_menu_close(void) {
  if (g_menu != 0) {
    ng_menu_close(g_menu);
  }
  notify_set_open(0);
}

static void build_desktop(nd_surface_t *screen, ng_ctx_t *ctx) {
  ng_widget_t *win;
  static const char *items[5] = {"创建进程", "映射页面", "检查 NX 保护",
                                 "切换 CR3", "退出码 0"};
  static ng_tnode_t nodes[7];
  nd_dock_geom_t dg;
  INT32 W = screen->w;
  INT32 H = screen->h;
  INT32 tw;
  INT32 th;
  INT32 tx;
  INT32 ty;
  INT32 mx;
  INT32 my;
  INT32 qx;
  INT32 qy;
  INT32 i;

  dock_geom(&dg, W, H);
  tw = dg.w;
  th = dg.h;
  tx = dg.x;
  ty = dg.y;
  mx = tx;
  my = ty - ng_ui_px(8) - 560;
  /* The quick card and the start menu keep their authored size; only their
   * anchoring follows the scaled pill. A left/right aligned pill can sit
   * near a screen edge, so both cards are clamped back into view. */
  qx = tx + tw - ND_QUICK_W;
  qy = ty - ng_ui_px(ND_QUICK_GAP) - ND_QUICK_H;

  if (mx < 8) {
    mx = 8;
  }
  if (mx + 480 > W - 8) {
    mx = W - 480 - 8;
    if (mx < 8) {
      mx = 8;
    }
  }
  if (my < 8) {
    my = 8;
  }
  if (qx < 8) {
    qx = 8;
  }
  if (qx + ND_QUICK_W > W - 8) {
    qx = W - ND_QUICK_W - 8;
    if (qx < 8) {
      qx = 8;
    }
  }
  if (qy < 8) {
    qy = 8;
  }
  /* A rebuild (theme switch) starts a new dock: the old pointers are dead
   * and the resting positions are re-recorded below. The start menu's search
   * table holds widget pointers too, so it restarts with the tree, and the
   * query is re-applied to the new widgets on the next idle. */
  g_dock_n = 0;
  memset(g_dock, 0, sizeof(g_dock));
  g_notify_btn = 0;
  g_desktop_n = 0;
  memset(g_desktop_tiles, 0, sizeof(g_desktop_tiles));
  g_start_tile_n = 0;
  memset(g_start_tiles, 0, sizeof(g_start_tiles));
  g_menu_entry_n = 0;
  memset(g_menu_entries, 0, sizeof(g_menu_entries));
  g_menu_query_seen[0] = '\0';

  /* Window 1: renderer + settings. Hidden until the start menu opens it. */
  win = ng_create(ctx->root, NG_WINDOW, 40, 44, 520, 340);
  g_win_demo = win;
  ng_window(win, "显示与控件", 0);
  ng_label(ng_create(win, NG_LABEL, 16, 10, 480, 20), "2D 渲染与控件演示",
           ctx->theme.accent, NG_TEXT_SCALE);
  add_label(win, 16, 40, "内置点阵字体、裁剪与透明混合", ctx->theme.text_dim);
  ng_progress(ng_create(win, NG_PROGRESS, 16, 72, 488, 26), 720, 0);
  ng_button(ng_create(win, NG_BUTTON, 16, 112, 110, 34), "应用", on_apply);
  ng_button(ng_create(win, NG_BUTTON, 138, 112, 110, 34), "取消", on_cancel);
  ng_checkbox(ng_create(win, NG_CHECKBOX, 16, 160, 440, 26),
              "使用 NX 保护数据页", 1, on_nx);
  add_label(win, 16, 198, "滑块", ctx->theme.text_dim);
  ng_slider(ng_create(win, NG_SLIDER, 16, 218, 300, 30), 0, 100, 65,
            on_slider);
  g_slider_label = add_label(win, 330, 224, "65", ctx->theme.text);
  ng_label(ng_create(win, NG_LABEL, 16, 264, 480, 16),
           "拖动标题栏、点击控件、Tab 切换焦点", ctx->theme.text_dim, 1);

  /* Window 2: the text/list/tree half of the widget set. */
  win = ng_create(ctx->root, NG_WINDOW, 600, 64, 380, 440);
  g_win_widgets = win;
  ng_window(win, "控件", 1);
  win->on_action = on_close;
  add_label(win, 16, 8, "文本框", ctx->theme.text_dim);
  g_input[0] = 'h';
  g_input[1] = 'e';
  g_input[2] = 'l';
  g_input[3] = 'l';
  g_input[4] = 'o';
  g_input[5] = '\0';
  ng_textbox(ng_create(win, NG_TEXTBOX, 16, 32, 348, 32), g_input,
             sizeof(g_input), "在此输入");
  add_label(win, 16, 76, "列表", ctx->theme.text_dim);
  ng_list(ng_create(win, NG_LIST, 16, 100, 348, 132), items, 5, on_list);
  add_label(win, 16, 244, "树", ctx->theme.text_dim);

  nodes[0].text = "novus-os";
  nodes[0].depth = 0;
  nodes[0].has_children = 1;
  nodes[0].expanded = 1;
  nodes[1].text = "kernel/";
  nodes[1].depth = 1;
  nodes[1].has_children = 1;
  nodes[1].expanded = 1;
  nodes[2].text = "sched.c";
  nodes[2].depth = 2;
  nodes[2].has_children = 0;
  nodes[2].expanded = 0;
  nodes[3].text = "graphics/";
  nodes[3].depth = 1;
  nodes[3].has_children = 1;
  nodes[3].expanded = 0;
  nodes[4].text = "nd_core.c";
  nodes[4].depth = 2;
  nodes[4].has_children = 0;
  nodes[4].expanded = 0;
  nodes[5].text = "nvgui.c";
  nodes[5].depth = 2;
  nodes[5].has_children = 0;
  nodes[5].expanded = 0;
  nodes[6].text = "novuslib-rs";
  nodes[6].depth = 1;
  nodes[6].has_children = 0;
  nodes[6].expanded = 0;
  ng_tree(ng_create(win, NG_TREE, 16, 268, 348, 156), nodes, 7, on_tree);

  /* Sample the actual photo, not the current light/dark theme. */
  {
    nd_rect_t area = nd_rect(16, H - 174, 162, 100);
    int light = nd_wallpaper_luma(area, ctx->theme.desktop_bottom) >= 150u;
    nd_color_t ink = light ? ND_RGB(24, 32, 44) : ND_RGB(255, 255, 255);
    ng_widget_t *brand = ng_panel(
        ng_create(ctx->root, NG_PANEL, area.x, area.y, area.w, area.h),
        light ? ND_ARGB(190, 255, 255, 255) : ND_ARGB(145, 12, 20, 32));
    ng_label(ng_create(brand, NG_LABEL, 12, 48, 138, 24), "Novus OS", ink, 2);
    ng_label(ng_create(brand, NG_LABEL, 14, 76, 136, 16),
             "Liquid Glass", ink, 1);
    set_status("就绪");
    g_status_label = ng_label(
        ng_create(brand, NG_LABEL, 12, 12, 138, 20), g_status, ink, 1);
  }

  {
    static const char *names[7] = {"文件管理器", "任务管理器", "设置", "网络",
                                   "终端", "设备管理器", "安装系统"};
    static const ng_icon_kind_t kinds[7] = {
        NG_ICON_FILES, NG_ICON_TASKS, NG_ICON_SETTINGS, NG_ICON_NET,
        NG_ICON_TERM, NG_ICON_DEVICES, NG_ICON_INSTALL};
    static const char *const icons[7] = {
        "files", "tasks", "settings", "net", "term", "devices", "setup"};
    static ng_action_fn acts[7] = {on_launch_files, on_launch_tasks,
                                   on_launch_settings, on_launch_net,
                                   on_launch_terminal, on_launch_devmgmt,
                                   on_launch_install};
    UINT32 n = install_available() ? 7u : 6u;
    INT32  ix;
    INT32  iy = ng_ui_px(24);
    INT32  iw = ng_ui_px(96);
    INT32  ih = ng_ui_px(88);
    INT32  pitch = ng_ui_px(96);
    INT32  margin = ng_ui_px(16);

    /* Tile captions are painted at a fixed 1x (see draw_button: the icon
     * tiles cap their caption small so a column of them stays uniform), so
     * they do not shrink together with the tile. On a 1024x768 panel
     * ng_ui_scale() sits on its 0.700 floor: the tile is 67 px while
     * "文件管理器" is 80 px at 1x, so every caption hung outside its own
     * hover box and the seven-character column ran past the right edge of
     * the screen - the last glyph of each name was clipped away. Size the
     * column from the widest caption it has to hold and keep the design's
     * 16 px margin instead of its fixed 96 px width. */
    for (i = 0; i < (INT32)n; i++) {
      INT32 need = (INT32)nd_text_width(names[i], 1u) + ng_ui_px(16);

      if (need > iw) {
        iw = need;
      }
    }
    ix = W - iw - margin;

    for (i = 0; i < (INT32)n; i++) {
      ng_widget_t *tile = ng_create(ctx->root, NG_BUTTON, ix,
                                    iy + i * pitch, iw, ih);

      g_desktop_tiles[i] = tile;
      ng_button_icon(tile, names[i], kinds[i], acts[i]);
      /* The desktop tiles are the first thing you see: use the real
       * multi-colour artwork, with the vector glyph as the fallback. */
      ng_button_icon_image(tile,
                           nd_icon_get(icons[i], (UINT32)ng_ui_px(24)));
      /* These tiles stand on the photo, not on a panel: with the light
       * theme on, theme.text turns the captions dark and the column
       * disappears into a dark wallpaper. Let each tile read the pixels
       * under itself instead (same rule the brand card already uses). */
      ng_set_paper_ink(tile, 1);
    }
    g_desktop_n = n;
  }

  /* Start menu: a floating card above the taskbar, hidden until asked. */
  g_start_menu = ng_panel(ng_create(ctx->root, NG_PANEL, mx, my, 480, 560),
                          ctx->theme.win_bg);
  ng_panel_frame(g_start_menu, 1);
  ng_set_overlay(g_start_menu, 1);
  g_search_box = ng_textbox(ng_create(g_start_menu, NG_TEXTBOX, 20, 18, 440, 34),
                            g_search, sizeof(g_search),
                            "搜索应用、设置与文件");
  ng_textbox_action(g_search_box, on_menu_search_enter);
  g_menu_section = ng_label(ng_create(g_start_menu, NG_LABEL, 20, 64, 300, 20),
                            ND_L("已固定", "Pinned"), ctx->theme.text, 1);
  {
    /* Every entry below is one the search box can match, by its Chinese name
     * or by the English one the card is translated to. */
    ng_widget_t *b;

    b = ng_button_icon(ng_create(g_start_menu, NG_BUTTON, 20, 92, 136, 100),
                       "文件管理器", NG_ICON_FILES, on_launch_files);
    ng_button_icon_image(b, nd_icon_get("files", 28));
    menu_entry_add(b, "文件管理器", "files");
    g_start_tiles[g_start_tile_n] = b; g_start_tile_app[g_start_tile_n++] = 0u;
    b = ng_button_icon(ng_create(g_start_menu, NG_BUTTON, 168, 92, 136, 100),
                       "任务管理器", NG_ICON_TASKS, on_launch_tasks);
    ng_button_icon_image(b, nd_icon_get("tasks", 28));
    menu_entry_add(b, "任务管理器", "task manager");
    g_start_tiles[g_start_tile_n] = b; g_start_tile_app[g_start_tile_n++] = 1u;
    b = ng_button_icon(ng_create(g_start_menu, NG_BUTTON, 316, 92, 136, 100),
                       "设置", NG_ICON_SETTINGS, on_launch_settings);
    ng_button_icon_image(b, nd_icon_get("settings", 28));
    menu_entry_add(b, "设置", "settings");
    g_start_tiles[g_start_tile_n] = b; g_start_tile_app[g_start_tile_n++] = 2u;
    b = ng_button_icon(ng_create(g_start_menu, NG_BUTTON, 20, 202, 136, 100),
                       "网络", NG_ICON_NET, on_launch_net);
    ng_button_icon_image(b, nd_icon_get("net", 28));
    menu_entry_add(b, "网络", "network");
    g_start_tiles[g_start_tile_n] = b; g_start_tile_app[g_start_tile_n++] = 3u;
    b = ng_button_icon(
        ng_create(g_start_menu, NG_BUTTON, 168, 202, 136, 100),
        "控件演示", NG_ICON_AUTO, on_open_demo);
    menu_entry_add(b, "控件演示", "widgets");
    g_start_tiles[g_start_tile_n] = b; g_start_tile_app[g_start_tile_n++] = 7u;
    if (install_available()) {
      b = ng_button_icon(ng_create(g_start_menu, NG_BUTTON, 316, 202, 136, 100),
                         "安装系统", NG_ICON_INSTALL, on_launch_install);
      ng_button_icon_image(b, nd_icon_get("setup", 28));
      menu_entry_add(b, "安装系统", "install");
      g_start_tiles[g_start_tile_n] = b; g_start_tile_app[g_start_tile_n++] = 8u;
    }
  }

  ng_label(ng_create(g_start_menu, NG_LABEL, 20, 316, 200, 20), "推荐",
           ctx->theme.text, 1);
  menu_entry_add(ng_button(ng_create(g_start_menu, NG_BUTTON, 20, 344, 440, 34),
                           "控件与列表", on_open_widgets), "控件与列表",
                 "controls");
  menu_entry_add(ng_button(ng_create(g_start_menu, NG_BUTTON, 20, 386, 440, 34),
                           "控件演示", on_open_demo), "控件演示", "widgets");
  menu_entry_add(ng_button(ng_create(g_start_menu, NG_BUTTON, 20, 428, 440, 34),
                           "关于本系统", on_about), "关于本系统", "about");
  menu_entry_add(ng_button(ng_create(g_start_menu, NG_BUTTON, 20, 470, 210, 34),
                           "终端", on_launch_terminal), "终端", "terminal");
  menu_entry_add(ng_button(ng_create(g_start_menu, NG_BUTTON, 240, 470, 210, 34),
                           "设备管理器", on_launch_devmgmt), "设备管理器",
                 "devices");

  {
    ng_widget_t *line = ng_panel(
        ng_create(g_start_menu, NG_PANEL, 20, 512, 440, 1), ctx->theme.win_border);
    (void)line;
  }
  ng_label(ng_create(g_start_menu, NG_LABEL, 20, 526, 220, 20),
           session_live() ? ND_L("Live 会话", "Live session") : "Novus 用户",
           ctx->theme.text_dim, 1);
  {
    ng_widget_t *ic;

    ic = ng_icon(ng_create(g_start_menu, NG_ICON, 372, 520, 36, 36),
                 NG_ICON_SETTINGS, 20, on_launch_settings);
    ng_icon_image(ic, nd_icon_get("settings", 20));
    ic = ng_icon(ng_create(g_start_menu, NG_ICON, 416, 520, 36, 36),
                 NG_ICON_POWER, 20, on_shutdown);
    ng_icon_image(ic, nd_icon_get("power", 20));
  }

  /* Quick settings: theme, accent, wallpaper, network, power. */
  g_quick = ng_panel(ng_create(ctx->root, NG_PANEL, qx, qy, ND_QUICK_W,
                              ND_QUICK_H), ctx->theme.win_bg);
  ng_panel_frame(g_quick, 1);
  ng_set_overlay(g_quick, 1);
  ng_label(ng_create(g_quick, NG_LABEL, 20, 16, 240, 20), "快速设置",
           ctx->theme.text, NG_TEXT_SCALE);
  ng_label(ng_create(g_quick, NG_LABEL, 20, 54, 120, 16), "主题",
           ctx->theme.text_dim, 1);
  {
    /* ng_button draws its caption at NG_TEXT_SCALE, and a CJK glyph is
     * 32 px there: "跟随时间" is 128 px wide, so the old 100 px button let
     * the text run 14 px past each edge and paint over the neighbouring
     * button's border. Size every button from its own caption instead; the
     * row still starts at the card's 20 px margin and ends before it. */
    const char   *mode_text[3] = {ND_L("浅色", "Light"), ND_L("深色", "Dark"),
                                  ND_L("跟随时间", "Auto")};
    ng_action_fn  mode_acts[3] = {on_mode_light, on_mode_dark, on_mode_auto};
    INT32         bx = 20;

    for (i = 0; i < 3; i++) {
      INT32 bw = (INT32)nd_text_width(mode_text[i], NG_TEXT_SCALE) + 8;

      ng_button(ng_create(g_quick, NG_BUTTON, bx, 74, bw, 32), mode_text[i],
                mode_acts[i]);
      bx += bw + 8;
    }
  }
  ng_label(ng_create(g_quick, NG_LABEL, 20, 118, 120, 16), "强调色",
           ctx->theme.text_dim, 1);
  {
    ng_action_fn accent_acts[8] = {on_accent0, on_accent1, on_accent2, on_accent3,
                                   on_accent4, on_accent5, on_accent6, on_accent7};

    for (i = 0; i < 8; i++) {
      ng_swatch(ng_create(g_quick, NG_SWATCH, 20 + i * 38, 140, 32, 32),
                g_accents[i], nd_theme_accent() == g_accents[i],
                accent_acts[i]);
    }
  }
  ng_label(ng_create(g_quick, NG_LABEL, 20, 182, 120, 16), "壁纸",
           ctx->theme.text_dim, 1);
  {
    /* One swatch per embedded photo; the theme's paper colour stands in
     * for the image until it is decoded.
     *
     * Twelve swatches do not fit on one 340 px row (6 * 38 + 32 = 260 is
     * the practical limit), and the table has to carry a handler for every
     * index: a short table leaves entries 7..11 NULL and a click on one of
     * them jumps through a null pointer. */
    static ng_action_fn paper_acts[ND_WALLPAPER_COUNT] = {
      on_paper0, on_paper1, on_paper2, on_paper3, on_paper4, on_paper5,
      on_paper6, on_paper7, on_paper8, on_paper9, on_paper10, on_paper11
    };
    int pi;

    for (pi = 0; pi < ND_WALLPAPER_COUNT; pi++) {
      ng_swatch(ng_create(g_quick, NG_SWATCH, 20 + (pi % 6) * 38,
                          204 + (pi / 6) * 38, 32, 32),
                nd_theme_paper_top(pi), (int)nd_theme_wallpaper() == pi,
                paper_acts[pi]);
    }
  }
  g_status_label = ng_label(ng_create(g_quick, NG_LABEL, 20, 286, 300, 16),
                            g_status_text, ctx->theme.text_dim, 1);
  {
    const nd_dock_cfg_t *dc = nd_dock_cfg();
    static const char *const align_lbl[3] = {"居左", "居中", "居右"};
    static const char *const size_lbl[3] = {"小号", "中号", "大号"};
    static const char *const op_lbl[3] = {"玻璃", "磨砂", "不透明"};
    ng_action_fn align_act[3] = {on_dock_align_l, on_dock_align_c,
                                 on_dock_align_r};
    ng_action_fn size_act[3] = {on_dock_size_s, on_dock_size_m,
                                on_dock_size_l};
    ng_action_fn op_act[3] = {on_dock_op_g, on_dock_op_f, on_dock_op_s};
    const char *comp_lbl[4];
    ng_action_fn comp_act[4] = {on_dock_search, on_dock_tray, on_dock_clock,
                                on_dock_dots};
    INT32 ry = ND_QUICK_ROW_Y;

    ng_label(ng_create(g_quick, NG_LABEL, 20, ND_QUICK_DOCK_Y, 300, 16),
             "Dock 栏", ctx->theme.text_dim, 1);
    for (i = 0; i < 3; i++) {
      ng_button(ng_create(g_quick, NG_BUTTON, 20 + i * 104, ry,
                          ND_QUICK_BTN_W, ND_QUICK_BTN_H),
                align_lbl[i], align_act[i]);
    }
    ry += ND_QUICK_ROW_GAP;
    for (i = 0; i < 3; i++) {
      ng_button(ng_create(g_quick, NG_BUTTON, 20 + i * 104, ry,
                          ND_QUICK_BTN_W, ND_QUICK_BTN_H),
                size_lbl[i], size_act[i]);
    }
    ry += ND_QUICK_ROW_GAP;
    for (i = 0; i < 3; i++) {
      ng_button(ng_create(g_quick, NG_BUTTON, 20 + i * 104, ry,
                          ND_QUICK_BTN_W, ND_QUICK_BTN_H),
                op_lbl[i], op_act[i]);
    }
    ry += ND_QUICK_ROW_GAP;
    ng_button(ng_create(g_quick, NG_BUTTON, 20, ry, 144, ND_QUICK_BTN_H),
              dc->auto_hide ? "自隐 开" : "自隐 关", on_dock_autohide);
    ng_button(ng_create(g_quick, NG_BUTTON, 172, ry, 144, ND_QUICK_BTN_H),
              "恢复默认", on_dock_reset);
    ry += ND_QUICK_ROW_GAP;
    comp_lbl[0] = dc->show_search ? ND_L("搜开", "Srch+") : ND_L("搜关", "Srch-");
    comp_lbl[1] = dc->show_tray ? ND_L("盘开", "Tray+") : ND_L("盘关", "Tray-");
    comp_lbl[2] = dc->show_clock ? ND_L("时开", "Clk+") : ND_L("时关", "Clk-");
    comp_lbl[3] = dc->show_dots ? ND_L("点开", "Dot+") : ND_L("点关", "Dot-");
    for (i = 0; i < 4; i++) {
      ng_button(ng_create(g_quick, NG_BUTTON, 20 + i * 76, ry, 72,
                          ND_QUICK_BTN_H),
                comp_lbl[i], comp_act[i]);
    }
  }
  ng_button(ng_create(g_quick, NG_BUTTON, 20, ND_QUICK_SESSION_Y, 78,
                      ND_QUICK_BTN_H), ND_L("锁定", "Lock"), on_session_lock);
  ng_button(ng_create(g_quick, NG_BUTTON, 102, ND_QUICK_SESSION_Y, 78,
                      ND_QUICK_BTN_H), ND_L("切换", "Switch"), on_session_switch);
  ng_button(ng_create(g_quick, NG_BUTTON, 184, ND_QUICK_SESSION_Y, 78,
                      ND_QUICK_BTN_H), ND_L("注销", "Logout"), on_session_logout);
  ng_button(ng_create(g_quick, NG_BUTTON, 20, ND_QUICK_BTN_Y, ND_QUICK_BTN_W,
                      ND_QUICK_BTN_H), "重启", on_reboot);
  ng_button(ng_create(g_quick, NG_BUTTON, 120, ND_QUICK_BTN_Y, ND_QUICK_BTN_W,
                      ND_QUICK_BTN_H), "关机", on_shutdown);
  {
    /* Same rectangle for the drawing and for anything that later asks
     * where the power target is: the icon no longer sits 4 px above the
     * button row it belongs to. */
    nd_rect_t pr = quick_power_rect(qx, qy);

    ng_icon_image(
        ng_icon(ng_create(g_quick, NG_ICON, pr.x - qx, pr.y - qy, pr.w, pr.h),
                NG_ICON_POWER, 20, on_shutdown),
        nd_icon_get("power", 18));
  }

  /* Taskbar: one floating pill. Centre apps, clock and quick settings on
   * the right, search on the left. Running dots sit under their app. Every
   * offset comes from the scaled layout so hit regions stay aligned with
   * the pixels after a resolution change. */
  {
    const nd_dock_cfg_t *dc = nd_dock_cfg();
    INT32                k = (INT32)nd_dock_scale();
    ng_widget_t *bar = ng_panel(ng_create(ctx->root, NG_PANEL, tx, ty, tw, th),
                                ctx->theme.win_bg);
    INT32        icon_y = ty + dock_s(6, k);
    INT32        tray_y = ty + dock_s(10, k);
    UINT32       glyph = (UINT32)dg.glyph;
    UINT32       small = (UINT32)ng_ui_px(20);

    ng_panel_frame(bar, 1);
    ng_panel_glass(bar, (int)dc->opacity);
    dock_add(bar);
    {
      ng_widget_t *ic;

      ic = ng_icon(ng_create(ctx->root, NG_ICON, tx + dg.start_x, icon_y,
                             dg.icon, dg.icon),
                   NG_ICON_START, glyph, on_start);
      g_start_btn = ic;
      ng_icon_image(ic, nd_icon_get("start", glyph));
      dock_add(ic);
      if (dc->show_search && dg.search_x >= 0) {
        ic = ng_icon(ng_create(ctx->root, NG_ICON, tx + dg.search_x, icon_y,
                               dg.icon, dg.icon),
                     NG_ICON_SEARCH, small, on_start);
        ng_icon_image(ic, nd_icon_get("search", small));
        dock_add(ic);
      }
    }

    {
      static const ng_icon_kind_t kinds[7] = {
          NG_ICON_FILES, NG_ICON_TASKS, NG_ICON_SETTINGS, NG_ICON_NET,
          NG_ICON_TERM, NG_ICON_DEVICES, NG_ICON_SEARCH};
      static const char *const icon_names[7] = {"files", "tasks", "settings",
                                                "net", "term", "devices",
                                                "browser"};
      ng_action_fn acts[7] = {on_launch_files, on_launch_tasks,
                              on_launch_settings, on_launch_net,
                              on_launch_terminal, on_launch_devmgmt,
                              on_launch_browser};
      INT32 dot_w = dock_s(16, k);
      INT32 dot_h = dock_s(3, k);

      for (i = 0; i < 7; i++) {
        INT32        ax = tx + dg.app_x + i * dg.step;
        ng_widget_t *ic = ng_icon(
            ng_create(ctx->root, NG_ICON, ax, icon_y, dg.icon, dg.icon),
            kinds[i], glyph, acts[i]);

        ng_icon_image(ic, nd_icon_get(icon_names[i], glyph));
        dock_add(ic);
        if (dc->show_dots) {
          g_run_dot[i] = ng_panel(
              ng_create(ctx->root, NG_PANEL,
                        ax + (dg.icon - dot_w) / 2, ty + th - dock_s(7, k),
                        dot_w, dot_h),
              nd_theme_accent());
          dock_add(g_run_dot[i]);
        }
      }
    }

    /* Right cluster, in the Windows 11 order: network, volume, then the
     * clock as two right-aligned rows (time over date). The icons are
     * real images - nd_icon_get pulls /Novus/icons/<name>.ico or falls
     * back to the built-in blob - so the shell no longer draws them from
     * a vector shape. Each piece is only built when the dock config has
     * its component switched on. */
    if (dc->show_tray && dg.tray_icon_x >= 0) {
      g_net_icon_w = ng_icon(
          ng_create(ctx->root, NG_ICON, tx + dg.tray_icon_x, tray_y,
                    dg.tray_icon, dg.tray_icon),
          NG_ICON_WIFI, small, on_quick);
      g_vol_icon_w = ng_icon(
          ng_create(ctx->root, NG_ICON,
                    tx + dg.tray_icon_x + dg.tray_icon + dock_s(4, k),
                    tray_y, dg.tray_icon, dg.tray_icon),
          NG_ICON_VOLUME, small, on_volume);
      dock_add(g_net_icon_w);
      dock_add(g_vol_icon_w);
    }
    /* Time over date, both at the same small size and right aligned, so
     * the pair reads as one block the way Windows 11 draws it. */
    if (dc->show_clock && dg.clock_x >= 0) {
      g_clock_label = ng_label(
          ng_create(ctx->root, NG_LABEL, tx + dg.clock_x, ty + dock_s(9, k),
                    dg.clock_w, dg.clock_h), g_clock, ctx->theme.text_dim, 1);
      g_clock_label->u.label.align = 2; /* right aligned */
      g_date_label = ng_label(
          ng_create(ctx->root, NG_LABEL, tx + dg.clock_x, ty + dock_s(31, k),
                    dg.clock_w, dg.clock_h), g_date, ctx->theme.text_dim, 1);
      g_date_label->u.label.align = 2;
      dock_add(g_clock_label);
      dock_add(g_date_label);
    }
    /* Notification bell sits to the right of the clock and opens the
     * center. It stays available even when the tray/clock are disabled. */
    g_notify_btn = ng_icon(
        ng_create(ctx->root, NG_ICON, tx + dg.notify_x, tray_y,
                  dg.tray_icon, dg.tray_icon),
        NG_ICON_NOTIFY, small, on_notify);
    dock_add(g_notify_btn);
  }

  /* Global shortcut preview card (Ctrl+Alt+K by default). Built hidden with
   * the rest of the overlays and rebuilt whenever nd_hotkey_version()
   * moves, so rebinding in Settings shows the new chord immediately. */
  {
    INT32 hkw = 470;
    INT32 hkh = 356;
    INT32 hx = (screen->w - hkw) / 2;
    INT32 hy = (screen->h - hkh) / 2;
    INT32 i;

    if (hx < 8) hx = 8;
    if (hy < 8) hy = 8;
    g_hotkey_card = ng_panel(ng_create(ctx->root, NG_PANEL, hx, hy, hkw, hkh),
                             ctx->theme.win_bg);
    ng_panel_frame(g_hotkey_card, 1);
    ng_set_overlay(g_hotkey_card, 1);
    ng_label(ng_create(g_hotkey_card, NG_LABEL, 20, 14, 260, 22),
             ND_L("全局快捷键", "Keyboard shortcuts"), ctx->theme.text,
             NG_TEXT_SCALE);
    {
      ng_widget_t *hint = ng_label(
          ng_create(g_hotkey_card, NG_LABEL, 250, 17, hkw - 270, 18),
          ND_L("Settings → 快捷键", "Settings → Shortcuts"),
          ctx->theme.text_dim, 1);

      hint->u.label.align = 2;
    }
    for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
      INT32 y = 50 + i * 34;
      const nd_hotkey_binding_t *hb = nd_hotkey_binding(i);
      ng_widget_t *chord;

      if (i > 0) {
        ng_panel(ng_create(g_hotkey_card, NG_PANEL, 20, y - 7, hkw - 40, 1),
                 ctx->theme.win_border);
      }
      ng_label(ng_create(g_hotkey_card, NG_LABEL, 20, y, 190, 20),
               hotkey_action_label(i), ctx->theme.text, 1);
      hotkey_chord_text(i, g_hotkey_chords[i], sizeof(g_hotkey_chords[i]));
      chord = ng_label(ng_create(g_hotkey_card, NG_LABEL, 210, y, hkw - 230,
                                 20),
                       g_hotkey_chords[i],
                       (hb != 0 && hb->enabled != 0u) ? ctx->theme.accent
                                                      : ctx->theme.text_dim,
                       1);
      chord->u.label.align = 2;
    }
    ng_label(ng_create(g_hotkey_card, NG_LABEL, 20, 300, 300, 18),
             ND_L("可在 设置 → 快捷键 中自定义与检测冲突",
                  "Rebind and check conflicts in Settings → Shortcuts"),
             ctx->theme.text_dim, 1);
    ng_button(ng_create(g_hotkey_card, NG_BUTTON, hkw - 104, 318, 84, 24),
              ND_L("关闭 (Esc)", "Close (Esc)"), on_hotkey_close);
  }

  g_menu = ng_menu(ctx->root, on_menu_context, on_menu_select);
  ng_layout();
  clock_refresh();
  running_refresh();
  status_refresh();
  ng_show(g_win_demo, 0);
  ng_show(g_win_widgets, 0);
  ng_show(g_start_menu, 0);
  ng_show(g_quick, 0);
  ng_show(g_hotkey_card, 0);
}

/* ---- dock, and the two transitions ------------------------------------ */

INT32 nd_dock_span(void) {
  nd_surface_t *s = nd_canvas();
  INT32         top = 0x7FFFFFFF;
  INT32         i;
  INT32         h;

  if (g_dock_n == 0) {
    return 0;
  }
  if (s == 0) {
    s = nd_screen();
  }
  h = (s != 0) ? s->h : 768;
  for (i = 0; i < g_dock_n; i++) {
    if (g_dock_base[i].y < top) {
      top = g_dock_base[i].y;
    }
  }
  /* Enough to clear the bottom edge and the pill's shadow ring. */
  return (h - top) + 24;
}

void nd_dock_shift(INT32 dy) {
  nd_rect_t band = nd_rect(0, 0, 0, 0);
  INT32     i;

  if (g_dock_n == 0) {
    return;
  }
  for (i = 0; i < g_dock_n; i++) {
    nd_rect_t was = g_dock[i]->abs;

    g_dock[i]->rect.y = g_dock_base[i].y + dy;
    band = nd_rect_union(band, was);
    band = nd_rect_union(band, nd_rect(g_dock_base[i].x,
                                       g_dock_base[i].y + dy,
                                       g_dock_base[i].w, g_dock_base[i].h));
  }
  ng_layout();
  /* The pill's shadow ring reaches outside its rectangle; without it the
   * old position would leave a faint halo behind the moving dock. */
  band = nd_rect(band.x - 20, band.y - 20, band.w + 40, band.h + 40);
  ng_damage(band);
}

void nd_shell_close_overlays(void) {
  if (g_start_menu != 0) {
    ng_show(g_start_menu, 0);
  }
  if (g_quick != 0) {
    ng_show(g_quick, 0);
  }
  g_hotkey_open = 0;
  if (g_hotkey_card != 0) {
    ng_show(g_hotkey_card, 0);
  }
  notify_set_open(0);
  /* The shutdown owns the screen from here: a context menu left open
   * would be composited above the fade, and a hovered or pressed tray
   * widget (network, volume) would carry its highlight into the first
   * frame. Drop both, then rerender. */
  nd_shell_menu_close();
  ng_pointer_reset();
}

/* One sleep for both transitions. The scheduler tick is 10 ms, which is
 * the resolution the animations are authored at; a machine whose timer
 * has not started yet falls out through the guard instead of hanging. */
void nd_wait_ms(UINT32 ms) {
  UINT64 target = sched_ticks() + ((UINT64)ms + 9u) / 10u;
  UINT32 guard = 0;

  while (sched_ticks() < target) {
    if (guard++ > 40000000u) {
      return;
    }
    __asm__ volatile("sti; hlt");
  }
}

static UINT32 ease_out(UINT32 p) {
  /* Ease-out cubic on a 0..1000 scale: fast first, settling at the end -
   * the same curve windows use when they open. */
  UINT32 q = 1000u - p;

  return 1000u - (q * q * q) / 1000000u;
}

void nd_boot_transition(void) {
  nd_surface_t *canvas = nd_canvas();
  nd_surface_t *screen = nd_screen();
  nd_rect_t     full;
  nd_rect_t     band;
  INT32         span;
  INT32         i;
  /* The hand-over used to be a 23-frame full-screen crossfade. A full-screen
   * present copies the whole scanout into write-combining framebuffer memory;
   * on the real machine that copy costs longer than a refresh interval, so
   * twenty-three of them read as a frame being painted in downwards one row
   * after another, seconds long. Now the desktop appears in a single present
   * and only the dock band - the only pixels that still move - is repainted
   * while it rises. Total cost: one full copy plus a dozen slivers of the
   * bottom fifty-odd rows. */
  const INT32   rise_frames = 10;

  if (canvas == 0 || screen == 0) {
    return;
  }
  full = nd_rect(0, 0, canvas->w, canvas->h);
  span = nd_dock_span();

  /* The boot animation ends here, not at ExitBootServices: the rail has just
   * been filled to 100% by the caller, and this closes it out by dimming the
   * splash to black with the mark still on it. Frame zero below is then the
   * desktop, which rises out of the black boot screen instead of out of a
   * frame's worth of rubbish. */
  nd_boot_anim_close();

  /* Phase one: the finished desktop is already on the canvas - nd_demo_init()
   * composed it before calling here - with the dock parked off the bottom
   * edge, and one present puts it on the glass. */
  /* Phase one: the desk crossfades up out of the boot screen. The finished
   * desktop is already on the canvas - nd_demo_init() composed it before
   * calling here - and the boot field is laid over it at falling opacity, so
   * the mark dims and the picture behind it brightens in the same frames.
   * Five full presents at the cost of a memcpy each: the copy is the one
   * place a slow present is still visible, which is why it is done here and
   * not six times behind a dimmed screen. */
  nd_dock_shift(span);
  {
    /* One present of the whole desk, and that is the whole hand-over. The
     * earlier version re-stamped the splash's mark over the finished
     * desktop and then dissolved it, which on the glass read as the logo
     * still sitting on the wallpaper after the picture had come up and
     * vanishing a frame later. nd_boot_anim_close() has already faded that
     * mark to black on black, so there is nothing left to dissolve: the
     * desktop simply arrives complete, dock still parked below the edge. */
    UINT64 t0;

    nd_surface_reset_clip(canvas);
    nd_demo_paint(full);
    t0 = nd_tsc();
    nd_present(full);
    nd_frame_timing("fade", t0, nd_tsc(), (UINT32)full.w, (UINT32)full.h);
    /* Let the glass settle on the still picture before the only moving
     * band starts, so a slow full-screen copy cannot be read as the dock
     * flashing in and out of the first rise frames. */
    nd_wait_ms(40);
  }
  nd_surface_reset_clip(canvas);
  nd_demo_paint(full);
  {
    UINT64 t0 = nd_tsc();

    nd_present(full);
    nd_frame_timing("frame-out", t0, nd_tsc(),
                    (UINT32)full.w, (UINT32)full.h);
  }

  /* Phase two: the dock rises through the bottom band, and nothing above that
   * band changes between frames, so each frame presents the band alone -
   * the pill plus the distance it travels - rather than the whole screen. */
  band = nd_rect(0, full.h - span, full.w, span);
  if (band.y < 0) {
    band.y = 0;
    band.h = full.h;
  }
  for (i = 1; i <= rise_frames; i++) {
    UINT32 p = ease_out(((UINT32)i * 1000u) / (UINT32)rise_frames);
    INT32  dy = span - (INT32)(((UINT64)span * p) / 1000u);
    UINT64 t0 = nd_tsc();

    nd_dock_shift(dy);
    nd_demo_paint(band);
    nd_present(band);
    nd_frame_timing("frame-in", t0, nd_tsc(),
                    (UINT32)band.w, (UINT32)band.h);
    nd_wait_ms(16);
  }
  {
    UINT64 t0 = nd_tsc();

    nd_dock_shift(0);
    nd_demo_paint(band);
    nd_present(band);
    nd_frame_timing("frame-final", t0, nd_tsc(),
                    (UINT32)band.w, (UINT32)band.h);
  }
  /* The frame above is the desktop itself, pixel for pixel - the same picture
   * nd_demo_init() is about to log as painted. That is the contract the boot
   * animation ends on: its last frame is the desktop's first frame, which is
   * why nothing can jump or flash between the two. Reported on the log with
   * the frame count and the TSC stamp of the hand-over so a smoke run can
   * check the ordering. */
  kputs("[BA] timeline end frames=");
  kputs_hex((UINT64)rise_frames + 2u);
  kputs(" veil=0 last=desktop tsc=");
  kputs_hex(nd_tsc());
  kputs("\n");
}

void nd_demo_init(void) {
  nd_surface_t *screen = nd_screen();
  nd_surface_t *frame = nd_canvas();
  ng_ctx_t     *ctx;
  nd_rect_t     full;

  novus_timeline("demo init start");
  g_demo_ready = 0;
  g_hotkey_open = 0;
  if (screen == 0) {
    return;
  }
  /* Decode the wallpaper for this screen size before the first frame; a
   * failure just leaves the gradient in place. Timed once so a slow JPEG
   * is not mistaken for a slow framebuffer present. */
  {
    UINT64 t0 = nd_tsc();

    nd_wallpaper_init(screen->w, screen->h);
    nd_frame_timing("wallpaper-init", t0, nd_tsc(),
                    (UINT32)screen->w, (UINT32)screen->h);
  }
  nd_input_init();
  /* The desktop is composed into the off-screen buffer, not painted onto
   * the glass: the boot splash stays visible until the first frame is
   * complete. */
  ctx = ng_init(frame);
  if (ctx == 0) {
    kputs("[ND] demo: GUI init failed\n");
    return;
  }
  nd_ime_init();
  build_desktop(screen, ctx);
  ng_render_all();
  nd_cursor_set(screen->w / 2, screen->h / 3);
  nd_cursor_draw();
  g_demo_ready = 1;
  g_theme_seen = nd_theme_version();
  g_lang_seen = nd_lang_version();
  g_dock_seen = nd_dock_version();
  g_hotkey_seen = nd_hotkey_version();
  g_notify_seen = nd_notify_version();
  g_autohide_y = 0;

  /* The boot animation's last authored step: the rail reaches 100% and the
   * line says what the machine has arrived at, one frame before the dim and
   * the desktop. Everything before this was progress; this is the end. */
  nd_boot_stage(100, "桌面就绪");
  /* One present for the whole desktop: the boot splash is replaced by a
   * finished picture, never by a half-built one. The text console that
   * stood in for it on a machine without a splash gives the screen up in
   * the same instant. */
  fbcon_end();
  /* The hand-over, with every frame a complete one.
   *
   * It used to be a logo that faded over the wallpaper plus a dock lifted
   * through eight band-only presents. Every partial copy on this laptop's
   * scanout lands as a visible step, so the logo appeared to sit on the
   * finished wallpaper and then blink out, and the dock arrived, vanished
   * and arrived again. The animation is kept, but each frame now composes
   * the whole desktop into the off-screen buffer and presents all of it:
   * the screen only ever shows finished pictures, so nothing can flicker
   * whatever the scanout costs.
   *
   * On a machine with no off-screen buffer every paint is a direct scanout
   * write and a full-frame animation would be seen as the picture being
   * drawn a row at a time - that machine gets the cut instead.
   * Runs before nd_boot_splash_end() so the splash still reports the logo
   * rectangle it drew. */
  full = nd_rect(0, 0, frame->w, frame->h);
  if (nd_canvas_buffered() && nd_framebuffer_is_wc()) {
    /* B-24: four steps, not eight. The rise is cosmetic and it sits between
     * "the machine has finished booting" and "the desktop accepts input" -
     * every step is a whole-screen compose plus a whole-screen present plus
     * an 18 ms wait. Measured in QEMU, one step is ~20 ms of paint and ~15 ms
     * of present on top of the wait, so halving the count hands back roughly
     * a tenth of a second on every machine and more wherever a present is not
     * free. The motion still reads as a rise (ease_out over four frames),
     * which is the whole point of keeping any of it. */
    const INT32 rise_steps = 4;
    INT32       i;
    INT32       span = nd_dock_span();

    /* Wallpaper, one present: the first finished frame IS the desktop,
     * with no veil and no partial passes. The dimming ramp that used to
     * run here was four whole-screen copies on a scanout that can be
     * uncached - on the laptop it was slow enough to watch the picture
     * come up row by row, which is worse than no animation at all. */
    nd_dock_shift(span);
    for (i = 1; i <= rise_steps; i++) {
      UINT64 t0 = nd_tsc();
      UINT32 p = ease_out(((UINT32)i * 1000u) / (UINT32)rise_steps);

      nd_dock_shift(span - (INT32)(((UINT64)span * (UINT64)p) / 1000u));
      nd_surface_reset_clip(frame);
      nd_demo_paint(full);
      nd_present(full);
      nd_frame_timing("rise", t0, nd_tsc(), (UINT32)full.w, (UINT32)full.h);
      nd_wait_ms(18);
    }
    nd_dock_shift(0);
    kputs("[BA] handover: wallpaper in one frame, dock rise\n");
  } else {
    /* Uncached scanout or no off-screen buffer: every frame is expensive
     * and visibly drawn, so the desktop appears in a single present. */
    kputs("[BA] handover: single present (slow scanout)\n");
  }
  /* The last frame is the desktop at rest, whichever path ran. */
  nd_dock_shift(0);
  nd_surface_reset_clip(frame);
  nd_demo_paint(full);
  nd_present(full);
  nd_boot_splash_end();
  klog_emit(KLOG_INFO, "[ND] demo desktop painted");
  {
    nd_frame_stats_t st;

    nd_frame_stats(&st);
    kputs("[NDF] totals frames=");
    kputs_hex(st.frames);
    kputs(" cycles=");
    kputs_hex(st.cycles);
    kputs(" pixels=");
    kputs_hex(st.pixels);
    kputs(" max_cycles=");
    kputs_hex(st.max_cycles);
    kputs("\n");
  }
}

/* Rebuild the shell after a light/dark or accent change. Client windows
 * belong to the WM and survive; the shell's demo windows are recreated
 * hidden. The widget pool has no per-widget repaint hook, so rebuilding is
 * both simpler and more predictable than walking 80 widgets to recolour
 * them. */
void nd_demo_theme_sync(void) {
  nd_surface_t *canvas = nd_canvas();
  ng_ctx_t     *ctx;
  int           reopen_quick = g_reopen_quick;
  int           reopen_hotkey = g_hotkey_open;

  if (!g_demo_ready || canvas == 0) {
    return;
  }
  g_reopen_quick = 0;
  g_win_demo = 0;
  g_win_widgets = 0;
  g_start_menu = 0;
  g_quick = 0;
  g_hotkey_card = 0;
  g_clock_label = 0;
  g_date_label = 0;
  g_status_label = 0;
  g_net_icon_w = 0;
  g_start_btn = 0;
  g_vol_icon_w = 0;
  g_net_icon_name[0] = '\0';
  g_vol_icon_name[0] = '\0';
  memset(g_run_dot, 0, sizeof(g_run_dot));

  /* Rebuild into the compositor buffer, never onto the framebuffer: a
   * theme change repaints every widget, and doing that on the glass is
   * precisely the flicker the off-screen path exists to prevent. */
  ctx = ng_init(canvas);
  if (ctx == 0) {
    g_demo_ready = 0;
    return;
  }
  nd_ime_init();
  build_desktop(canvas, ctx);
  if (reopen_quick && g_quick != 0) {
    ng_show(g_quick, 1);
    ng_raise(g_quick);
  }
  if (reopen_hotkey && g_hotkey_card != 0) {
    g_hotkey_open = 1;
    ng_show(g_hotkey_card, 1);
    ng_raise(g_hotkey_card);
  }
  ng_render_all();
  /* ng_init() cleared the damage list, and ng_render_all() only drew into
   * the compositor buffer. Without this the new theme (and every dock
   * icon rebuilt from it) would stay off the glass until something else
   * happened to be damaged. */
  ng_damage(nd_rect(0, 0, canvas->w, canvas->h));
  g_theme_seen = nd_theme_version();
  g_lang_seen = nd_lang_version();
  g_dock_seen = nd_dock_version();
  g_hotkey_seen = nd_hotkey_version();
  g_notify_seen = nd_notify_version();
  g_autohide_y = 0;
  kputs("[ND] theme applied: ");
  kputs(nd_theme_is_dark() ? "dark\n" : "light\n");
}

int nd_demo_ready(void) { return g_demo_ready; }

/* A press on one of the buttons that opens a card must not also be treated
 * as "outside": the button fires on release and would see the card already
 * closed, then reopen it - the menu flashed and stayed open forever. */
static int shell_toggle_press(const nd_event_t *ev) {
  if (ev->type != ND_EV_MOUSE_DOWN) {
    return 0;
  }
  if (g_start_btn != 0 && nd_rect_contains(g_start_btn->abs, ev->x, ev->y)) {
    return 1;
  }
  if (g_net_icon_w != 0 && nd_rect_contains(g_net_icon_w->abs, ev->x, ev->y)) {
    return 1;
  }
  if (g_vol_icon_w != 0 && nd_rect_contains(g_vol_icon_w->abs, ev->x, ev->y)) {
    return 1;
  }
  if (g_notify_btn != 0 && nd_rect_contains(g_notify_btn->abs, ev->x, ev->y)) {
    return 1;
  }
  return 0;
}

void nd_demo_dispatch(const nd_event_t *ev) {
  /* Click trace. A press that lands nowhere useful is indistinguishable from
   * a press that landed somewhere else once the pointer is composited by the
   * GPU: the serial console is the only place the coordinates of a real click
   * show up, and a UI bug report ("I clicked the dock icon and nothing
   * happened") needs them to be answerable. Presses and releases are rare
   * enough to log all of them. */
  if (ev->type == ND_EV_MOUSE_DOWN || ev->type == ND_EV_MOUSE_UP) {
    kputs(ev->type == ND_EV_MOUSE_DOWN ? "[NDC] press at " : "[NDC] release at ");
    kputs_hex((UINT64)(UINT32)ev->x);
    kputs(",");
    kputs_hex((UINT64)(UINT32)ev->y);
    kputs(ev->type == ND_EV_MOUSE_DOWN ? " btn=" : " held=");
    kputs_hex((UINT64)ev->button);
    kputs("\n");
  }
  /* The lock screen (Rust session window) owns every interaction while the
   * session is locked; shell overlays and desktop widgets stay inert. */
  if (session_locked()) {
    return;
  }
  /* The notification center and its toast are custom overlay surfaces: a
   * press inside either is consumed here before widgets underneath see it. */
  if (notify_handle_mouse(ev)) {
    return;
  }
  /* A press anywhere outside an open card closes it, the way it does on
   * Windows - including a press on a window the card was covering. */
  if (ev->type == ND_EV_MOUSE_DOWN && !shell_toggle_press(ev)) {
    if (g_start_menu != 0 &&
        (g_start_menu->flags & NG_WF_VISIBLE) != 0u &&
        !nd_rect_contains(g_start_menu->abs, ev->x, ev->y)) {
      ng_show(g_start_menu, 0);
    }
    if (g_quick != 0 && (g_quick->flags & NG_WF_VISIBLE) != 0u &&
        !nd_rect_contains(g_quick->abs, ev->x, ev->y)) {
      ng_show(g_quick, 0);
    }
    if (g_hotkey_card != 0 &&
        (g_hotkey_card->flags & NG_WF_VISIBLE) != 0u &&
        !nd_rect_contains(g_hotkey_card->abs, ev->x, ev->y)) {
      g_hotkey_open = 0;
      ng_show(g_hotkey_card, 0);
    }
    if (g_notify_open) {
      nd_surface_t *s = notify_surface();

      if (s != 0 && !nd_rect_contains(notify_panel_rect(s), ev->x, ev->y)) {
        notify_set_open(0);
      }
    }
  }
  if (g_demo_ready) {
    ng_dispatch(ev);
  }
}

/* See nd.h: the WM asks this after handing the shell a press, so the keyboard
 * follows the search box instead of staying with whatever window was last
 * clicked. */
int nd_demo_wants_keys(void) {
  ng_widget_t *w;

  if (!g_demo_ready) {
    return 0;
  }
  w = ng_focus_get();
  return (w != 0 && w->type == NG_TEXTBOX) ? 1 : 0;
}

/* Esc dismisses whatever card the shell has open, and says whether it did.
 * The start menu hands the keyboard to its search box the moment the box is
 * clicked (shell_input clears the window focus so letters reach the box), and
 * from then on the key arrives with no widget that knows what to do with it:
 * the box ignores Esc and the card stayed up until the mouse closed it. The
 * card is the shell's, so the shell decides - but only when one is actually
 * open, so a window that uses Esc (the browser cancelling an address edit,
 * nsh closing its completion menu) still gets the key when nothing is up. */
int nd_demo_escape(void) {
  int open = 0;

  if (!g_demo_ready) {
    return 0;
  }
  if (g_start_menu != 0 && (g_start_menu->flags & NG_WF_VISIBLE) != 0u) {
    open = 1;
  }
  if (g_quick != 0 && (g_quick->flags & NG_WF_VISIBLE) != 0u) {
    open = 1;
  }
  if (g_hotkey_card != 0 &&
      (g_hotkey_card->flags & NG_WF_VISIBLE) != 0u) {
    open = 1;
  }
  /* A context menu is a card too: the desktop and a window caption both open
   * one, it is dismissed by a click anywhere else, and Esc is the key every
   * other desktop uses to leave it. Without this the only way out of a menu
   * opened by a stray right click was to click somewhere harmless. */
  if (g_menu != 0 && (g_menu->flags & NG_WF_VISIBLE) != 0u) {
    open = 1;
  }
  if (g_notify_open) {
    open = 1;
  }
  if (open != 0) {
    overlays_close();
    nd_shell_menu_close();
    /* One line, because "Esc did nothing" and "Esc closed something" look the
     * same in a screenshot taken a second later, and the WM's key log only
     * covers keys that went to a window. */
    kputs("[ND] esc consumed by the shell\n");
  }
  return open;
}

/* KDE Plasma puts an application/command search a single shortcut away:
 * Alt+Space opens the launcher with the search box already focused, so typing
 * filters the pinned apps and Enter launches the first match without a trip to
 * the mouse. The same shortcut toggles it closed. A fresh visit starts with an
 * empty query so the grid is never left greyed out from a previous search. */
int nd_demo_launcher_toggle(void) {
  int was_open;

  if (!g_demo_ready || g_start_menu == 0) {
    return 0;
  }
  nd_shell_menu_close();
  if (g_quick != 0 && (g_quick->flags & NG_WF_VISIBLE) != 0u) {
    ng_show(g_quick, 0);
  }
  g_hotkey_open = 0;
  if (g_hotkey_card != 0) {
    ng_show(g_hotkey_card, 0);
  }
  was_open = (g_start_menu->flags & NG_WF_VISIBLE) != 0u;
  if (was_open != 0) {
    overlays_close();
    ng_focus_set(0);
  } else {
    g_search[0] = '\0';
    menu_search_apply();
    ng_show(g_start_menu, 1);
    if (g_search_box != 0) {
      ng_focus_set(g_search_box);
    }
    kputs("[ND] launcher opened by shortcut\n");
  }
  ng_damage_widget(g_start_menu);
  return 1;
}

/* Ctrl+Alt+K (configurable): toggle the shortcut preview card. It lists
 * every action with its live binding from the hotkey framework, so the
 * card reflects a rebind made in Settings as soon as the shell rebuilds on
 * nd_hotkey_version(). Opening it dismisses the other cards, the same way
 * the launcher does. */
int nd_demo_hotkey_toggle(void) {
  int was_open;

  if (!g_demo_ready || g_hotkey_card == 0) {
    return 0;
  }
  was_open = (g_hotkey_card->flags & NG_WF_VISIBLE) != 0u;
  if (was_open != 0) {
    g_hotkey_open = 0;
    ng_show(g_hotkey_card, 0);
    ng_damage_widget(g_hotkey_card);
    return 1;
  }
  nd_shell_menu_close();
  if (g_start_menu != 0) {
    ng_show(g_start_menu, 0);
  }
  if (g_quick != 0) {
    ng_show(g_quick, 0);
  }
  g_hotkey_open = 1;
  ng_show(g_hotkey_card, 1);
  ng_raise(g_hotkey_card);
  ng_damage_widget(g_hotkey_card);
  kputs("[ND] hotkey preview opened\n");
  return 1;
}

int nd_demo_take_damage_region(nd_damage_t *out) {
  if (!g_demo_ready) {
    return 0;
  }
  return ng_take_damage_region(out);
}

int nd_demo_take_damage(nd_rect_t *out) {
  nd_damage_t d;

  nd_damage_reset(&d);
  if (!nd_demo_take_damage_region(&d)) {
    return 0;
  }
  if (out != 0) {
    *out = nd_damage_bounds(&d);
  }
  return 1;
}

void nd_demo_paint(nd_rect_t clip) {
  if (g_demo_ready) {
    static UINT32 paint_seq;

    paint_seq++;
    /* (d) The area this paint regenerates. A pointer move must produce a
     * small clip around the arrow, not zero and not a swallowed rect; a WM
     * menu focus change must produce the widget's rect. */
    if ((paint_seq <= 4u || (paint_seq % 60u) == 0u) &&
        (paint_seq <= 4u || !serial_is_quiet())) {
      kputs("[NDF] demo-paint#");
      kputs_hex(paint_seq);
      kputs(" ");
      kputs_hex((UINT64)(UINT32)clip.x);
      kputs(",");
      kputs_hex((UINT64)(UINT32)clip.y);
      kputs(" ");
      kputs_hex((UINT64)(UINT32)clip.w);
      kputs("x");
      kputs_hex((UINT64)(UINT32)clip.h);
      kputs("\n");
    }
    ng_render(clip);
#if !CONFIG_NOVUS_WM
    nd_demo_paint_overlay(clip);
#endif
  }
}

/* Input bytes are decoded into events before this loop; damage is composed
 * and presented only after queued events have updated widget state.
 *
 * The pointer contributes damage of its own (the rectangle it left and the
 * one it moved into). Merging that into the widget damage is what erases
 * the old arrow: it is repainted from the scene, not patched over. */
void nd_demo_tick(void) {
  nd_damage_t dmg;
  nd_rect_t   cd;
  nd_event_t  ev;
  nd_rect_t   bounds;
  UINT32      i;
  static int timeline_logged;
  static UINT32 frame_seq;
  UINT64 t0;

  if (!timeline_logged) {
    timeline_logged = 1;
    novus_timeline("demo tick start");
  }

  if (!g_demo_ready) {
    return;
  }
  nd_input_poll();
  while (nd_input_pop(&ev) != 0) {
    if (ev.type == ND_EV_MOUSE_MOVE) {
      nd_cursor_set(ev.x, ev.y);
    }
    nd_demo_dispatch(&ev);
  }
  {
    /* Periodic pointer state. A frozen pointer leaves no damage, so the tick
     * keeps printing this even when nothing moves; that is the whole point of
     * the line - silence here means the shell itself stopped ticking. */
    static UINT32 trace_seq;

    trace_seq++;
    if ((trace_seq % 60u) == 0u) {
      nd_input_trace();
    }
  }
  media_toast_service();
  (void)ng_tick();
  nd_damage_reset(&dmg);
  nd_demo_take_damage_region(&dmg);
  if (nd_cursor_take_damage(&cd)) {
    nd_damage_add(&dmg, cd);
  }
  if (!nd_damage_empty(&dmg)) {
    UINT32 i;
    UINT32 k = 0u;

    for (i = 0u; i < dmg.n; i++) {
      nd_rect_t r = nd_rect_intersect(dmg.r[i],
                                      nd_rect(0, 0, nd_canvas()->w,
                                              nd_canvas()->h));

      if (!nd_rect_empty(r)) {
        dmg.r[k] = r;
        k++;
      }
    }
    dmg.n = k;
  }
  if (!nd_damage_empty(&dmg)) {
    bounds = nd_damage_bounds(&dmg);
    t0 = nd_tsc();
    for (i = 0u; i < dmg.n; i++) {
      nd_demo_paint(dmg.r[i]);
    }
    nd_present_region(&dmg);
    frame_seq++;
    /* One line per steady-state frame is too much serial traffic; the
     * running counters in nd_present() cover the rest. Large repaints and
     * every 60th frame are enough to see a regression. */
    if (bounds.w * bounds.h >= 0x100000 || (frame_seq % 60u) == 0u) {
      nd_frame_timing("tick", t0, nd_tsc(),
                      (UINT32)bounds.w, (UINT32)bounds.h);
    }
  }
}

#endif /* !ND_SELFTEST_ONLY */

#else /* !CONFIG_NOVUS_GUI */

void nd_selftest(void) {
  kputs("[ND] GUI disabled, no widget self test\n");
}

void nd_demo_init(void) {}

void nd_demo_tick(void) {}

int nd_demo_ready(void) { return 0; }

void nd_demo_dispatch(const nd_event_t *ev) { (void)ev; }

int nd_demo_wants_keys(void) { return 0; }

int nd_demo_take_damage_region(nd_damage_t *out) {
  (void)out;
  return 0;
}

int nd_demo_take_damage(nd_rect_t *out) {
  (void)out;
  return 0;
}

void nd_demo_paint(nd_rect_t clip) { (void)clip; }

void nd_demo_paint_overlay(nd_rect_t clip) { (void)clip; }

int nd_demo_overlay_hit(INT32 x, INT32 y) { (void)x; (void)y; return 0; }

#endif /* CONFIG_NOVUS_GUI */
