/**
 * Novus OS - ARM64 Desktop Edition front end.
 *
 * Bootable PE32+/AArch64 UEFI GUI: attaches the firmware GOP framebuffer
 * through the portable reference display surface, paints a Novus-style
 * desktop (wallpaper, top bar, clock, desktop icons, dock, windows) and
 * drives it with firmware keyboard and optional SimplePointer input.
 * Windows: About, Terminal (shared command engine), Settings, System.
 */
#include "platform.h"
#include "gfx.h"
#include "arm64_shell.h"

#define DT "[ARM64] "

enum {
  WIN_ABOUT = 0,
  WIN_TERM,
  WIN_SETTINGS,
  WIN_SYSTEM,
  WIN_COUNT
};

#define TERM_LINES 32
#define TERM_COLS 64
#define TERM_HIST 16
#define ICON_COUNT 4
#define DOCK_COUNT 5

typedef struct {
  ref_color_t bg_top, bg_bot, panel, border, text, muted;
  ref_color_t window, title, accent, accent_text, danger, success;
} ui_palette_t;

typedef struct {
  arm64_platform_t *p;
  ref_surface_t *s;
  int W, H;

  int open[WIN_COUNT];
  int wx[WIN_COUNT], wy[WIN_COUNT], ww[WIN_COUNT], wh[WIN_COUNT];
  int active;
  int drag_win, drag_dx, drag_dy;

  int cursor_x, cursor_y;
  int prev_left;
  int icon_sel, icon_hover;
  int icon_rect[ICON_COUNT][4];
  int dock_rect[DOCK_COUNT][4];
  int dock_hover;
  int set_theme_rect[4];
  int set_accent_rect[5][4];
  int modal;          /* 0 none, 1 power confirmation */
  int modal_btn;      /* 0 cancel, 1 shut down */
  int modal_rect[2][4];

  char term_lines[TERM_LINES][TERM_COLS];
  int term_head;
  int term_used;
  char term_input[TERM_COLS];
  int term_len;
  char term_hist[TERM_HIST][TERM_COLS];
  int term_hist_n;
  int term_hist_pos;

  UINT64 last_click_ms;
  int last_click_icon;

  arm64_cmd_ctx_t ctx;
  UINT64 last_clock_ms;
  UINT32 last_sec;
  int last_min;
  int need_draw;
} desktop_t;

static const UINT32 g_accent_rgb[5][3] = {
  {0, 120, 212},   /* Fluent blue */
  {0, 153, 188},   /* teal */
  {135, 100, 235}, /* purple */
  {220, 80, 90},   /* coral */
  {16, 137, 62}    /* green */
};

static void dt_zero(void *dst, UINT32 n) {
  UINT8 *d = (UINT8 *)dst;
  while (n-- != 0u) {
    *d++ = 0;
  }
}

static UINT32 dt_strlen(const char *s) {
  UINT32 n = 0;
  while (s != 0 && s[n] != '\0') {
    n++;
  }
  return n;
}

static void dt_strcpy(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;
  if (cap == 0u) {
    return;
  }
  while (src[i] != '\0' && i + 1u < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static char *dt_cat(char *p, const char *end, const char *s) {
  while (*s != '\0' && p < end) {
    *p++ = *s++;
  }
  if (p < end) {
    *p = '\0';
  }
  return p;
}

static char *dt_cat_dec(char *p, const char *end, UINT64 v) {
  char tmp[24];
  UINT32 i = 0, j;
  if (v == 0u) {
    return dt_cat(p, end, "0");
  }
  while (v != 0u && i < 20u) {
    tmp[i++] = (char)('0' + (char)(v % 10u));
    v /= 10u;
  }
  for (j = 0; j < i && p < end - 1; j++) {
    *p++ = tmp[i - 1u - j];
  }
  if (p < end) {
    *p = '\0';
  }
  return p;
}

static char *dt_cat_hex(char *p, const char *end, UINT64 v) {
  static const char hex[] = "0123456789ABCDEF";
  UINT32 i;
  for (i = 0; i < 16u && p < end - 1; i++) {
    *p++ = hex[(v >> (60u - i * 4u)) & 0xFu];
  }
  if (p < end) {
    *p = '\0';
  }
  return p;
}

static char *dt_cat_pad2(char *p, const char *end, UINT32 v) {
  if (v > 99u) {
    v = 99u;
  }
  if (v < 10u) {
    p = dt_cat(p, end, "0");
  }
  {
    char tmp[4];
    tmp[0] = (char)('0' + (char)(v / 10u));
    tmp[1] = (char)('0' + (char)(v % 10u));
    tmp[2] = '\0';
    p = dt_cat(p, end, v >= 10u ? tmp : tmp + 1);
  }
  return p;
}

static ui_palette_t palette(const desktop_t *d) {
  ui_palette_t c;
  UINT32 i = (UINT32)(d->ctx.accent % 5);
  UINT8 ar = (UINT8)g_accent_rgb[i][0];
  UINT8 ag = (UINT8)g_accent_rgb[i][1];
  UINT8 ab = (UINT8)g_accent_rgb[i][2];

  if (d->ctx.theme == 0) {
    c.bg_top = gfx_rgb(8, 24, 46);
    c.bg_bot = gfx_rgb(18, 56, 92);
    c.panel = gfx_rgb(11, 32, 57);
    c.border = gfx_rgb(52, 88, 128);
    c.text = gfx_rgb(232, 242, 255);
    c.muted = gfx_rgb(148, 174, 205);
    c.window = gfx_rgb(18, 38, 64);
    c.title = gfx_rgb(25, 52, 86);
    c.accent = gfx_rgb(ar, ag, ab);
    c.accent_text = gfx_rgb(255, 255, 255);
    c.danger = gfx_rgb(214, 72, 82);
    c.success = gfx_rgb(72, 196, 128);
  } else {
    c.bg_top = gfx_rgb(214, 234, 255);
    c.bg_bot = gfx_rgb(246, 250, 255);
    c.panel = gfx_rgb(248, 251, 255);
    c.border = gfx_rgb(190, 208, 228);
    c.text = gfx_rgb(16, 32, 52);
    c.muted = gfx_rgb(88, 106, 132);
    c.window = gfx_rgb(255, 255, 255);
    c.title = gfx_rgb(237, 244, 253);
    c.accent = gfx_rgb(ar, ag, ab);
    c.accent_text = gfx_rgb(255, 255, 255);
    c.danger = gfx_rgb(196, 43, 28);
    c.success = gfx_rgb(16, 124, 16);
  }
  return c;
}

static void dt_refresh_ctx(desktop_t *d) {
  arm64_platform_t *p = d->p;
  int ok;
  d->ctx.current_el = p->cpu.current_el;
  d->ctx.midr = p->cpu.midr_el1;
  d->ctx.mpidr = p->cpu.mpidr_el1;
  d->ctx.pfr0 = p->cpu.id_aa64pfr0;
  d->ctx.mem_ok = p->mem.ok;
  d->ctx.mem_total_bytes = p->mem.total_bytes;
  d->ctx.mem_free_bytes = p->mem.conventional;
  d->ctx.mem_desc_count = p->mem.descriptor_count;
  d->ctx.fb_ok = p->gop_ok ? 1 : 0;
  d->ctx.fb_w = p->gop_ok ? p->fb.width : 0u;
  d->ctx.fb_h = p->gop_ok ? p->fb.height : 0u;
  d->ctx.fb_stride = p->gop_ok ? p->fb.stride : 0u;
  d->ctx.fb_bpp = p->gop_ok ? p->fb.bpp : 0u;
  d->ctx.uptime_ms = arm64_platform_uptime_ms(p);
  arm64_platform_time(p, &d->ctx.year, &d->ctx.month, &d->ctx.day,
                      &d->ctx.hour, &d->ctx.minute, &d->ctx.second, &ok);
  d->ctx.time_ok = ok;
}

static void term_append_raw(desktop_t *d, const char *line) {
  int slot;
  if (d->term_used < TERM_LINES) {
    slot = (d->term_head + d->term_used) % TERM_LINES;
    d->term_used++;
  } else {
    slot = d->term_head;
    d->term_head = (d->term_head + 1) % TERM_LINES;
  }
  dt_strcpy(d->term_lines[slot], TERM_COLS, line);
}

static void term_append(desktop_t *d, const char *line) {
  char chunk[TERM_COLS];
  UINT32 len = dt_strlen(line);
  UINT32 off = 0;

  if (len == 0u) {
    term_append_raw(d, "");
    return;
  }
  while (off < len) {
    UINT32 n = len - off;
    if (n >= TERM_COLS) {
      n = TERM_COLS - 1u;
    }
    {
      UINT32 i;
      for (i = 0; i < n; i++) {
        chunk[i] = line[off + i];
      }
      chunk[n] = '\0';
    }
    term_append_raw(d, chunk);
    off += n;
  }
}

static void term_console_out(void *user, const char *line) {
  desktop_t *d = (desktop_t *)user;
  term_append(d, line);
  d->need_draw = 1;
}

static void term_clear(desktop_t *d) {
  int i;
  d->term_head = 0;
  d->term_used = 0;
  for (i = 0; i < TERM_LINES; i++) {
    d->term_lines[i][0] = '\0';
  }
}

static void dt_clamp_window(desktop_t *d, int w) {
  int top = 46;
  int bottom = d->H - 96;
  if (d->wx[w] < 12) {
    d->wx[w] = 12;
  }
  if (d->wy[w] < top) {
    d->wy[w] = top;
  }
  if (d->ww[w] > d->W - 24) {
    d->ww[w] = d->W - 24;
  }
  if (d->wh[w] > bottom - top) {
    d->wh[w] = bottom - top;
  }
  if (d->wx[w] + d->ww[w] > d->W - 12) {
    d->wx[w] = d->W - 12 - d->ww[w];
  }
  if (d->wy[w] + d->wh[w] > d->H - 86) {
    d->wy[w] = d->H - 86 - d->wh[w];
  }
  if (d->wx[w] < 12) {
    d->wx[w] = 12;
  }
  if (d->wy[w] < top) {
    d->wy[w] = top;
  }
}

static int dt_point_in(int x, int y, const int r[4]) {
  return x >= r[0] && y >= r[1] && x < r[0] + r[2] && y < r[1] + r[3];
}

static void dt_open(desktop_t *d, int w) {
  if (w < 0 || w >= WIN_COUNT) {
    return;
  }
  if (!d->open[w]) {
    if (w == WIN_ABOUT) {
      d->ww[w] = 640;
      d->wh[w] = 360;
      d->wx[w] = (d->W - d->ww[w]) / 2 - 40;
      d->wy[w] = 92;
    } else if (w == WIN_TERM) {
      d->ww[w] = 760;
      d->wh[w] = 396;
      d->wx[w] = d->W - d->ww[w] - 48;
      d->wy[w] = 108;
    } else if (w == WIN_SETTINGS) {
      d->ww[w] = 520;
      d->wh[w] = 320;
      d->wx[w] = (d->W - d->ww[w]) / 2 + 80;
      d->wy[w] = 132;
    } else {
      d->ww[w] = 580;
      d->wh[w] = 374;
      d->wx[w] = (d->W - d->ww[w]) / 2 - 60;
      d->wy[w] = 72;
    }
    dt_clamp_window(d, w);
    d->open[w] = 1;
  }
  d->active = w;
  d->need_draw = 1;
}

static void dt_close(desktop_t *d, int w) {
  if (w < 0 || w >= WIN_COUNT) {
    return;
  }
  d->open[w] = 0;
  if (d->active == w) {
    d->active = -1;
    {
      int i;
      for (i = 0; i < WIN_COUNT; i++) {
        if (d->open[i]) {
          d->active = i;
        }
      }
    }
  }
  if (d->drag_win == w) {
    d->drag_win = -1;
  }
  d->need_draw = 1;
}

static int dt_window_close_rect(const desktop_t *d, int w, int r[4]) {
  r[0] = d->wx[w] + d->ww[w] - 32;
  r[1] = d->wy[w] + 6;
  r[2] = 24;
  r[3] = 20;
  return 0;
}

static void draw_str_clip(ref_surface_t *s, int x, int y, int maxw,
                          const char *text, ref_color_t c, UINT32 scale) {
  char buf[96];
  UINT32 maxc, n = 0;
  if (scale == 0u) {
    scale = 1u;
  }
  if (maxw <= 0) {
    return;
  }
  maxc = (UINT32)maxw / (6u * scale);
  if (maxc == 0u) {
    return;
  }
  if (maxc >= sizeof(buf)) {
    maxc = (UINT32)sizeof(buf) - 1u;
  }
  while (text[n] != '\0' && n + 4u < maxc) {
    buf[n] = text[n];
    n++;
  }
  buf[n] = '\0';
  if (text[n] != '\0') {
    if (maxc >= 3u) {
      buf[n - 2u] = '.';
      buf[n - 1u] = '.';
      buf[n] = '\0';
    }
  }
  gfx_text(s, x, y, buf, c, scale);
}

static void draw_icon_symbol(ref_surface_t *s, int kind, int x, int y, int size,
                             ref_color_t fg) {
  int cx = x + size / 2;
  int cy = y + size / 2;
  if (kind == 0) { /* About: circle with N */
    gfx_round_rect(s, cx - 14, cy - 14, 28, 28, 14, fg);
    gfx_text_center(s, cx, cy - 10, "N", gfx_rgb(255, 255, 255), 2u);
  } else if (kind == 1) { /* Terminal prompt */
    gfx_round_rect(s, cx - 18, cy - 13, 36, 26, 4, gfx_rgb(8, 16, 26));
    gfx_text(s, cx - 13, cy - 10, ">_", fg, 2u);
  } else if (kind == 2) { /* Settings gear */
    gfx_round_rect(s, cx - 15, cy - 15, 30, 30, 8, fg);
    gfx_round_rect(s, cx - 7, cy - 7, 14, 14, 5, gfx_rgb(255, 255, 255));
    gfx_fill(s, cx - 3, cy - 3, 6, 6, fg);
  } else { /* System monitor */
    gfx_frame(s, cx - 18, cy - 14, 36, 24, 3, fg);
    gfx_fill(s, cx - 16, cy - 12, 32, 20, gfx_rgb(10, 28, 48));
    gfx_text_center(s, cx, cy - 8, "OS", gfx_rgb(232, 242, 255), 1u);
    gfx_fill(s, cx - 5, cy + 10, 10, 3, fg);
    gfx_fill(s, cx - 10, cy + 13, 20, 2, fg);
  }
}

static void draw_wallpaper(desktop_t *d, const ui_palette_t *c) {
  ref_surface_t *s = d->s;
  int i;
  gfx_gradient(s, 0, d->H, c->bg_top, c->bg_bot);
  /* Soft decorative bands, cheap and deterministic. */
  for (i = 0; i < 5; i++) {
    int w = d->W / 7;
    int x = d->W - w - i * 90 - 60;
    int y = 80 + i * 90;
    ref_color_t band = gfx_rgb(
        (UINT8)((c->accent.r + c->bg_top.r) / 2),
        (UINT8)((c->accent.g + c->bg_top.g) / 2),
        (UINT8)((c->accent.b + c->bg_top.b) / 2));
    gfx_round_rect(s, x, y, w, 42, 20, band);
  }
}

static void draw_top_bar(desktop_t *d, const ui_palette_t *c) {
  ref_surface_t *s = d->s;
  char clock[48];
  char *p = clock;
  char *end = clock + sizeof(clock) - 1u;
  int right_x;

  gfx_fill(s, 0, 0, d->W, 36, c->panel);
  gfx_fill(s, 0, 35, d->W, 1, c->border);
  gfx_round_rect(s, 14, 8, 20, 20, 6, c->accent);
  gfx_text(s, 20, 13, "N", c->accent_text, 1u);
  gfx_text(s, 42, 11, "Novus OS", c->text, 2u);
  gfx_text(s, 156, 13, "ARM64 Desktop", c->muted, 1u);
  if (d->ctx.time_ok) {
    p = dt_cat_dec(p, end, d->ctx.year);
    p = dt_cat(p, end, "-");
    p = dt_cat_pad2(p, end, d->ctx.month);
    p = dt_cat(p, end, "-");
    p = dt_cat_pad2(p, end, d->ctx.day);
    p = dt_cat(p, end, " ");
    p = dt_cat_pad2(p, end, d->ctx.hour);
    p = dt_cat(p, end, ":");
    p = dt_cat_pad2(p, end, d->ctx.minute);
    p = dt_cat(p, end, ":");
    p = dt_cat_pad2(p, end, d->ctx.second);
  } else {
    p = dt_cat(p, end, "up ");
    p = dt_cat_dec(p, end, d->ctx.uptime_ms / 1000u);
    p = dt_cat(p, end, "s");
  }
  right_x = d->W - 14 - (int)gfx_text_w(clock, 2u);
  gfx_text(s, right_x, 11, clock, c->text, 2u);
}

static void draw_desktop_icons(desktop_t *d, const ui_palette_t *c) {
  static const char *names[ICON_COUNT] = {"About", "Terminal", "Settings", "System"};
  ref_surface_t *s = d->s;
  int i;
  for (i = 0; i < ICON_COUNT; i++) {
    int x = 24;
    int y = 64 + i * 92;
    int tile = 56;
    ref_color_t tile_bg = (i == 0) ? c->accent : gfx_rgb(20, 48, 82);
    if (d->ctx.theme) {
      tile_bg = (i == 0) ? c->accent : gfx_rgb(255, 255, 255);
    }
    d->icon_rect[i][0] = x;
    d->icon_rect[i][1] = y;
    d->icon_rect[i][2] = 112;
    d->icon_rect[i][3] = 80;
    if (d->icon_sel == i || d->icon_hover == i) {
      gfx_round_rect(s, x - 4, y - 4, 120, 80, 10,
                     d->icon_sel == i ? c->accent : c->border);
    }
    gfx_round_rect(s, x, y, tile, tile, 12, tile_bg);
    draw_icon_symbol(s, i, x + 4, y + 4, 48,
                     d->ctx.theme && i != 0 ? gfx_rgb(20, 48, 82) : gfx_rgb(240, 248, 255));
    gfx_text(s, x + 2, y + tile + 6, names[i], c->text, 1u);
  }
}

static void draw_dock(desktop_t *d, const ui_palette_t *c) {
  static const char *tips[DOCK_COUNT] = {"About", "Terminal", "Settings", "System", "Power"};
  ref_surface_t *s = d->s;
  int bw = 60, gap = 4;
  int total = DOCK_COUNT * bw + (DOCK_COUNT - 1) * gap + 20;
  int x0 = (d->W - total) / 2;
  int y0 = d->H - 78;
  int i;
  gfx_round_rect(s, x0, y0, total, 66, 18, c->panel);
  gfx_frame(s, x0, y0, total, 66, 1, c->border);
  for (i = 0; i < DOCK_COUNT; i++) {
    int bx = x0 + 10 + i * (bw + gap);
    int by = y0 + 7;
    ref_color_t fg = c->text;
    d->dock_rect[i][0] = bx;
    d->dock_rect[i][1] = by;
    d->dock_rect[i][2] = bw;
    d->dock_rect[i][3] = 52;
    if (d->dock_hover == i) {
      gfx_round_rect(s, bx, by, bw, 52, 10, c->title);
    }
    if (i < 4) {
      draw_icon_symbol(s, i, bx + 9, by + 5, 42, fg);
    } else {
      /* Power glyph: open ring + vertical bar. */
      int cx = bx + 30;
      int cy = by + 26;
      gfx_round_rect(s, cx - 13, cy - 13, 26, 26, 13, c->danger);
      gfx_round_rect(s, cx - 8, cy - 8, 16, 16, 8, c->panel);
      gfx_fill(s, cx - 2, cy - 14, 4, 12, c->danger);
    }
  }
  if (d->dock_hover >= 0 && d->dock_hover < DOCK_COUNT) {
    gfx_text_center(s, d->W / 2, y0 - 20, tips[d->dock_hover], c->text, 2u);
  }
}

static void draw_window_frame(desktop_t *d, int w, const ui_palette_t *c,
                              const char *title) {
  ref_surface_t *s = d->s;
  int x = d->wx[w], y = d->wy[w], ww = d->ww[w], wh = d->wh[w];
  int act = (d->active == w);
  int cr[4];

  gfx_round_rect(s, x + 5, y + 6, ww, wh, 10, gfx_rgb(4, 12, 24));
  gfx_round_rect(s, x, y, ww, wh, 10, c->window);
  gfx_frame(s, x, y, ww, wh, act ? 2 : 1, act ? c->accent : c->border);
  gfx_round_rect(s, x + 2, y + 2, ww - 4, 30, 8, c->title);
  gfx_fill(s, x + 2, y + 20, ww - 4, 12, c->title);
  gfx_text(s, x + 14, y + 10, title, c->text, 2u);
  dt_window_close_rect(d, w, cr);
  gfx_round_rect(s, cr[0], cr[1], cr[2], cr[3], 4, c->danger);
  gfx_text(s, cr[0] + 8, cr[1] + 5, "X", gfx_rgb(255, 255, 255), 1u);
}

static void draw_about_content(desktop_t *d, const ui_palette_t *c, int x, int y,
                               int ww) {
  ref_surface_t *s = d->s;
  char line[80];
  char *p, *end = line + sizeof(line) - 1u;
  int ly = y;

  gfx_text(s, x, ly, "Novus OS 0.0.2 ARM64 Desktop", c->accent, 2u);
  ly += 28;
  p = line;
  p = dt_cat(p, end, "Architecture : AArch64 (ARMv8-A)");
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 22;
  p = line;
  p = dt_cat(p, end, "Exception EL : EL");
  p = dt_cat_dec(p, end, d->ctx.current_el);
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 22;
  p = line;
  p = dt_cat(p, end, "MIDR         : 0x");
  p = dt_cat_hex(p, end, d->ctx.midr);
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 22;
  p = line;
  p = dt_cat(p, end, "MPIDR        : 0x");
  p = dt_cat_hex(p, end, d->ctx.mpidr);
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 22;
  p = line;
  p = dt_cat(p, end, "Memory       : ");
  if (d->ctx.mem_ok) {
    p = dt_cat_dec(p, end, d->ctx.mem_total_bytes / (1024u * 1024u));
    p = dt_cat(p, end, " MiB total, ");
    p = dt_cat_dec(p, end, d->ctx.mem_free_bytes / (1024u * 1024u));
    p = dt_cat(p, end, " MiB free");
  } else {
    p = dt_cat(p, end, "unavailable");
  }
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 22;
  p = line;
  p = dt_cat(p, end, "Display      : ");
  if (d->ctx.fb_ok) {
    p = dt_cat_dec(p, end, d->ctx.fb_w);
    p = dt_cat(p, end, "x");
    p = dt_cat_dec(p, end, d->ctx.fb_h);
    p = dt_cat(p, end, " ");
    p = dt_cat_dec(p, end, d->ctx.fb_bpp);
    p = dt_cat(p, end, "-bit linear framebuffer");
  } else {
    p = dt_cat(p, end, "headless");
  }
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 22;
  p = line;
  p = dt_cat(p, end, "Firmware     : UEFI revision 0x");
  p = dt_cat_hex(p, end, d->p->firmware_revision);
  draw_str_clip(s, x, ly, ww, line, c->text, 2u);
  ly += 20;
  gfx_text(s, x, ly, "Image        : NOVUS-ARM64-DESKTOP.EFI", c->muted, 1u);
  ly += 16;
  gfx_text(s, x, ly, "Shared portable platform · software renderer", c->muted, 1u);
  ly += 26;
  gfx_text(s, x, ly, "F1 About  F2 Terminal  F3 Settings  F4 System", c->accent, 1u);
}

static void draw_system_content(desktop_t *d, const ui_palette_t *c, int x, int y,
                                int ww, int wh) {
  ref_surface_t *s = d->s;
  char line[96];
  char *p, *end = line + sizeof(line) - 1u;
  int ly = y, i;

  p = line;
  p = dt_cat(p, end, "MPIDR 0x");
  p = dt_cat_hex(p, end, d->ctx.mpidr);
  p = dt_cat(p, end, "  PFR0 0x");
  p = dt_cat_hex(p, end, d->ctx.pfr0);
  draw_str_clip(s, x, ly, ww, line, c->text, 1u);
  ly += 16;
  p = line;
  p = dt_cat(p, end, "Memory descriptors: ");
  p = dt_cat_dec(p, end, d->ctx.mem_desc_count);
  p = dt_cat(p, end, "   UEFI firmware 0x");
  p = dt_cat_hex(p, end, d->p->firmware_revision);
  draw_str_clip(s, x, ly, ww, line, c->muted, 1u);
  ly += 16;
  p = line;
  p = dt_cat(p, end, "Framebuffer stride: ");
  p = dt_cat_dec(p, end, d->ctx.fb_stride);
  p = dt_cat(p, end, " bytes  uptime ");
  p = dt_cat_dec(p, end, d->ctx.uptime_ms / 1000u);
  p = dt_cat(p, end, "s");
  draw_str_clip(s, x, ly, ww, line, c->muted, 1u);
  ly += 24;
  gfx_text(s, x, ly, "Services (shared supervisor)", c->accent, 2u);
  ly += 26;
  for (i = 0; i < d->ctx.svc_count && ly < y + wh - 28; i++) {
    int idx = i;
    arm64_svc_t *sv = &d->ctx.svcs[idx];
    p = line;
    p = dt_cat(p, end, sv->running ? "[running] " : "[stopped] ");
    p = dt_cat(p, end, sv->name);
    p = dt_cat(p, end, "  starts=");
    p = dt_cat_dec(p, end, sv->starts);
    p = dt_cat(p, end, " events=");
    p = dt_cat_dec(p, end, sv->events);
    draw_str_clip(s, x, ly, ww, line, sv->running ? c->success : c->muted, 1u);
    ly += 16;
  }
  draw_str_clip(s, x, y + wh - 26, ww,
                "Try terminal: help / status / services / mem", c->muted, 1u);
}

static void draw_settings_content(desktop_t *d, const ui_palette_t *c, int x,
                                  int y, int ww) {
  ref_surface_t *s = d->s;
  int i;
  gfx_text(s, x, y, "Appearance", c->accent, 2u);
  y += 32;
  gfx_text(s, x, y + 6, "Theme", c->text, 2u);
  d->set_theme_rect[0] = x + 170;
  d->set_theme_rect[1] = y;
  d->set_theme_rect[2] = 150;
  d->set_theme_rect[3] = 30;
  gfx_round_rect(s, d->set_theme_rect[0], d->set_theme_rect[1],
                 d->set_theme_rect[2], d->set_theme_rect[3], 15, c->title);
  gfx_frame(s, d->set_theme_rect[0], d->set_theme_rect[1],
            d->set_theme_rect[2], d->set_theme_rect[3], 1, c->border);
  gfx_text(s, d->set_theme_rect[0] + 18, d->set_theme_rect[1] + 8,
           d->ctx.theme ? "Light" : "Dark", c->text, 2u);
  y += 52;
  gfx_text(s, x, y + 8, "Accent", c->text, 2u);
  for (i = 0; i < 5; i++) {
    int sx = x + 170 + i * 48;
    int sy = y;
    d->set_accent_rect[i][0] = sx;
    d->set_accent_rect[i][1] = sy;
    d->set_accent_rect[i][2] = 34;
    d->set_accent_rect[i][3] = 34;
    gfx_round_rect(s, sx, sy, 34, 34, 9,
                   gfx_rgb((UINT8)g_accent_rgb[i][0], (UINT8)g_accent_rgb[i][1],
                           (UINT8)g_accent_rgb[i][2]));
    if (i == d->ctx.accent) {
      gfx_frame(s, sx - 3, sy - 3, 40, 40, 2, c->text);
    }
  }
  y += 62;
  gfx_text(s, x, y, "Firmware language stays ASCII on the framebuffer;", c->muted, 1u);
  y += 14;
  gfx_text(s, x, y, "terminal commands: theme, accent, open, status", c->muted, 1u);
  (void)ww;
}

static void draw_terminal_content(desktop_t *d, const ui_palette_t *c, int x,
                                  int y, int ww, int wh) {
  ref_surface_t *s = d->s;
  int line_h = 18;
  int content_y = y + 38;
  int input_h = 24;
  int max_lines = (y + wh - input_h - content_y) / line_h;
  int i;

  if (max_lines < 1) {
    max_lines = 1;
  }
  gfx_fill(s, x + 1, y + 34, ww - 2, wh - 35, gfx_rgb(8, 14, 24));
  if (d->term_used > max_lines) {
    int start = d->term_used - max_lines;
    for (i = 0; i < max_lines; i++) {
      int slot = (d->term_head + start + i) % TERM_LINES;
      draw_str_clip(s, x + 12, content_y + i * line_h, ww - 24,
                    d->term_lines[slot], gfx_rgb(220, 232, 245), 1u);
    }
  } else {
    for (i = 0; i < d->term_used; i++) {
      int slot = (d->term_head + i) % TERM_LINES;
      draw_str_clip(s, x + 12, content_y + i * line_h, ww - 24,
                    d->term_lines[slot], gfx_rgb(220, 232, 245), 1u);
    }
  }
  {
    int prompt_y = y + wh - input_h;
    char prompt[TERM_COLS + 24];
    char *q = prompt;
    char *end = prompt + sizeof(prompt) - 1u;
    gfx_fill(s, x + 1, prompt_y - 1, ww - 2, 1, gfx_rgb(40, 70, 100));
    q = dt_cat(q, end, "root@novus-arm64:~# ");
    q = dt_cat(q, end, d->term_input);
    q = dt_cat(q, end, "_");
    draw_str_clip(s, x + 12, prompt_y + 4, ww - 24, prompt,
                  c->success, 1u);
  }
}

static void draw_windows(desktop_t *d, const ui_palette_t *c) {
  ref_surface_t *s = d->s;
  int order[WIN_COUNT];
  int n = 0, i;

  for (i = 0; i < WIN_COUNT; i++) {
    if (d->open[i] && i != d->active) {
      order[n++] = i;
    }
  }
  if (d->active >= 0 && d->active < WIN_COUNT && d->open[d->active]) {
    order[n++] = d->active;
  }
  for (i = 0; i < n; i++) {
    int w = order[i];
    int x = d->wx[w] + 14;
    int y = d->wy[w] + 40;
    int ww = d->ww[w] - 28;
    int wh = d->wh[w] - 52;
    if (w == WIN_ABOUT) {
      draw_window_frame(d, w, c, "About this PC");
      draw_about_content(d, c, x, y, ww);
    } else if (w == WIN_TERM) {
      draw_window_frame(d, w, c, "Terminal - root@novus-arm64");
      draw_terminal_content(d, c, x, y, ww, wh);
    } else if (w == WIN_SETTINGS) {
      draw_window_frame(d, w, c, "Settings");
      draw_settings_content(d, c, x, y, ww);
    } else {
      draw_window_frame(d, w, c, "System");
      draw_system_content(d, c, x, y, ww, wh);
    }
  }
  (void)s;
}

static void draw_modal(desktop_t *d, const ui_palette_t *c) {
  ref_surface_t *s = d->s;
  int mw = 400, mh = 180;
  int x = (d->W - mw) / 2;
  int y = (d->H - mh) / 2;
  int bx;

  gfx_round_rect(s, x, y, mw, mh, 12, c->window);
  gfx_frame(s, x, y, mw, mh, 2, c->accent);
  gfx_text_center(s, d->W / 2, y + 28, "Power off Novus OS?", c->text, 2u);
  gfx_text_center(s, d->W / 2, y + 62, "The machine will shut down.", c->muted, 1u);
  bx = x + 48;
  d->modal_rect[0][0] = bx;
  d->modal_rect[0][1] = y + 104;
  d->modal_rect[0][2] = 130;
  d->modal_rect[0][3] = 38;
  gfx_round_rect(s, d->modal_rect[0][0], d->modal_rect[0][1],
                 d->modal_rect[0][2], d->modal_rect[0][3], 8,
                 d->modal_btn == 0 ? c->accent : c->title);
  gfx_text_center(s, d->modal_rect[0][0] + 65, y + 118, "Cancel",
                  d->modal_btn == 0 ? c->accent_text : c->text, 2u);
  d->modal_rect[1][0] = x + mw - 48 - 130;
  d->modal_rect[1][1] = y + 104;
  d->modal_rect[1][2] = 130;
  d->modal_rect[1][3] = 38;
  gfx_round_rect(s, d->modal_rect[1][0], d->modal_rect[1][1],
                 d->modal_rect[1][2], d->modal_rect[1][3], 8,
                 d->modal_btn == 1 ? c->danger : c->title);
  gfx_text_center(s, d->modal_rect[1][0] + 65, y + 118, "Shut down",
                  c->accent_text, 2u);
}

static void draw_cursor(desktop_t *d) {
  ref_surface_t *s = d->s;
  int x = d->cursor_x, y = d->cursor_y;
  int row, col;
  for (row = 0; row < 12; row++) {
    int width = row / 2 + 2;
    for (col = 0; col < width; col++) {
      int px = x + col, py = y + row;
      if (px < 0 || py < 0 || px >= d->W || py >= d->H) {
        continue;
      }
      {
        ref_color_t c = (col == 0 || col == width - 1) ?
                        gfx_rgb(10, 16, 24) : gfx_rgb(255, 255, 255);
        ref_surface_put_pixel(s, (UINT32)px, (UINT32)py, c);
      }
    }
  }
  for (row = 0; row < 6; row++) {
    int px = x + 4 + row / 2, py = y + 10 + row;
    if (px >= 0 && py >= 0 && px < d->W && py < d->H) {
      ref_surface_put_pixel(s, (UINT32)px, (UINT32)py, gfx_rgb(10, 16, 24));
    }
  }
}

static void desktop_draw(desktop_t *d) {
  ui_palette_t c = palette(d);
  draw_wallpaper(d, &c);
  draw_top_bar(d, &c);
  draw_desktop_icons(d, &c);
  draw_windows(d, &c);
  draw_dock(d, &c);
  gfx_text(d->s, 24, d->H - 94,
           "F1 About  F2 Terminal  F3 Settings  F4 System  Esc Close",
           c.muted, 1u);
  if (d->modal) {
    draw_modal(d, &c);
  }
  if (d->p->pointer != 0) {
    draw_cursor(d);
  }
  d->need_draw = 0;
}

static void term_history_push(desktop_t *d, const char *cmd) {
  int slot;
  if (cmd[0] == '\0') {
    return;
  }
  if (d->term_hist_n < TERM_HIST) {
    slot = d->term_hist_n++;
  } else {
    int i;
    for (i = 1; i < TERM_HIST; i++) {
      dt_strcpy(d->term_hist[i - 1], TERM_COLS, d->term_hist[i]);
    }
    slot = TERM_HIST - 1;
  }
  dt_strcpy(d->term_hist[slot], TERM_COLS, cmd);
  d->term_hist_pos = d->term_hist_n;
}

static void dt_do_power(desktop_t *d, int action);

static void term_execute(desktop_t *d) {
  char cmd[TERM_COLS];
  char prompt[TERM_COLS + 24];
  int action;

  dt_strcpy(cmd, TERM_COLS, d->term_input);
  dt_strcpy(prompt, (UINT32)sizeof(prompt), "root@novus-arm64:~# ");
  dt_strcpy(prompt + dt_strlen(prompt),
            (UINT32)(sizeof(prompt) - dt_strlen(prompt)), cmd);
  term_append(d, prompt);
  term_history_push(d, cmd);
  d->term_len = 0;
  d->term_input[0] = '\0';
  if (cmd[0] == '\0') {
    d->need_draw = 1;
    return;
  }
  dt_refresh_ctx(d);
  action = arm64_shell_execute(&d->ctx, cmd);
  if (action == ARM64_ACT_CLEAR) {
    term_clear(d);
  } else if (action == ARM64_ACT_OPEN_ABOUT) {
    dt_open(d, WIN_ABOUT);
  } else if (action == ARM64_ACT_OPEN_TERMINAL) {
    dt_open(d, WIN_TERM);
  } else if (action == ARM64_ACT_OPEN_SETTINGS) {
    dt_open(d, WIN_SETTINGS);
  } else if (action == ARM64_ACT_OPEN_SYSTEM) {
    dt_open(d, WIN_SYSTEM);
  } else if (action == ARM64_ACT_CLOSE) {
    dt_close(d, d->active);
  } else if (action == ARM64_ACT_REBOOT || action == ARM64_ACT_POWEROFF ||
             action == ARM64_ACT_HALT) {
    dt_do_power(d, action);
  }
  d->need_draw = 1;
}

static void dt_do_power(desktop_t *d, int action) {
#ifdef NOVUS_ARM64_SMOKE
  (void)d;
  (void)action;
#else
  if (action == ARM64_ACT_REBOOT) {
    arm64_platform_reset(d->p, EfiResetCold);
  } else {
    arm64_platform_reset(d->p, EfiResetShutdown);
  }
#endif
}


static __attribute__((unused)) void desktop_handle_key(desktop_t *d, EFI_INPUT_KEY key) {
  if (d->modal) {
    if (key.ScanCode == 0x17u) {
      d->modal = 0;
      d->need_draw = 1;
    } else if (key.ScanCode == 0x04u || key.ScanCode == 0x03u ||
               key.UnicodeChar == '\t') {
      d->modal_btn = d->modal_btn ? 0 : 1;
      d->need_draw = 1;
    } else if (key.UnicodeChar == 0x0Du || key.UnicodeChar == 0x0Au) {
      int btn = d->modal_btn;
      d->modal = 0;
      if (btn == 1) {
        dt_do_power(d, ARM64_ACT_POWEROFF);
      }
      d->need_draw = 1;
    }
    return;
  }
  if (key.ScanCode == 0x0Bu) {
    dt_open(d, WIN_ABOUT);
    return;
  }
  if (key.ScanCode == 0x0Cu) {
    dt_open(d, WIN_TERM);
    return;
  }
  if (key.ScanCode == 0x0Du) {
    dt_open(d, WIN_SETTINGS);
    return;
  }
  if (key.ScanCode == 0x0Eu) {
    dt_open(d, WIN_SYSTEM);
    return;
  }
  if (key.ScanCode == 0x17u) {
    if (d->active >= 0) {
      dt_close(d, d->active);
    } else {
      d->icon_sel = -1;
    }
    d->need_draw = 1;
    return;
  }
  if (d->active == WIN_TERM) {
    if (key.UnicodeChar == 0x0Du || key.UnicodeChar == 0x0Au) {
      term_execute(d);
    } else if (key.UnicodeChar == 0x08u || key.UnicodeChar == 0x7Fu) {
      if (d->term_len > 0) {
        d->term_len--;
        d->term_input[d->term_len] = '\0';
        d->need_draw = 1;
      }
    } else if (key.ScanCode == 0x01u) {
      if (d->term_hist_n > 0) {
        if (d->term_hist_pos > 0) {
          d->term_hist_pos--;
        }
        dt_strcpy(d->term_input, TERM_COLS, d->term_hist[d->term_hist_pos]);
        d->term_len = (int)dt_strlen(d->term_input);
        d->need_draw = 1;
      }
    } else if (key.ScanCode == 0x02u) {
      if (d->term_hist_n > 0) {
        if (d->term_hist_pos < d->term_hist_n - 1) {
          d->term_hist_pos++;
          dt_strcpy(d->term_input, TERM_COLS,
                    d->term_hist[d->term_hist_pos]);
        } else {
          d->term_hist_pos = d->term_hist_n;
          d->term_input[0] = '\0';
        }
        d->term_len = (int)dt_strlen(d->term_input);
        d->need_draw = 1;
      }
    } else if (key.UnicodeChar >= 0x20u && key.UnicodeChar < 0x7Fu &&
               d->term_len + 1 < TERM_COLS) {
      d->term_input[d->term_len++] = (char)key.UnicodeChar;
      d->term_input[d->term_len] = '\0';
      d->need_draw = 1;
    }
    return;
  }
  if (key.ScanCode == 0x02u || key.ScanCode == 0x03u ||
      key.UnicodeChar == '\t') {
    d->icon_sel = (d->icon_sel + 1) % ICON_COUNT;
    d->need_draw = 1;
  } else if (key.ScanCode == 0x01u || key.ScanCode == 0x04u) {
    d->icon_sel = (d->icon_sel + ICON_COUNT - 1) % ICON_COUNT;
    d->need_draw = 1;
  } else if (key.UnicodeChar == 0x0Du || key.UnicodeChar == 0x0Au) {
    if (d->icon_sel >= 0 && d->icon_sel < ICON_COUNT) {
      dt_open(d, d->icon_sel);
    }
  } else if (key.UnicodeChar == 't' || key.UnicodeChar == 'T') {
    dt_open(d, WIN_TERM);
  } else if (key.UnicodeChar == 's' || key.UnicodeChar == 'S') {
    dt_open(d, WIN_SETTINGS);
  } else if (key.UnicodeChar == 'y' || key.UnicodeChar == 'Y') {
    dt_open(d, WIN_SYSTEM);
  } else if (key.UnicodeChar == 'a' || key.UnicodeChar == 'A') {
    dt_open(d, WIN_ABOUT);
  } else if (key.UnicodeChar == 'p' || key.UnicodeChar == 'P') {
    d->modal = 1;
    d->modal_btn = 0;
    d->need_draw = 1;
  }
}

static void desktop_click(desktop_t *d, int x, int y) {
  int i, cr[4];
  if (d->modal) {
    if (dt_point_in(x, y, d->modal_rect[0])) {
      d->modal = 0;
    } else if (dt_point_in(x, y, d->modal_rect[1])) {
      d->modal = 0;
      dt_do_power(d, ARM64_ACT_POWEROFF);
    }
    d->need_draw = 1;
    return;
  }
  {
    int order[WIN_COUNT];
    int n = 0, k;
    for (i = 0; i < WIN_COUNT; i++) {
      if (d->open[i] && i != d->active) {
        order[n++] = i;
      }
    }
    if (d->active >= 0 && d->active < WIN_COUNT && d->open[d->active]) {
      order[n++] = d->active;
    }
    for (k = n - 1; k >= 0; k--) {
      int w = order[k];
      if (x < d->wx[w] || y < d->wy[w] || x >= d->wx[w] + d->ww[w] ||
          y >= d->wy[w] + d->wh[w]) {
        continue;
      }
      dt_window_close_rect(d, w, cr);
      if (dt_point_in(x, y, cr)) {
        dt_close(d, w);
        return;
      }
      d->active = w;
      if (y < d->wy[w] + 32) {
        d->drag_win = w;
        d->drag_dx = x - d->wx[w];
        d->drag_dy = y - d->wy[w];
        d->need_draw = 1;
        return;
      }
      if (w == WIN_SETTINGS && dt_point_in(x, y, d->set_theme_rect)) {
        d->ctx.theme = d->ctx.theme ? 0 : 1;
        term_append(d, d->ctx.theme ? "theme: light" : "theme: dark");
      } else if (w == WIN_SETTINGS) {
        for (i = 0; i < 5; i++) {
          if (dt_point_in(x, y, d->set_accent_rect[i])) {
            d->ctx.accent = i;
            term_append(d, "accent changed");
            break;
          }
        }
      }
      d->need_draw = 1;
      return;
    }
  }
  for (i = 0; i < DOCK_COUNT; i++) {
    if (dt_point_in(x, y, d->dock_rect[i])) {
      if (i < 4) {
        dt_open(d, i);
      } else {
        d->modal = 1;
        d->modal_btn = 0;
        d->need_draw = 1;
      }
      return;
    }
  }
  for (i = 0; i < ICON_COUNT; i++) {
    if (dt_point_in(x, y, d->icon_rect[i])) {
      UINT64 now = arm64_platform_uptime_ms(d->p);
      if (d->icon_sel == i && now - d->last_click_ms < 600u &&
          d->last_click_icon == i) {
        dt_open(d, i);
        d->last_click_icon = -1;
      } else {
        d->icon_sel = i;
        d->last_click_icon = i;
        d->last_click_ms = now;
        d->need_draw = 1;
      }
      return;
    }
  }
  d->active = -1;
  d->icon_sel = -1;
  d->need_draw = 1;
}

static void desktop_update_hover(desktop_t *d) {
  int i, old_dock = d->dock_hover, old_icon = d->icon_hover;
  d->dock_hover = -1;
  d->icon_hover = -1;
  if (d->modal) {
    return;
  }
  for (i = 0; i < DOCK_COUNT; i++) {
    if (dt_point_in(d->cursor_x, d->cursor_y, d->dock_rect[i])) {
      d->dock_hover = i;
    }
  }
  if (d->dock_hover < 0) {
    for (i = 0; i < ICON_COUNT; i++) {
      if (dt_point_in(d->cursor_x, d->cursor_y, d->icon_rect[i])) {
        d->icon_hover = i;
      }
    }
  }
  if (old_dock != d->dock_hover || old_icon != d->icon_hover) {
    d->need_draw = 1;
  }
}

static __attribute__((unused)) void desktop_handle_pointer(desktop_t *d) {
  INT32 dx = 0, dy = 0;
  int left = 0, right = 0;
  int moved = 0;
  int old_x = d->cursor_x, old_y = d->cursor_y;

  if (!arm64_platform_poll_pointer(d->p, &dx, &dy, &left, &right)) {
    return;
  }
  if (dx != 0 || dy != 0) {
    d->cursor_x += dx * 2;
    d->cursor_y += dy * 2;
    if (d->cursor_x < 0) {
      d->cursor_x = 0;
    }
    if (d->cursor_y < 0) {
      d->cursor_y = 0;
    }
    if (d->cursor_x >= d->W) {
      d->cursor_x = d->W - 1;
    }
    if (d->cursor_y >= d->H) {
      d->cursor_y = d->H - 1;
    }
    moved = 1;
  }
  if (moved || d->cursor_x != old_x || d->cursor_y != old_y) {
    d->need_draw = 1;
  }
  if (left && !d->prev_left) {
    desktop_click(d, d->cursor_x, d->cursor_y);
  }
  if (d->drag_win >= 0 && d->drag_win < WIN_COUNT) {
    if (left) {
      d->wx[d->drag_win] = d->cursor_x - d->drag_dx;
      d->wy[d->drag_win] = d->cursor_y - d->drag_dy;
      dt_clamp_window(d, d->drag_win);
      d->need_draw = 1;
    } else {
      d->drag_win = -1;
    }
  }
  if (left != d->prev_left) {
    d->need_draw = 1;
  }
  d->prev_left = left;
  (void)right;
  desktop_update_hover(d);
}

static __attribute__((unused)) void desktop_tick(desktop_t *d) {
  UINT64 now = arm64_platform_uptime_ms(d->p);
  dt_refresh_ctx(d);
  if (now - d->last_clock_ms >= 250u) {
    int changed = 0;
    d->last_clock_ms = now;
    if (d->ctx.time_ok) {
      if (d->ctx.second != d->last_sec) {
        d->last_sec = d->ctx.second;
        changed = 1;
      }
    } else if (d->ctx.uptime_ms / 1000u != (UINT64)d->last_min) {
      d->last_min = (int)(d->ctx.uptime_ms / 1000u);
      changed = 1;
    }
    if (changed) {
      d->need_draw = 1;
    }
  }
}

static void desktop_seed_terminal(desktop_t *d) {
  term_append(d, "Novus OS ARM64 Desktop terminal");
  term_append(d, "Type 'help' for commands. F1-F4 switch windows.");
  term_append(d, "");
}

static void desktop_console_out(void *user, const char *line);

static __attribute__((unused)) int desktop_text_fallback(desktop_t *d) {
  char line[96];
  UINT32 len = 0;
  arm64_cmd_ctx_t *ctx = &d->ctx;

  ctx->out = desktop_console_out;
  ctx->out_user = d;
  arm64_platform_puts(d->p, DT "desktop: GOP unavailable, text-mode fallback\n");
  arm64_platform_puts(d->p, DT "desktop: type 'help' for commands\n");
  arm64_platform_puts(d->p, "novus-arm64-desktop> ");
  for (;;) {
    EFI_INPUT_KEY key;
#ifdef NOVUS_ARM64_SMOKE
    if (arm64_platform_uptime_ms(d->p) >= 1200u) {
      arm64_platform_puts(d->p, "\n" DT "desktop: smoke complete\n");
      return 0;
    }
#endif
    if (!arm64_platform_poll_key(d->p, &key)) {
      arm64_platform_stall(d->p, 8000u);
      continue;
    }
    if (key.UnicodeChar == 0x0Du || key.UnicodeChar == 0x0Au) {
      int action;
      arm64_platform_puts(d->p, "\n");
      line[len] = '\0';
      if (len != 0u) {
        dt_refresh_ctx(d);
        action = arm64_shell_execute(ctx, line);
        if (action == ARM64_ACT_CLEAR) {
          arm64_platform_clear(d->p);
        } else if (action == ARM64_ACT_REBOOT) {
          dt_do_power(d, action);
        } else if (action == ARM64_ACT_POWEROFF || action == ARM64_ACT_HALT) {
          dt_do_power(d, action);
        }
      }
      len = 0u;
      arm64_platform_puts(d->p, "novus-arm64-desktop> ");
    } else if (key.UnicodeChar == 0x08u || key.UnicodeChar == 0x7Fu) {
      if (len > 0u) {
        len--;
        arm64_platform_puts(d->p, "\b \b");
      }
    } else if (key.UnicodeChar >= 0x20u && key.UnicodeChar < 0x7Fu &&
               len + 1u < sizeof(line)) {
      char ch[2];
      line[len++] = (char)key.UnicodeChar;
      ch[0] = (char)key.UnicodeChar;
      ch[1] = '\0';
      arm64_platform_puts(d->p, ch);
    }
  }
}

static void desktop_console_out(void *user, const char *line) {
  desktop_t *d = (desktop_t *)user;
  arm64_platform_puts(d->p, line);
  arm64_platform_puts(d->p, "\n");
}

static EFI_STATUS desktop_edition_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st) {
  arm64_platform_t p;
  static desktop_t d;

  if (arm64_platform_init(&p, image, st) != 0) {
    return EFI_INVALID_PARAMETER;
  }
  dt_zero(&d, sizeof(d));
  d.p = &p;
  d.W = 1280;
  d.H = 800;
  d.active = -1;
  d.icon_sel = -1;
  d.icon_hover = -1;
  d.dock_hover = -1;
  d.drag_win = -1;

  arm64_platform_puts(&p, "\nNovus OS: ARM64 (AArch64) Desktop Edition\n");
  arm64_platform_puts(&p, DT "edition: desktop (GOP framebuffer + keyboard/mouse)\n");
  arm64_platform_puts(&p, DT "image: NOVUS-ARM64-DESKTOP.EFI\n");
  arm64_platform_puts(&p, DT "firmware: UEFI revision 0x");
  arm64_platform_put_hex32(&p, p.firmware_revision);
  arm64_platform_puts(&p, "\n");
  arm64_platform_report_cpu(&p, DT);
  arm64_platform_report_mem(&p, DT);

  arm64_shell_init(&d.ctx, "Desktop", 0);
  d.ctx.out = term_console_out;
  d.ctx.out_user = &d;

  if (arm64_platform_gop_init(&p, 1280, 800) == 0) {
    d.s = &p.fb;
    d.W = (int)p.fb.width;
    d.H = (int)p.fb.height;
    arm64_platform_report_display(&p, DT);
    arm64_platform_puts(&p, DT "desktop: GOP framebuffer attached\n");
  } else {
    arm64_platform_report_display(&p, DT);
    d.s = 0;
  }

  dt_refresh_ctx(&d);
  d.cursor_x = d.W / 2;
  d.cursor_y = d.H / 2;
  term_clear(&d);
  desktop_seed_terminal(&d);
  dt_open(&d, WIN_ABOUT);

  if (d.s == 0) {
#ifdef NOVUS_ARM64_SMOKE
    d.ctx.out = desktop_console_out;
    d.ctx.out_user = &d;
    dt_refresh_ctx(&d);
    arm64_platform_puts(&p, DT "desktop ready (text fallback)\n");
    arm64_shell_emit(&d.ctx, "[ARM64-SMOKE] desktop ok");
    return EFI_SUCCESS;
#else
    d.ctx.out = desktop_console_out;
    d.ctx.out_user = &d;
    arm64_platform_puts(&p, DT "desktop ready (text fallback)\n");
    (void)desktop_text_fallback(&d);
    return EFI_SUCCESS;
#endif
  }

#ifdef NOVUS_ARM64_SMOKE
  dt_strcpy(d.term_input, TERM_COLS, "ver");
  d.term_len = 3;
  term_execute(&d);
  dt_strcpy(d.term_input, TERM_COLS, "status");
  d.term_len = 6;
  term_execute(&d);
  dt_open(&d, WIN_TERM);
  dt_open(&d, WIN_SETTINGS);
  desktop_draw(&d);
  arm64_platform_puts(&p, DT "desktop: smoke draw complete\n");
  arm64_platform_puts(&p, "[ARM64-SMOKE] desktop ok\n");
  return EFI_SUCCESS;
#else
  arm64_platform_puts(&p, DT "desktop ready\n");
  desktop_draw(&d);
  for (;;) {
    EFI_INPUT_KEY key;
    while (arm64_platform_poll_key(&p, &key)) {
      desktop_handle_key(&d, key);
    }
    desktop_handle_pointer(&d);
    desktop_tick(&d);
    if (d.need_draw) {
      desktop_draw(&d);
    }
    arm64_platform_stall(&p, 12000u);
  }
  return EFI_SUCCESS;
#endif
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  return desktop_edition_main(ImageHandle, SystemTable);
}
