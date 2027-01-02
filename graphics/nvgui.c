/**
 * Novus OS - NovusGUI widget library (M5).
 *
 * The controls are drawn from primitives only, so the whole look lives in
 * this file and depends on nothing but nd.h. Every visual state change
 * reports a damage rectangle; the caller (the demo today, the WM in M6)
 * redraws exactly that rectangle through ng_render().
 *
 * Event routing is the usual GUI contract: the topmost visible widget
 * under the pointer gets the event, clicks raise the window and set focus,
 * Tab/Shift+Tab walk the focusable widgets in tree order, and mouse drags
 * are captured by the widget that started them (slider knob, window title
 * bar). Nothing here assumes a particular screen size.
 */

#include "kernel.h"
#include "nvgui.h"
#include "nd_theme.h"
#include "nd_wallpaper.h"
#include "nd_ime.h"
#include "nd_icon.h"
#include "nd_anim.h"

static ng_ctx_t    g_ctx;
static ng_widget_t g_pool[NG_POOL_SIZE];
static UINT32      g_used;
static int         g_ready;
/* 0 means "not resolved yet": callers that run before ng_init() (the WM
 * clamps windows before the shell builds its desktop) still get a scale
 * derived from the live framebuffer. */
static INT32       g_ui_scale;

/* ---- small helpers ---------------------------------------------------- */

static int rect_hits(nd_rect_t a, nd_rect_t b) {
  return !nd_rect_empty(nd_rect_intersect(a, b));
}

/* ---- state transitions ------------------------------------------------ */

/* Easing curves (input and output in 0..1000). These are the shapes LVGL
 * ships as lv_anim_path_ease_out / lv_anim_path_ease_in_out, written out
 * with integer maths so the kernel needs no floating point. */
UINT32 ng_ease_linear(UINT32 x) { return (x > 1000u) ? 1000u : x; }

UINT32 ng_ease_out_cubic(UINT32 x) {
  UINT32 inv;

  if (x >= 1000u) {
    return 1000u;
  }
  inv = 1000u - x;
  return 1000u - (inv * inv * inv) / 1000000u;
}

UINT32 ng_ease_in_out_cubic(UINT32 x) {
  UINT32 inv;

  if (x >= 1000u) {
    return 1000u;
  }
  if (x < 500u) {
    return (4u * x * x * x) / 1000000u;
  }
  inv = 1000u - x;
  return 1000u - (4u * inv * inv * inv) / 1000000u;
}

UINT32 ng_anim_weight(UINT16 progress) {
  UINT32 p = (progress > 1000u) ? 1000u : (UINT32)progress;

  return (ng_ease_out_cubic(p) * 255u) / 1000u;
}

nd_color_t ng_color_mix(nd_color_t a, nd_color_t b, UINT32 t) {
  INT32 r;
  INT32 g;
  INT32 bl;
  INT32 al;

  if (t == 0u) {
    return a;
  }
  if (t >= 256u) {
    return b;
  }
  r = (INT32)ND_RED(a) + (((INT32)ND_RED(b) - (INT32)ND_RED(a)) * (INT32)t) / 256;
  g = (INT32)ND_GREEN(a) +
      (((INT32)ND_GREEN(b) - (INT32)ND_GREEN(a)) * (INT32)t) / 256;
  bl = (INT32)ND_BLUE(a) +
       (((INT32)ND_BLUE(b) - (INT32)ND_BLUE(a)) * (INT32)t) / 256;
  al = (INT32)ND_ALPHA(a) +
       (((INT32)ND_ALPHA(b) - (INT32)ND_ALPHA(a)) * (INT32)t) / 256;
  return ND_ARGB((UINT8)al, (UINT8)r, (UINT8)g, (UINT8)bl);
}

static UINT16 anim_step(UINT16 cur, UINT16 target, UINT16 step) {
  if (cur < target) {
    return (UINT16)((target - cur <= step) ? target : cur + step);
  }
  if (cur > target) {
    return (UINT16)((cur - target <= step) ? target : cur - step);
  }
  return cur;
}

static UINT32 widget_anim_id(const ng_widget_t *w) {
  return ND_ANIM_ID_WIDGET_BASE + (UINT32)(w - g_pool);
}

static void widget_appear_begin(ng_widget_t *w) {
  if (w == 0) {
    return;
  }
  if ((w->type == NG_PANEL || w->type == NG_CONTEXT_MENU) &&
      (w->flags & NG_WF_OVERLAY) != 0u &&
      nd_anim_start(widget_anim_id(w), ND_ANIM_CAT_TRANSITION,
                    NG_ANIM_APPEAR_MS)) {
    w->appear_p = 0u;
    return;
  }
  w->appear_p = 1000u;
}

static void widget_appear_end(ng_widget_t *w) {
  if (w == 0) {
    return;
  }
  (void)nd_anim_cancel(widget_anim_id(w));
  w->appear_p = 1000u;
}

static void damage_appear(ng_widget_t *w) {
  if (w == 0) {
    return;
  }
  ng_damage(nd_rect(w->abs.x, w->abs.y, w->abs.w,
                    w->abs.h + NG_ANIM_APPEAR_OFFSET + 2));
}

int ng_tick(void) {
  const UINT32 hover_ms = NG_ANIM_HOVER_TICKS * ND_ANIM_TICK_MS;
  const UINT32 press_ms = NG_ANIM_PRESS_TICKS * ND_ANIM_TICK_MS;
  UINT32       hover_ticks = 0u;
  UINT32       press_ticks = 0u;
  UINT16       hover_step = 1000u;
  UINT16       press_step = 1000u;
  int          anim_on = nd_anim_enabled(ND_ANIM_CAT_WIDGET);
  UINT32       i;
  int          changed = 0;

  if (!g_ready) {
    return 0;
  }
  if (anim_on) {
    hover_ticks = nd_anim_ticks(ND_ANIM_CAT_WIDGET, hover_ms);
    press_ticks = nd_anim_ticks(ND_ANIM_CAT_WIDGET, press_ms);
    if (hover_ticks == 0u) hover_ticks = 1u;
    if (press_ticks == 0u) press_ticks = 1u;
    hover_step = (UINT16)((1000u + hover_ticks - 1u) / hover_ticks);
    press_step = (UINT16)((1000u + press_ticks - 1u) / press_ticks);
  }
  for (i = 0; i < g_used; i++) {
    ng_widget_t *w = &g_pool[i];
    UINT16       th = 0u;
    UINT16       tp = 0u;
    UINT16       nh;
    UINT16       np;

    if ((w->flags & NG_WF_ENABLED) != 0u) {
      if ((w->state & (NG_ST_HOVER | NG_ST_PRESSED)) != 0u) {
        th = 1000u;
      }
      if ((w->state & NG_ST_PRESSED) != 0u) {
        tp = 1000u;
      }
    }
    if ((w->flags & NG_WF_VISIBLE) == 0u) {
      /* Not on screen: jump to the target so that showing it later starts
       * from the right value instead of replaying a stale fade. */
      w->hover_p = th;
      w->press_p = tp;
      if (w->appear_p < 1000u) {
        (void)nd_anim_cancel(widget_anim_id(w));
        w->appear_p = 1000u;
      }
      continue;
    }
    if (anim_on) {
      nh = anim_step(w->hover_p, th, hover_step);
      np = anim_step(w->press_p, tp, press_step);
    } else {
      /* Low-end / animations off: state changes are a cut, not a fade. */
      nh = th;
      np = tp;
    }
    if (nh != w->hover_p || np != w->press_p) {
      w->hover_p = nh;
      w->press_p = np;
      changed = 1;
      ng_damage_widget(w);
    }
    if ((w->flags & NG_WF_OVERLAY) != 0u && w->appear_p < 1000u) {
      UINT32 ap = nd_anim_progress(widget_anim_id(w));

      if (ap > 1000u) {
        ap = 1000u;
      }
      if ((UINT16)ap != w->appear_p) {
        w->appear_p = (UINT16)ap;
        changed = 1;
        damage_appear(w);
      }
    }
  }
  return changed;
}

static UINT32 default_flags(ng_type_t t) {
  switch (t) {
  case NG_BUTTON:
  case NG_CHECKBOX:
  case NG_TEXTBOX:
  case NG_SLIDER:
  case NG_LIST:
  case NG_TREE:
  case NG_ICON:
  case NG_SWATCH:
    return NG_WF_VISIBLE | NG_WF_ENABLED | NG_WF_FOCUSABLE;
  case NG_LABEL:
  case NG_PROGRESS:
    return NG_WF_VISIBLE;
  default:
    return NG_WF_VISIBLE | NG_WF_ENABLED;
  }
}

static void fmt_int(char *buf, INT32 value) {
  char  tmp[12];
  UINT32 n = 0;
  UINT32 i = 0;
  UINT32 v = (value < 0) ? (UINT32)(-value) : (UINT32)value;

  if (value < 0) {
    buf[i++] = '-';
  }
  if (v == 0u) {
    tmp[n++] = '0';
  }
  while (v > 0u) {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  while (n > 0u) {
    buf[i++] = tmp[--n];
  }
  buf[i] = '\0';
}

/* One palette, two resolutions: the same semantic roles map into the
 * widget theme in light and dark. Nothing here invents a colour - the
 * token file is the only place a literal lives, and the apps read the
 * same table through apps/src/theme.rs. */
static void theme_from_tokens(ng_theme_t *t) {
  const nd_tokens_t *tok = nd_tokens();

  t->desktop_top = tok->canvas_top;
  t->desktop_bottom = tok->canvas_bottom;
  t->win_bg = tok->surface;
  t->win_title = tok->card;
  t->win_title_dim = tok->card;
  t->win_border = tok->stroke;
  t->text = tok->text;
  t->text_dim = tok->dim;
  t->accent = tok->accent;
  t->accent_text = tok->on_accent;
  t->ctrl_bg = tok->card;
  t->ctrl_hover = tok->subtle;
  t->ctrl_border = tok->stroke;
}

static void theme_init(ng_theme_t *t) {
  (void)nd_theme_resolve();
  theme_from_tokens(t);
}

/* ---- damage ----------------------------------------------------------- */

void ng_damage(nd_rect_t r) {
  if (!g_ready || nd_rect_empty(r)) {
    return;
  }
  nd_damage_add(&g_ctx.damage, r);
}

/* A window's drop shadow is painted *outside* its rectangle (nd_shadow
 * spreads it by NG_SHADOW_SPREAD), so the pixels a window occupies are
 * not the pixels it has to repaint. Damaging the rectangle alone leaves
 * the shadow ring behind: unused by the next repaint, it survives every
 * move and darkens into a trail after a title-bar drag. */
static nd_rect_t window_visual(nd_rect_t r) {
  return nd_rect(r.x - NG_SHADOW_SPREAD, r.y - NG_SHADOW_SPREAD + 2,
                 r.w + NG_SHADOW_SPREAD * 2, r.h + NG_SHADOW_SPREAD * 2);
}

void ng_damage_widget(ng_widget_t *w) {
  if (w != 0) {
    ng_damage(w->type == NG_WINDOW ? window_visual(w->abs) : w->abs);
  }
}

int ng_take_damage_region(nd_damage_t *out) {
  if (!g_ready || g_ctx.damage.n == 0u) {
    return 0;
  }
  if (out != 0) {
    UINT32 i;

    for (i = 0u; i < g_ctx.damage.n; i++) {
      nd_damage_add(out, g_ctx.damage.r[i]);
    }
  }
  nd_damage_reset(&g_ctx.damage);
  return 1;
}

int ng_take_damage(nd_rect_t *out) {
  nd_damage_t d;

  nd_damage_reset(&d);
  if (!ng_take_damage_region(&d)) {
    return 0;
  }
  if (out != 0) {
    *out = nd_damage_bounds(&d);
  }
  return 1;
}



void ng_theme_apply(void) {
  if (!g_ready) {
    return;
  }
  theme_from_tokens(&g_ctx.theme);
  ng_damage(nd_rect(0, 0, g_ctx.surf->w, g_ctx.surf->h));
}

/* ---- layout ----------------------------------------------------------- */

nd_rect_t ng_window_client(ng_widget_t *w) {
  return nd_rect(w->abs.x + NG_BORDER, w->abs.y + NG_TITLE_H,
                 w->abs.w - NG_BORDER * 2,
                 w->abs.h - NG_TITLE_H - NG_BORDER);
}

static void layout_children(ng_widget_t *w, INT32 ox, INT32 oy,
                            ng_widget_t *win) {
  ng_widget_t *c;

  for (c = w->first; c != 0; c = c->next) {
    c->abs = nd_rect(ox + c->rect.x, oy + c->rect.y, c->rect.w, c->rect.h);
    if (c->type == NG_WINDOW) {
      nd_rect_t client = ng_window_client(c);
      c->window = c;
      layout_children(c, client.x, client.y, c);
    } else {
      c->window = win;
      layout_children(c, c->abs.x, c->abs.y, win);
    }
  }
}

void ng_layout(void) {
  if (!g_ready) {
    return;
  }
  g_ctx.root->abs = nd_rect(0, 0, g_ctx.surf->w, g_ctx.surf->h);
  layout_children(g_ctx.root, 0, 0, 0);
}

/* ---- resolution-independent metrics ----------------------------------- */

void ng_ui_scale_from_screen(INT32 w, INT32 h) {
  INT64 sx;
  INT64 sy;
  INT64 s;

  if (w <= 0 || h <= 0) {
    return;
  }
  sx = (INT64)w * 1000 / NG_UI_REF_W;
  sy = (INT64)h * 1000 / NG_UI_REF_H;
  s = (sx < sy) ? sx : sy;
  if (s < NG_UI_SCALE_MIN) {
    s = NG_UI_SCALE_MIN;
  }
  if (s > NG_UI_SCALE_MAX) {
    s = NG_UI_SCALE_MAX;
  }
  g_ui_scale = (INT32)s;
}

INT32 ng_ui_scale(void) {
  if (g_ui_scale == 0) {
    nd_surface_t *s = nd_screen();

    ng_ui_scale_from_screen(s != 0 ? s->w : NG_UI_REF_W,
                            s != 0 ? s->h : NG_UI_REF_H);
  }
  return g_ui_scale;
}

INT32 ng_ui_px(INT32 px) {
  return (INT32)(((INT64)px * (INT64)ng_ui_scale() + 500) / 1000);
}

/* ---- creation --------------------------------------------------------- */

ng_ctx_t *ng_init(nd_surface_t *surf) {
  memset(&g_ctx, 0, sizeof(g_ctx));
  memset(g_pool, 0, sizeof(g_pool));
  g_used = 0;
  if (surf == 0 || surf->px == 0) {
    g_ready = 0;
    return 0;
  }
  g_ctx.surf = surf;
  ng_ui_scale_from_screen(surf->w, surf->h);
  nd_damage_reset(&g_ctx.damage);
  theme_init(&g_ctx.theme);
  g_ready = 1;

  g_ctx.root = ng_create(0, NG_DESKTOP, 0, 0, surf->w, surf->h);
  if (g_ctx.root == 0) {
    g_ready = 0;
    return 0;
  }
  ng_layout();
  return &g_ctx;
}

ng_ctx_t *ng_ctx_get(void) { return g_ready ? &g_ctx : 0; }

void ng_shutdown(void) {
  g_ready = 0;
  g_used = 0;
  memset(&g_ctx, 0, sizeof(g_ctx));
  memset(g_pool, 0, sizeof(g_pool));
}

ng_widget_t *ng_create(ng_widget_t *parent, ng_type_t type, INT32 x, INT32 y,
                       INT32 w, INT32 h) {
  ng_widget_t *t;
  ng_widget_t *tail;

  if (!g_ready || g_used >= NG_POOL_SIZE) {
    return 0;
  }
  t = &g_pool[g_used++];
  memset(t, 0, sizeof(*t));
  t->type = type;
  t->id = (INT32)g_used;
  t->rect = nd_rect(x, y, w, h);
  t->abs = t->rect;
  t->flags = default_flags(type);
  t->parent = parent;
  t->appear_p = 1000u;

  if (parent != 0) {
    if (parent->first == 0) {
      parent->first = t;
    } else {
      tail = parent->first;
      while (tail->next != 0) {
        tail = tail->next;
      }
      tail->next = t;
    }
  }
  return t;
}

ng_widget_t *ng_window(ng_widget_t *w, const char *title, int closable) {
  UINT32 i;

  memset(&w->u.window, 0, sizeof(w->u.window));
  w->u.window.closable = (UINT8)(closable != 0);
  for (i = 0; i + 1u < NG_TITLE_MAX && title[i] != '\0'; i++) {
    w->u.window.title[i] = title[i];
  }
  w->on_action = 0;
  return w;
}

ng_widget_t *ng_label(ng_widget_t *w, const char *text, nd_color_t color,
                      UINT32 scale) {
  w->u.label.text = text;
  w->u.label.color = color;
  w->u.label.scale = (scale != 0u) ? scale : NG_TEXT_SCALE;
  w->u.label.align = 0;
  return w;
}

ng_widget_t *ng_button(ng_widget_t *w, const char *text, ng_action_fn fn) {
  w->u.button.text = text;
  w->u.button.icon = 0;
  w->u.button.img = 0;
  w->on_action = fn;
  return w;
}

ng_widget_t *ng_button_icon(ng_widget_t *w, const char *text,
                            ng_icon_kind_t kind, ng_action_fn fn) {
  w->u.button.text = text;
  w->u.button.icon = (UINT8)kind;
  w->u.button.img = 0;
  w->on_action = fn;
  return w;
}

ng_widget_t *ng_button_icon_image(ng_widget_t *w,
                                  const struct nd_icon_s *img) {
  if (w != 0) {
    w->u.button.img = img;
    ng_damage_widget(w);
  }
  return w;
}

ng_widget_t *ng_swatch(ng_widget_t *w, nd_color_t color, int selected,
                       ng_action_fn fn) {
  w->u.swatch.color = color;
  w->u.swatch.selected = (UINT8)(selected != 0);
  w->on_action = fn;
  return w;
}

/* ---- context menu ------------------------------------------------------ */

static INT32 menu_row_h(const ng_widget_t *w, UINT32 i) {
  return (w->u.menu.flags[i] & NG_MENU_SEPARATOR) != 0u ? 10 : 24;
}

static INT32 menu_height(const ng_widget_t *w) {
  INT32 h = 8;
  UINT32 i;

  for (i = 0; i < w->u.menu.count; i++) {
    h += menu_row_h(w, i);
  }
  return h;
}

static INT32 menu_index_at(const ng_widget_t *w, INT32 x, INT32 y) {
  INT32 yy;
  UINT32 i;

  if (!nd_rect_contains(w->abs, x, y)) {
    return -1;
  }
  yy = w->abs.y + 4;
  for (i = 0; i < w->u.menu.count; i++) {
    INT32 rh = menu_row_h(w, i);
    if (y >= yy && y < yy + rh) {
      return (INT32)i;
    }
    yy += rh;
  }
  return -1;
}

ng_widget_t *ng_menu(ng_widget_t *parent, ng_action_fn on_context,
                     ng_value_fn on_select) {
  ng_widget_t *w = ng_create(parent, NG_CONTEXT_MENU, 0, 0, 140, 100);

  if (w == 0) {
    return 0;
  }
  w->on_action = on_context;
  w->on_value = on_select;
  w->u.menu.count = 0;
  w->u.menu.hover = -1;
  w->flags |= NG_WF_OVERLAY;
  w->flags &= ~NG_WF_VISIBLE;
  g_ctx.menu = w;
  return w;
}

void ng_menu_items(ng_widget_t *w, const char **labels, const INT32 *ids,
                   const UINT8 *flags, UINT32 count) {
  UINT32 i;

  if (w == 0 || w->type != NG_CONTEXT_MENU) {
    return;
  }
  count = count > NG_MENU_MAX ? NG_MENU_MAX : count;
  for (i = 0; i < count; i++) {
    w->u.menu.labels[i] = labels[i];
    w->u.menu.ids[i] = ids[i];
    w->u.menu.flags[i] = flags[i];
  }
  w->u.menu.count = count;
  w->u.menu.hover = -1;
}

void ng_menu_open(ng_widget_t *w, INT32 x, INT32 y, INT32 screen_w,
                  INT32 screen_h) {
  INT32 mw = 120;
  INT32 mh;
  INT32 max_x;
  INT32 max_y;
  UINT32 i;

  if (w == 0 || w->type != NG_CONTEXT_MENU || w->u.menu.count == 0u) {
    return;
  }
  for (i = 0; i < w->u.menu.count; i++) {
    const char *label = w->u.menu.labels[i];
    INT32 tw;

    if (label == 0 || (w->u.menu.flags[i] & NG_MENU_SEPARATOR) != 0u) {
      continue;
    }
    tw = (INT32)nd_text_width(label, 1) + 32;
    if ((w->u.menu.flags[i] & NG_MENU_CHECKED) != 0u) {
      tw += 10;
    }
    if (tw > mw) {
      mw = tw;
    }
  }
  if (mw > 260) {
    mw = 260;
  }
  mh = menu_height(w);
  max_x = screen_w - mw - 4;
  max_y = screen_h - mh - 4;
  w->rect.x = x < 4 ? 4 : (x > max_x ? max_x : x);
  w->rect.y = y < 4 ? 4 : (y > max_y ? max_y : y);
  w->rect.w = mw;
  w->rect.h = mh;
  w->abs = w->rect;
  w->u.menu.hover = -1;
  ng_damage_widget(w);
  w->flags |= NG_WF_VISIBLE;
  widget_appear_begin(w);
  ng_damage_widget(w);
  damage_appear(w);
}

void ng_menu_close(ng_widget_t *w) {
  if (w == 0) {
    return;
  }
  if ((w->flags & NG_WF_VISIBLE) != 0u) {
    ng_damage_widget(w);
    damage_appear(w);
  }
  widget_appear_end(w);
  w->flags &= ~NG_WF_VISIBLE;
  w->u.menu.hover = -1;
}

ng_widget_t *ng_checkbox(ng_widget_t *w, const char *text, int checked,
                         ng_action_fn fn) {
  w->u.check.text = text;
  w->u.check.checked = (UINT8)(checked != 0);
  w->on_action = fn;
  return w;
}

ng_widget_t *ng_textbox(ng_widget_t *w, char *buf, UINT32 cap,
                        const char *placeholder) {
  UINT32 len = 0;

  while (buf != 0 && len + 1u < cap && buf[len] != '\0') {
    len++;
  }
  w->u.edit.buf = buf;
  w->u.edit.cap = cap;
  w->u.edit.len = len;
  w->u.edit.cursor = len;
  w->u.edit.scroll = 0;
  w->u.edit.placeholder = placeholder;
  w->u.edit.password = 0;
  return w;
}

ng_widget_t *ng_slider(ng_widget_t *w, INT32 min, INT32 max, INT32 value,
                       ng_value_fn fn) {
  if (max <= min) {
    max = min + 1;
  }
  if (value < min) {
    value = min;
  }
  if (value > max) {
    value = max;
  }
  w->u.slider.min = min;
  w->u.slider.max = max;
  w->u.slider.value = value;
  w->on_value = fn;
  return w;
}

ng_widget_t *ng_progress(ng_widget_t *w, INT32 permille, const char *text) {
  w->u.progress.permille = permille;
  w->u.progress.text = text;
  return w;
}

ng_widget_t *ng_list(ng_widget_t *w, const char **items, UINT32 count,
                     ng_value_fn fn) {
  w->u.list.items = items;
  w->u.list.count = count;
  w->u.list.sel = -1;
  w->u.list.top = 0;
  w->on_value = fn;
  return w;
}

ng_widget_t *ng_tree(ng_widget_t *w, ng_tnode_t *nodes, UINT32 count,
                     ng_value_fn fn) {
  w->u.tree.nodes = nodes;
  w->u.tree.count = count;
  w->u.tree.sel = -1;
  w->u.tree.top = 0;
  w->on_value = fn;
  return w;
}

ng_widget_t *ng_panel(ng_widget_t *w, nd_color_t color) {
  w->u.panel.color = color;
  w->u.panel.frame = 0;
  w->u.panel.radius = 0;
  w->u.panel.glass = 0;
  return w;
}

ng_widget_t *ng_icon(ng_widget_t *w, ng_icon_kind_t kind, UINT32 size,
                     ng_action_fn fn) {
  w->u.icon.kind = (UINT8)kind;
  w->u.icon.size = (UINT8)((size != 0u) ? size : 20u);
  w->u.icon.img = 0;
  w->on_action = fn;
  return w;
}

ng_widget_t *ng_icon_image(ng_widget_t *w, const nd_icon_t *img) {
  if (w != 0) {
    w->u.icon.img = img;
    ng_damage_widget(w);
  }
  return w;
}

void ng_panel_frame(ng_widget_t *w, int on) {
  if (w == 0 || w->type != NG_PANEL) {
    return;
  }
  w->u.panel.frame = (on != 0) ? 1u : 0u;
  /* Floating surfaces are glass, and glass reads as a lens only when the
   * corner is generous: the old 8 px card radius kept them looking like
   * Windows 11 flyouts. 18 px is the pill radius from the token table. */
  w->u.panel.radius = (UINT8)NG_PILL_CORNER;
  ng_damage_widget(w);
}

void ng_panel_glass(ng_widget_t *w, int level) {
  if (w == 0 || w->type != NG_PANEL) {
    return;
  }
  if (level < 0) {
    level = 0;
  }
  if (level > 2) {
    level = 2;
  }
  w->u.panel.glass = (UINT8)level;
  ng_damage_widget(w);
}

/* ---- visibility, focus, z-order --------------------------------------- */

/* 1 when `target` is `w` or one of its descendants. Hiding a container has
 * to release focus/hover/capture that live in its subtree, or keys keep
 * going to a textbox the user can no longer see. */
static int widget_contains(const ng_widget_t *w, const ng_widget_t *target) {
  const ng_widget_t *c;

  if (w == 0 || target == 0) {
    return 0;
  }
  if (w == target) {
    return 1;
  }
  for (c = w->first; c != 0; c = c->next) {
    if (widget_contains(c, target)) {
      return 1;
    }
  }
  return 0;
}

void ng_show(ng_widget_t *w, int visible) {
  int was_visible;

  if (w == 0) {
    return;
  }
  was_visible = (w->flags & NG_WF_VISIBLE) != 0u;
  if (visible) {
    w->flags |= NG_WF_VISIBLE;
    if (!was_visible && (w->flags & NG_WF_OVERLAY) != 0u) {
      widget_appear_begin(w);
    }
  } else {
    if (was_visible && (w->flags & NG_WF_OVERLAY) != 0u) {
      damage_appear(w);
    }
    widget_appear_end(w);
    w->flags &= ~NG_WF_VISIBLE;
    if (widget_contains(w, g_ctx.focus)) {
      /* The caret is about to disappear: the candidate window is painted
       * outside this widget, so nothing would ever repaint those pixels -
       * closing the start menu with pinyin still composing left the popup
       * floating over the desktop. */
      nd_ime_cancel();
      g_ctx.focus = 0;
    }
    if (widget_contains(w, g_ctx.hover)) {
      g_ctx.hover = 0;
    }
    if (widget_contains(w, g_ctx.capture)) {
      g_ctx.capture = 0;
    }
  }
  /* Damage the widget only when its visibility actually changed. The shell
   * polls the six taskbar run dots every timer tick (idle), and an
   * unconditional damage here turned that into a full compose+present on
   * every tick even when nothing on screen moved. */
  if (was_visible != (visible != 0)) {
    ng_damage_widget(w);
    if (visible && (w->flags & NG_WF_OVERLAY) != 0u) {
      damage_appear(w);
    }
  }
}

void ng_pointer_reset(void) {
  UINT32 i;

  if (!g_ready) {
    return;
  }
  for (i = 0; i < g_used; i++) {
    ng_widget_t *w = &g_pool[i];

    if ((w->state & (NG_ST_HOVER | NG_ST_PRESSED | NG_ST_FOCUS |
                     NG_ST_DRAG)) != 0u) {
      w->state &= ~(NG_ST_HOVER | NG_ST_PRESSED | NG_ST_FOCUS | NG_ST_DRAG);
      ng_damage_widget(w);
    }
  }
  g_ctx.hover = 0;
  g_ctx.capture = 0;
  g_ctx.drag_win = 0;
  g_ctx.focus = 0;
  g_ctx.buttons = 0;
}

void ng_set_enabled(ng_widget_t *w, int enabled) {
  if (w == 0) {
    return;
  }
  if (enabled) {
    w->flags |= NG_WF_ENABLED;
  } else {
    w->flags &= ~NG_WF_ENABLED;
  }
  ng_damage_widget(w);
}

int ng_fire(ng_widget_t *w) {
  if (w == 0 || (w->flags & NG_WF_ENABLED) == 0u || w->on_action == 0) {
    return 0;
  }
  w->on_action(&g_ctx, w);
  return 1;
}

void ng_textbox_action(ng_widget_t *w, ng_action_fn fn) {
  if (w != 0) {
    w->on_action = fn;
  }
}

void ng_set_label_text(ng_widget_t *w, const char *text) {
  if (w == 0 || text == 0 || w->u.label.text == text) {
    return;
  }
  w->u.label.text = text;
  ng_damage_widget(w);
}

void ng_focus_set(ng_widget_t *w) {
  if (g_ctx.focus == w) {
    return;
  }
  if (g_ctx.focus != 0) {
    /* Moving the keyboard off a text box ends its composition, and the popup
     * it drew has to go with it - a click on another control used to leave
     * the candidate window on screen with nothing left to redraw. */
    if (g_ctx.focus->type == NG_TEXTBOX) {
      nd_ime_cancel();
    }
    g_ctx.focus->state &= ~NG_ST_FOCUS;
    ng_damage_widget(g_ctx.focus);
  }
  g_ctx.focus = w;
  if (w != 0) {
    w->state |= NG_ST_FOCUS;
    ng_damage_widget(w);
  }
}

ng_widget_t *ng_focus_get(void) { return g_ctx.focus; }

static ng_widget_t *top_window(ng_widget_t *w) {
  while (w != 0 && w->type != NG_WINDOW) {
    w = w->parent;
  }
  return w;
}

void ng_raise(ng_widget_t *w) {
  ng_widget_t *win = top_window(w);
  ng_widget_t *p;
  ng_widget_t *prev = 0;

  if (win == 0 || win->parent == 0) {
    return;
  }
  /* Already the topmost child (last in the list)? Nothing to do. */
  for (p = win->parent->first; p != 0; p = p->next) {
    if (p->next == 0 && p == win) {
      return;
    }
  }
  for (p = win->parent->first; p != 0 && p != win; p = p->next) {
    prev = p;
  }
  if (p != win) {
    return;
  }
  if (prev != 0) {
    prev->next = win->next;
  } else {
    win->parent->first = win->next;
  }
  win->next = 0;
  for (p = win->parent->first; p->next != 0; p = p->next) {
  }
  p->next = win;
  ng_damage_widget(win);
}

/* ---- hit testing ------------------------------------------------------ */

static int interactive(const ng_widget_t *w) {
  return (w->flags & NG_WF_ENABLED) != 0u &&
         (w->type == NG_BUTTON || w->type == NG_CHECKBOX ||
          w->type == NG_TEXTBOX || w->type == NG_SLIDER ||
          w->type == NG_LIST || w->type == NG_TREE ||
          ((w->type == NG_ICON || w->type == NG_SWATCH) &&
           w->on_action != 0));
}

static ng_widget_t *hit_deep(ng_widget_t *w, INT32 x, INT32 y) {
  ng_widget_t *c;
  ng_widget_t *best = 0;

  for (c = w->first; c != 0; c = c->next) {
    if ((c->flags & NG_WF_VISIBLE) != 0u &&
        nd_rect_contains(c->abs, x, y)) {
      best = c; /* later siblings draw on top */
    }
  }
  if (best == 0) {
    return 0;
  }
  {
    ng_widget_t *deeper = hit_deep(best, x, y);
    return (deeper != 0) ? deeper : best;
  }
}

/* Walk up from the deepest hit to the nearest thing that reacts to input.
 * A label inside a window yields the window, a label inside nothing yields
 * NULL. */
static ng_widget_t *hit_test(INT32 x, INT32 y) {
  ng_widget_t *w = hit_deep(g_ctx.root, x, y);

  while (w != 0 && w->type != NG_WINDOW) {
    if (interactive(w)) {
      return w;
    }
    w = w->parent;
  }
  return w; /* the window itself, or NULL */
}

/* ---- drawing ---------------------------------------------------------- */

static void icon_glyph(nd_surface_t *s, INT32 cx, INT32 cy, INT32 b,
                       UINT8 kind, nd_color_t c);

static void draw_label(ng_widget_t *w) {
  const ng_ctx_t *c = &g_ctx;
  nd_surface_t   *s = c->surf;
  UINT32          scale = (w->u.label.scale != 0u) ? w->u.label.scale : 1u;
  UINT32          tw = nd_text_width(w->u.label.text, scale);
  INT32           x = w->abs.x;
  INT32           y = w->abs.y +
                (w->abs.h - (INT32)nd_text_height(w->u.label.text, scale)) / 2;

  if (w->u.label.align == 1u) {
    x += (w->abs.w - (INT32)tw) / 2;
  } else if (w->u.label.align == 2u) {
    x += w->abs.w - (INT32)tw;
  }
  nd_text(s, x, y, w->u.label.text, w->u.label.color, scale);
}

static void draw_button(ng_widget_t *w) {
  nd_surface_t  *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  nd_color_t     bg;
  nd_color_t     fg;
  UINT32         tw;
  INT32          ty;

  /* Tile style: icon above a caption, chrome only under the pointer. */
  if (w->u.button.icon != 0u) {
    /* Animated weights: the pointer wash and the accent ink fade in over
     * NG_ANIM_HOVER_TICKS instead of appearing in one frame. */
    UINT32 hot = ng_anim_weight(w->hover_p);
    UINT32 pressed = ng_anim_weight(w->press_p);
    /* A tile the shell has filtered out must read as filtered out. The
     * launcher dims every entry with ng_set_enabled() while the search box
     * holds a query, and button_fire() refuses to launch a disabled one -
     * but this tile path never consulted the flag, so an app that did not
     * match the query kept full-contrast ink and, worse, the pointer wash:
     * it looked live, and clicking it did nothing at all. */
    UINT8 disabled = (UINT8)((w->flags & NG_WF_ENABLED) == 0u);
    /* One caption size for every tile: a CJK glyph is 32 px at 2x, so a
     * five-character name would need 160 px and still be clipped at 1280.
     * Small captions under a 24 px icon also keep the column uniform. */
    UINT32 scale = 1u;
    INT32  glyph = ng_ui_px(24);
    INT32  icon_y = (w->abs.h >= ng_ui_px(64))
                        ? w->abs.y + ng_ui_px(22)
                        : w->abs.y + (w->abs.h - glyph) / 2;
    /* theme.text is right for a tile on a panel, and wrong for one drawn on
     * the photo: under the light theme it is a dark ink that sinks into a
     * dark wallpaper. Those tiles sample what is actually behind them and
     * take both the ink and the pointer wash from that sample. */
    nd_color_t ink = t->text;
    nd_color_t plate = t->ctrl_hover;
    nd_color_t plate_pressed = t->ctrl_border;

    if ((w->flags & NG_WF_INK_PAPER) != 0u) {
      int light = nd_wallpaper_luma(w->abs, t->desktop_bottom) >= 150u;

      ink = light ? ND_RGB(24, 32, 44) : ND_RGB(255, 255, 255);
      plate = light ? ND_ARGB(200u, 255, 255, 255) : ND_ARGB(150u, 12, 20, 32);
      plate_pressed = light ? ND_ARGB(235u, 255, 255, 255)
                            : ND_ARGB(185u, 12, 20, 32);
      if (disabled != 0u) {
        /* Mid grey clears both wallpapers: the sampled ink is either near
         * black or near white, and dimming towards the wrong end of that
         * pair would either vanish into the photo or look untouched. */
        ink = light ? ND_RGB(0x8C, 0x95, 0xA3) : ND_RGB(0x9A, 0xA4, 0xB4);
      }
    } else if (disabled != 0u) {
      ink = t->text_dim;
    }
    if (disabled != 0u) {
      hot = 0u;
      pressed = 0u;
    }

    if (hot != 0u) {
      nd_color_t wash = ng_color_mix(plate, plate_pressed, pressed);
      UINT32     a = (ND_ALPHA(wash) * hot) / 255u;

      if (a != 0u) {
        nd_round_blend_rect(s, nd_rect(w->abs.x + 2, w->abs.y + 2,
                                       w->abs.w - 4, w->abs.h - 4),
                            8, wash, (UINT8)a);
      }
    }
    if (w->u.button.img != 0) {
      const nd_icon_t *ic = w->u.button.img;

      nd_icon_blit(s, ic, w->abs.x + w->abs.w / 2 - (INT32)(ic->w / 2u),
                   icon_y + (glyph - (INT32)ic->h) / 2,
                   ng_color_mix(ink, t->accent, hot), 255);
    } else {
      icon_glyph(s, w->abs.x + w->abs.w / 2, icon_y, glyph, w->u.button.icon,
                 ng_color_mix(ink, t->accent, hot));
    }
    if (w->u.button.text != 0 && w->u.button.text[0] != '\0') {
      tw = nd_text_width(w->u.button.text, scale);
      ty = (w->abs.h >= ng_ui_px(64)) ? w->abs.y + w->abs.h - ng_ui_px(24)
                                      : w->abs.y + w->abs.h - ng_ui_px(16);
      nd_text(s, w->abs.x + (w->abs.w - (INT32)tw) / 2, ty,
              w->u.button.text, ink, scale);
    }
    return;
  }

  /* Animated state weights (0..255). Colour and body alpha are functions
   * of them, so hover and press fade rather than snap - the same idea as
   * LVGL's style properties per LV_STATE_*, with the state reached over
   * NG_ANIM_HOVER_TICKS instead of in one frame. */
  {
    UINT32 hot = ng_anim_weight(w->hover_p);
    UINT32 pressed = ng_anim_weight(w->press_p);

    if ((w->flags & NG_WF_ENABLED) == 0u) {
      bg = t->ctrl_bg;
      fg = t->text_dim;
    } else {
      bg = ng_color_mix(t->ctrl_bg, t->ctrl_hover, hot);
      bg = ng_color_mix(bg, t->accent, pressed);
      fg = ng_color_mix(t->text, t->accent_text, pressed);
    }
    /* Liquid Glass pill: a capsule rather than the old 6 px rectangle, a
     * translucent body so the surface behind it still shows, and the specular
     * rim that makes it read as a lens instead of a sticker. */
    {
      INT32 br = w->abs.h / 2;
      UINT8 body = 150u;

      if ((w->flags & NG_WF_ENABLED) == 0u) {
        body = 116u;
      } else {
        body = (UINT8)(150u + (36u * hot) / 255u + (26u * pressed) / 255u);
      }
      nd_round_blend_rect(s, w->abs, br, bg, body);
      nd_round_rim(s, w->abs, br, 96u, 28u);
      if ((w->state & NG_ST_FOCUS) != 0u && (w->state & NG_ST_PRESSED) == 0u) {
        nd_round_frame(s, nd_rect(w->abs.x + 3, w->abs.y + 3, w->abs.w - 6,
                                  w->abs.h - 6),
                       br - 3, 1, t->accent);
      }
    }
  }
  tw = nd_text_width(w->u.button.text, NG_TEXT_SCALE);
  ty = w->abs.y +
       (w->abs.h - (INT32)nd_text_height(w->u.button.text, NG_TEXT_SCALE)) / 2;
  nd_text(s, w->abs.x + ((w->abs.w - (INT32)tw) / 2), ty, w->u.button.text, fg,
          NG_TEXT_SCALE);
}

static void draw_checkbox(ng_widget_t *w) {
  nd_surface_t  *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32          th = (w->abs.h < 30) ? w->abs.h - 4 : 26;
  INT32          tw;
  INT32          ty;
  INT32          knob_r;
  INT32          kx;
  nd_rect_t     track;
  int            on = w->u.check.checked != 0u;
  int            enabled = (w->flags & NG_WF_ENABLED) != 0u;
  nd_color_t     fg = enabled ? t->text : t->text_dim;

  /* iOS-style switch. The old 18 px checkbox square is the one control in
   * the shell that never matched a phone at all; a capsule track with a
   * white knob is the shape the design language is built around. */
  if (th < 14) {
    th = 14;
  }
  tw = (th * 44) / 26;
  if (tw > w->abs.w) {
    tw = w->abs.w;
  }
  ty = w->abs.y + (w->abs.h - th) / 2;
  knob_r = th / 2 - 2;
  track = nd_rect(w->abs.x, ty, tw, th);

  nd_round_blend_rect(s, track, th / 2,
                      on ? (enabled ? t->accent : t->ctrl_border)
                         : t->ctrl_border,
                      (UINT8)(on ? (enabled ? 236u : 150u) : 168u));
  nd_round_rim(s, track, th / 2, 96u, 30u);
  if ((w->state & NG_ST_FOCUS) != 0u) {
    nd_round_frame(s, nd_rect(track.x - 2, track.y - 2, track.w + 4,
                              track.h + 4),
                   th / 2 + 2, 1, t->accent);
  }
  kx = on ? (w->abs.x + tw - th / 2) : (w->abs.x + th / 2);
  nd_fill_circle(s, kx, ty + th / 2, knob_r, ND_RGB(0xFF, 0xFF, 0xFF));
  nd_text(s, w->abs.x + tw + 12,
          w->abs.y +
              (w->abs.h - (INT32)nd_text_height(w->u.check.text, 2)) / 2,
          w->u.check.text, fg, NG_TEXT_SCALE);
}

/* Byte offset one codepoint after `off`. */
/* Edit positions are byte offsets into the UTF-8 buffer, not character
 * counts. Moving via the decoder preserves boundaries so backspace, caret
 * scrolling, and CJK hit placement never split a multibyte glyph. */
static UINT32 edit_skip(ng_widget_t *w, UINT32 off, int steps) {
  while (steps-- > 0 && off < w->u.edit.len) {
    const char *p = w->u.edit.buf + off;

    (void)nd_utf8_next(&p);
    off = (UINT32)(p - w->u.edit.buf);
  }
  return off;
}

/* Previous codepoint boundary before `off`. */
static UINT32 edit_prev(ng_widget_t *w, UINT32 off) {
  if (off == 0u) {
    return 0u;
  }
  off--;
  while (off > 0u && ((UINT8)w->u.edit.buf[off] & 0xC0u) == 0x80u) {
    off--;
  }
  return off;
}

/* Insert one codepoint at the caret. Returns 0 when the buffer is full or
 * `cp` is not a Unicode scalar value. Four-byte sequences are supported, so
 * supplementary-plane characters and emoji insert like any other glyph. */
int ng_edit_insert_cp(ng_widget_t *w, UINT32 cp) {
  char   enc[4];
  UINT32 i;
  UINT32 len;
  UINT32 off;

  if (w == 0 || w->type != NG_TEXTBOX) {
    return 0;
  }
  len = nd_utf8_encode(cp, enc);
  if (len == 0u) {
    return 0;
  }
  if (w->u.edit.len + len + 1u > w->u.edit.cap) {
    return 0;
  }
  off = w->u.edit.cursor;
  /* Shift the tail [off, len) right by `len`. Walking the *source* down keeps
   * the index a plain byte offset; the earlier form read `buf[i - len]` while
   * `i > off`, so inserting a multi-byte codepoint at the start (off < len)
   * walked `i` below `len`, the unsigned subtraction wrapped to 0xFFFFFFFF
   * and the read landed four gigabytes above the buffer - a kernel #PF on
   * the first committed pinyin character. */
  for (i = w->u.edit.len; i > off; ) {
    i--;
    w->u.edit.buf[i + len] = w->u.edit.buf[i];
  }
  for (i = 0; i < len; i++) {
    w->u.edit.buf[off + i] = (char)enc[i];
  }
  w->u.edit.len += len;
  w->u.edit.cursor = off + len;
  w->u.edit.buf[w->u.edit.len] = '\0';
  ng_damage_widget(w);
  return 1;
}

/* Insert UTF-8 text (used by the IME for a whole candidate). */
int ng_edit_insert_text(ng_widget_t *w, const char *text) {
  int ok = 1;

  while (text != 0 && *text != '\0') {
    UINT32 cp = nd_utf8_next(&text);

    if (!ng_edit_insert_cp(w, cp)) {
      ok = 0;
      break;
    }
  }
  (void)nd_utf8_next;
  return ok;
}

static nd_rect_t g_caret; /* last drawn caret, screen coordinates */
static int       g_caret_ok;

int ng_focus_caret(nd_rect_t *out) {
  if (!g_caret_ok) {
    return 0;
  }
  if (out != 0) {
    *out = g_caret;
  }
  return 1;
}

static void draw_textbox(ng_widget_t *w) {
  nd_surface_t  *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32          tx = w->abs.x + NG_PAD;
  INT32          ty;
  UINT32         max_px;
  UINT32         cell;
  const char    *shown;

  nd_round_rect(s, w->abs, NG_CONTROL_CORNER, t->ctrl_bg);
  nd_round_frame(s, w->abs, NG_CONTROL_CORNER, 1,
                 (w->state & NG_ST_FOCUS) != 0u ? t->accent : t->ctrl_border);

  if (w->abs.w <= NG_PAD * 2) {
    return;
  }
  shown = (w->u.edit.len == 0u && w->u.edit.placeholder != 0)
              ? w->u.edit.placeholder : w->u.edit.buf;
  cell = nd_text_height(shown, NG_TEXT_SCALE);
  ty = w->abs.y + (w->abs.h - (INT32)cell) / 2;
  max_px = (UINT32)(w->abs.w - NG_PAD * 2);
  if (w->u.edit.len == 0u && w->u.edit.placeholder != 0) {
    nd_text_limit(s, tx, ty, w->u.edit.placeholder, max_px, t->text_dim,
                  NG_TEXT_SCALE);
    /* An empty box still has a caret, at the text start, and the composing
     * window is anchored to it. Returning here without recording the caret
     * left ng_focus_caret() false, so nd_ime_draw() bailed out and pinyin
     * typed into a freshly clicked box showed neither the letters nor the
     * candidates until something had already been committed. */
    if ((w->state & NG_ST_FOCUS) != 0u) {
      INT32 cx = tx + 3;

      nd_fill_rect(s, nd_rect(cx, ty - 1, 2, (INT32)cell + 2), t->accent);
      g_caret = nd_rect(cx, ty, 2, (INT32)cell);
      g_caret_ok = 1;
    } else if (g_ctx.focus == w) {
      g_caret_ok = 0;
    }
    return;
  }

  /* Scroll by codepoint so the caret stays inside the box: pull the window
   * forward while the text before the caret is wider than the box. */
  if (w->u.edit.cursor < w->u.edit.scroll) {
    w->u.edit.scroll = w->u.edit.cursor;
  }
  while (w->u.edit.scroll < w->u.edit.cursor &&
         nd_text_width_n(w->u.edit.buf + w->u.edit.scroll,
                         w->u.edit.cursor - w->u.edit.scroll,
                         NG_TEXT_SCALE) > max_px) {
    w->u.edit.scroll = edit_skip(w, w->u.edit.scroll, 1);
  }
  shown = w->u.edit.buf + w->u.edit.scroll;
  if (w->u.edit.password != 0u) {
    static char dots[128];
    UINT32      i = 0;
    UINT32      off = w->u.edit.scroll;

    while (off < w->u.edit.len && i + 1u < sizeof(dots)) {
      dots[i++] = '*';
      off = edit_skip(w, off, 1);
    }
    dots[i] = '\0';
    shown = dots;
  }
  nd_text_limit(s, tx, ty, shown, max_px, t->text, NG_TEXT_SCALE);

  if ((w->state & NG_ST_FOCUS) != 0u) {
    INT32 cx = tx + (INT32)nd_text_width_n(w->u.edit.buf + w->u.edit.scroll,
                                           w->u.edit.cursor - w->u.edit.scroll,
                                           NG_TEXT_SCALE) +
               3;
    nd_fill_rect(s, nd_rect(cx, ty - 1, 2, (INT32)cell + 2), t->accent);
    g_caret = nd_rect(cx, ty, 2, (INT32)cell);
    g_caret_ok = 1;
  } else if (g_ctx.focus == w) {
    g_caret_ok = 0;
  }
}


static void draw_slider(ng_widget_t *w) {
  nd_surface_t  *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32          cy = w->abs.y + w->abs.h / 2;
  INT32          x0 = w->abs.x + 8;
  INT32          x1 = w->abs.x + w->abs.w - 8;
  INT32          span = (w->u.slider.max > w->u.slider.min)
                           ? (w->u.slider.max - w->u.slider.min)
                           : 1;
  INT32          knob = x0 + (INT32)(((INT64)(w->u.slider.value - w->u.slider.min) *
                                    (x1 - x0)) / span);
  INT32          r = (w->abs.h < 26) ? w->abs.h / 2 - 2 : 10;

  if (x1 <= x0) {
    return;
  }
  /* iOS slider: a thin capsule track, the filled part in the accent, and a
   * plain white knob. The old version painted a 4 px bar and put an accent
   * dot in the middle of the knob, which reads as a radio button. */
  nd_round_blend_rect(s, nd_rect(x0, cy - 3, x1 - x0, 6), 3,
                      ND_RGB(0x8A, 0x90, 0x9A), 120u);
  if (knob - x0 > 4) {
    nd_round_rect(s, nd_rect(x0, cy - 3, knob - x0, 6), 3, t->accent);
  }
  nd_fill_circle(s, knob, cy, r, ND_RGB(0xFF, 0xFF, 0xFF));
  if ((w->state & NG_ST_FOCUS) != 0u) {
    nd_circle(s, knob, cy, r + 2, t->accent);
  }
}

static void draw_progress(ng_widget_t *w) {
  nd_surface_t     *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32             pw = w->u.progress.permille;
  char              text[16];
  UINT32            tw;

  if (pw < 0) {
    pw = 0;
  }
  if (pw > 1000) {
    pw = 1000;
  }
  nd_round_blend_rect(s, w->abs, w->abs.h / 2, ND_RGB(0x8A, 0x90, 0x9A), 118u);
  if (pw > 0) {
    nd_round_rect(s, nd_rect(w->abs.x, w->abs.y,
                             w->abs.w * pw / 1000, w->abs.h),
                  w->abs.h / 2, t->accent);
  }
  if (w->u.progress.text != 0) {
    text[0] = '\0';
    nd_text(s, w->abs.x + NG_PAD,
            w->abs.y +
                (w->abs.h - (INT32)nd_text_height(w->u.progress.text,
                                                  NG_TEXT_SCALE)) / 2,
            w->u.progress.text, t->text, NG_TEXT_SCALE);
  } else {
    fmt_int(text, pw / 10);
    {
      UINT32 n = 0;
      while (text[n] != '\0') {
        n++;
      }
      text[n] = '%';
      text[n + 1] = '\0';
    }
    tw = nd_text_width(text, NG_TEXT_SCALE);
    nd_text(s, w->abs.x + (w->abs.w - (INT32)tw) / 2,
            w->abs.y +
                (w->abs.h - (INT32)nd_text_height(text, NG_TEXT_SCALE)) / 2,
            text, t->accent_text, NG_TEXT_SCALE);
  }
}

static INT32 list_visible_rows(ng_widget_t *w) {
  INT32 rows = (w->abs.h - 2) / NG_ROW_H;
  return (rows > 0) ? rows : 1;
}

static void draw_list(ng_widget_t *w) {
  nd_surface_t     *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32             rows = list_visible_rows(w);
  INT32             i;

  nd_round_rect(s, w->abs, NG_CONTROL_CORNER, t->ctrl_bg);
  nd_round_frame(s, w->abs, NG_CONTROL_CORNER, 1,
                 (w->state & NG_ST_FOCUS) != 0u ? t->accent : t->ctrl_border);
  for (i = 0; i < rows; i++) {
    INT32 idx = w->u.list.top + i;
    nd_rect_t row;
    if (idx < 0 || (UINT32)idx >= w->u.list.count) {
      break;
    }
    row = nd_rect(w->abs.x + 2, w->abs.y + 1 + i * NG_ROW_H, w->abs.w - 4,
                  NG_ROW_H);
    if (idx == w->u.list.sel) {
      nd_round_rect(s, row, 4, t->accent);
    }
    nd_text(s, row.x + 8,
            row.y + (NG_ROW_H -
                     (INT32)nd_text_height(w->u.list.items[idx],
                                           NG_TEXT_SCALE)) / 2,
            w->u.list.items[idx],
            (idx == w->u.list.sel) ? t->accent_text : t->text, NG_TEXT_SCALE);
  }
  if (w->u.list.count > (UINT32)rows) {
    INT32 track_h = w->abs.h - 8;
    INT32 thumb_h = track_h * rows / (INT32)w->u.list.count;
    INT32 max_top = (INT32)w->u.list.count - rows;
    INT32 ty = w->abs.y + 4;
    if (thumb_h < 12) {
      thumb_h = 12;
    }
    if (max_top > 0) {
      ty += (track_h - thumb_h) * w->u.list.top / max_top;
    }
    nd_round_rect(s, nd_rect(w->abs.x + w->abs.w - 7, ty, 4, thumb_h), 2,
                  t->ctrl_border);
  }
}

/* Visible rows of the tree: a collapsed node hides every following node
 * with a greater depth. */
static INT32 tree_next_visible(ng_widget_t *w, INT32 from) {
  INT32 i;
  INT32 hide_below = 0x7FFF;

  for (i = 0; i <= from && (UINT32)i < w->u.tree.count; i++) {
    ng_tnode_t *n = &w->u.tree.nodes[i];
    if (n->depth > hide_below) {
      continue;
    }
    hide_below = (n->has_children != 0u && n->expanded == 0u)
                     ? (INT32)n->depth
                     : 0x7FFF;
  }
  for (i = from + 1; (UINT32)i < w->u.tree.count; i++) {
    ng_tnode_t *n = &w->u.tree.nodes[i];
    if (n->depth > hide_below) {
      continue;
    }
    hide_below = (n->has_children != 0u && n->expanded == 0u)
                     ? (INT32)n->depth
                     : 0x7FFF;
    return i;
  }
  return -1;
}

/* The node index of a visible row, or -1. Collapsed subtrees mean row
 * numbers and array indexes diverge, so every hit test goes through
 * here. */
static INT32 tree_row_node(ng_widget_t *w, INT32 row) {
  INT32 idx = -1;

  while (row-- >= 0) {
    idx = tree_next_visible(w, idx);
    if (idx < 0) {
      return -1;
    }
  }
  return idx;
}

static void draw_tree(ng_widget_t *w) {
  nd_surface_t     *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32             rows = list_visible_rows(w);
  INT32             idx = -1;
  INT32             skip = w->u.tree.top;
  INT32             i;

  nd_round_rect(s, w->abs, NG_CONTROL_CORNER, t->ctrl_bg);
  nd_round_frame(s, w->abs, NG_CONTROL_CORNER, 1,
                 (w->state & NG_ST_FOCUS) != 0u ? t->accent : t->ctrl_border);
  while (skip-- > 0) {
    idx = tree_next_visible(w, idx);
    if (idx < 0) {
      return;
    }
  }
  for (i = 0; i < rows; i++) {
    ng_tnode_t *n;

    idx = tree_next_visible(w, idx);
    if (idx < 0) {
      break;
    }
    n = &w->u.tree.nodes[idx];
    nd_rect_t   row = nd_rect(w->abs.x + 2, w->abs.y + 1 + i * NG_ROW_H,
                              w->abs.w - 4, NG_ROW_H);
    INT32       x = row.x + 6 + (INT32)n->depth * 16;
    INT32       ty = row.y + (NG_ROW_H -
                              (INT32)nd_text_height(n->text, NG_TEXT_SCALE)) / 2;

    if (idx == w->u.tree.sel) {
      nd_round_rect(s, row, 4, t->accent);
    }
    if (n->has_children != 0u) {
      nd_rect_t box = nd_rect(x, row.y + 6, 12, 12);
      nd_round_rect(s, box, 2, t->ctrl_hover);
      nd_fill_rect(s, nd_rect(box.x + 3, box.y + 5, 6, 2), t->text);
      if (n->expanded == 0u) {
        nd_fill_rect(s, nd_rect(box.x + 5, box.y + 3, 2, 6), t->text);
      }
    }
    nd_text(s, x + 18, ty, n->text,
            (idx == w->u.tree.sel) ? t->accent_text : t->text, NG_TEXT_SCALE);
  }
}

/* Windows 11 caption buttons: 46x32 hit areas, right-aligned, close turns
 * red under the pointer. Shared shape with the WM's own chrome so a shell
 * window and a client window look like the same system. */
void ng_draw_caption(nd_surface_t *s, nd_rect_t frame, const ng_theme_t *t,
                     int hovered, int count) {
  INT32        bw = 46;
  INT32        bh = 32;
  INT32        i;

  for (i = 0; i < count; i++) {
    nd_rect_t b = nd_rect(frame.x + frame.w - (INT32)(i + 1) * bw,
                          frame.y, bw, bh);
    int       is_close = (i == 0);
    int       hot = (hovered == (INT32)i + 1);

    if (hot) {
      nd_fill_rect(s, b, is_close ? nd_tokens()->danger : t->ctrl_hover);
    }
    if (is_close) {
      INT32 c = b.x + bw / 2;
      INT32 m = b.y + bh / 2;

      nd_line(s, c - 5, m - 5, c + 5, m + 5,
              hot ? ND_RGB(0xFF, 0xFF, 0xFF) : t->text);
      nd_line(s, c + 5, m - 5, c - 5, m + 5,
              hot ? ND_RGB(0xFF, 0xFF, 0xFF) : t->text);
    } else if (i == 1) {
      nd_frame(s, nd_rect(b.x + bw / 2 - 5, b.y + bh / 2 - 5, 10, 10), 1,
               t->text);
    } else {
      nd_hline(s, b.x + bw / 2 - 5, b.x + bw / 2 + 6, b.y + bh / 2, t->text);
    }
  }
}

static void draw_window(ng_widget_t *w) {
  nd_surface_t     *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  nd_color_t        title_bg;

  nd_shadow_fluent(s, w->abs, 4);
  /* Shell windows are Liquid Glass all the way through: their client area
   * has no opaque fill of its own, so the body is the material. */
  nd_liquid_fill(s, w->abs, NG_WINDOW_CORNER, 130u);

  title_bg = (w->state & (NG_ST_DRAG | NG_ST_FOCUS)) != 0u ? t->win_title
                                                           : t->win_title_dim;
  {
    nd_rect_t title_r = nd_rect(w->abs.x, w->abs.y, w->abs.w, NG_TITLE_H);
    nd_rect_t dmg = s->clip;

    /* The title bar narrows the clip to its own rectangle, but it must not
     * widen it: a title repaint is still only allowed inside the damage the
     * WM asked for. Widening it here repainted the whole title band on every
     * scanline, and the glass, which tints what is already there, got
     * re-tinted once per line. */
    nd_surface_set_clip(s, nd_rect_intersect(title_r, dmg));
    nd_liquid_fill(s, title_r, NG_WINDOW_CORNER, 116u);
    nd_liquid_sheen(s, title_r, NG_WINDOW_CORNER, 42u);
    nd_round_blend_rect(s, title_r, NG_WINDOW_CORNER, title_bg,
                        (UINT8)((w->state & (NG_ST_DRAG | NG_ST_FOCUS)) != 0u
                                    ? 56u
                                    : 28u));
    nd_surface_set_clip(s, dmg);
  }
  nd_hline(s, w->abs.x + 1, w->abs.x + w->abs.w - 2,
           w->abs.y + NG_TITLE_H - 1, t->win_border);
  nd_round_rim(s, w->abs, NG_WINDOW_CORNER, 128u, 40u);

  nd_text(s, w->abs.x + 12,
          w->abs.y + (NG_TITLE_H - (INT32)nd_text_height(w->u.window.title, 2)) / 2,
          w->u.window.title, t->text, NG_TEXT_SCALE);

  if (w->u.window.closable != 0u) {
    ng_draw_caption(s, w->abs, t, -1, 3);
  }
}


/* ---- icons ------------------------------------------------------------ */
/* Monochrome glyphs built from the same primitives a client can send.
 * `box` is the square the glyph is drawn in; the stroke weight is 2 px at
 * the 20 px default so it stays legible on the 16 px CJK grid. */
static void icon_glyph(nd_surface_t *s, INT32 cx, INT32 cy, INT32 b,
                       UINT8 kind, nd_color_t c) {
  INT32 h = b / 2;

  switch (kind) {
  case NG_ICON_START: {
    INT32 q = (b * 9) / 20;
    INT32 g = (b * 3) / 20;

    nd_round_rect(s, nd_rect(cx - q - g / 2, cy - q - g / 2, q, q), 1, c);
    nd_round_rect(s, nd_rect(cx + g / 2, cy - q - g / 2, q, q), 1, c);
    nd_round_rect(s, nd_rect(cx - q - g / 2, cy + g / 2, q, q), 1, c);
    nd_round_rect(s, nd_rect(cx + g / 2, cy + g / 2, q, q), 1, c);
    break;
  }
  case NG_ICON_FILES:
    nd_round_frame(s, nd_rect(cx - h, cy - h + 2, h, 7), 2, 2, c);
    nd_round_frame(s, nd_rect(cx - h, cy - h + 6, b, b - 8), 2, 2, c);
    break;
  case NG_ICON_VOLUME:
    nd_round_frame(s, nd_rect(cx - h, cy - 3, 5, 7), 1, 1, c);
    nd_line(s, cx - h + 4, cy - 3, cx - 2, cy - h + 2, c);
    nd_line(s, cx - 2, cy - h + 2, cx - 2, cy + h - 2, c);
    nd_line(s, cx - 2, cy + h - 2, cx - h + 4, cy + 3, c);
    nd_line(s, cx + 1, cy - 4, cx + 3, cy - 2, c);
    nd_vline(s, cx + 3, cy - 2, cy + 2, c);
    nd_line(s, cx + 3, cy + 2, cx + 1, cy + 4, c);
    nd_line(s, cx + 4, cy - 7, cx + 7, cy - 4, c);
    nd_vline(s, cx + 7, cy - 4, cy + 4, c);
    nd_line(s, cx + 7, cy + 4, cx + 4, cy + 7, c);
    break;
  case NG_ICON_TASKS: {
    INT32 i;

    for (i = 0; i < 3; i++) {
      INT32 y = cy - h + 4 + i * (b / 3);

      nd_fill_circle(s, cx - h + 2, y + 1, 2, c);
      nd_fill_rect(s, nd_rect(cx - h + 7, y, b - 9, 2), c);
    }
    break;
  }
  case NG_ICON_SETTINGS: {
    INT32 i;

    nd_circle(s, cx, cy, h - 3, c);
    nd_fill_circle(s, cx, cy, 3, c);
    for (i = 0; i < 4; i++) {
      static const INT32 dx[4] = {0, 1, 0, -1};
      static const INT32 dy[4] = {-1, 0, 1, 0};

      nd_line(s, cx + dx[i] * (h - 2), cy + dy[i] * (h - 2),
              cx + dx[i] * (h - 5), cy + dy[i] * (h - 5), c);
    }
    break;
  }
  case NG_ICON_NET: {
    INT32 i;

    for (i = 0; i < 3; i++) {
      INT32 w = h - i * (b / 7);

      nd_hline(s, cx - w, cx + w, cy - h + 4 + i * 4, c);
    }
    nd_fill_circle(s, cx, cy + h - 2, 2, c);
    break;
  }
  case NG_ICON_SEARCH:
    nd_circle(s, cx - 1, cy - 1, h - 3, c);
    nd_line(s, cx + 3, cy + 3, cx + h - 1, cy + h - 1, c);
    break;
  case NG_ICON_POWER:
    nd_circle(s, cx, cy + 1, h - 3, c);
    nd_fill_rect(s, nd_rect(cx - 1, cy - h, 3, h + 2), c);
    break;
  case NG_ICON_SUN: {
    INT32 i;

    nd_fill_circle(s, cx, cy, 4, c);
    for (i = 0; i < 8; i++) {
      static const INT32 dx[8] = {0, 1, 1, 1, 0, -1, -1, -1};
      static const INT32 dy[8] = {-1, -1, 0, 1, 1, 1, 0, -1};

      nd_line(s, cx + dx[i] * 6, cy + dy[i] * 6, cx + dx[i] * (h - 1),
              cy + dy[i] * (h - 1), c);
    }
    break;
  }
  case NG_ICON_MOON:
    /* A crescent: a filled disc with a second disc punched out in the
     * surface colour. Both colours come from the theme, so it works on a
     * card in light and dark alike. */
    nd_fill_circle(s, cx - 1, cy, h - 2, c);
    nd_fill_circle(s, cx + 5, cy - 3, h - 3, g_ctx.theme.ctrl_bg);
    break;
  case NG_ICON_AUTO: {
    INT32 i;

    nd_circle(s, cx, cy, h - 2, c);
    for (i = -h + 3; i <= 0; i++) {
      INT32 w = 0;
      INT32 r = h - 2;

      while (w * w + i * i <= r * r && cx - w > cx - r) {
        w++;
      }
      nd_hline(s, cx - w + 1, cx - 1, cy + i, c);
    }
    break;
  }
  case NG_ICON_INSTALL:
    nd_fill_rect(s, nd_rect(cx - 1, cy - h, 3, h + 2), c);
    nd_line(s, cx - 5, cy + 2, cx, cy + h - 3, c);
    nd_line(s, cx + 5, cy + 2, cx, cy + h - 3, c);
    nd_fill_rect(s, nd_rect(cx - h, cy + h - 1, b, 2), c);
    break;
  case NG_ICON_TERM:
    /* A terminal window: rounded outline with a `>` prompt and a baseline. */
    nd_round_frame(s, nd_rect(cx - h, cy - h + 1, b, b - 2), 3, 2, c);
    nd_line(s, cx - h + 4, cy - 4, cx - h + 8, cy, c);
    nd_line(s, cx - h + 8, cy, cx - h + 4, cy + 4, c);
    nd_hline(s, cx + 1, cx + h - 4, cy + 4, c);
    break;
  case NG_ICON_CHECK:
    nd_line(s, cx - h + 2, cy, cx - 2, cy + h - 3, c);
    nd_line(s, cx - 2, cy + h - 3, cx + h - 1, cy - h + 2, c);
    break;
  case NG_ICON_CHEVRON:
    nd_line(s, cx - 2, cy - 4, cx + 2, cy, c);
    nd_line(s, cx + 2, cy, cx - 2, cy + 4, c);
    break;
  case NG_ICON_DISK:
    nd_round_rect(s, nd_rect(cx - h, cy - h + 1, b, b - 3), 3, c);
    nd_hline(s, cx - h + 3, cx + h - 3, cy + h - 4, g_ctx.theme.ctrl_bg);
    break;
  case NG_ICON_DEVICES:
    /* A plug-in card: a chip outline with a contact pin above and below. */
    nd_round_frame(s, nd_rect(cx - h, cy - h + 1, b, b - 2), 3, 2, c);
    nd_round_frame(s, nd_rect(cx - h + 4, cy - h + 5, b - 8, b - 12), 2, 1, c);
    nd_hline(s, cx - 1, cx + 1, cy - h - 2, c);
    nd_hline(s, cx - 1, cx + 1, cy + h + 1, c);
    break;
  case NG_ICON_WIFI:
    /* Two arcs opening upwards plus the dot, the Windows 11 signal
     * shape - the vector fallback for a medium without the ICO. */
    {
      INT32 r = h + 1;

      nd_line(s, cx - r, cy + 2, cx, cy - r + 1, c);
      nd_line(s, cx, cy - r + 1, cx + r, cy + 2, c);
      nd_line(s, cx - r / 2, cy + 6, cx, cy + 1, c);
      nd_line(s, cx, cy + 1, cx + r / 2, cy + 6, c);
      nd_hline(s, cx - 1, cx + 1, cy + h + 1, c);
    }
    break;
  case NG_ICON_NOTIFY:
    /* A bell: top knob, dome body, flared rim and clapper. Filled so it
     * stays legible at the dock's small tray size; the unread count badge
     * is painted by the shell overlay next to it. */
    nd_fill_circle(s, cx, cy - h + 2, 2, c);
    nd_fill_ellipse(s, cx, cy - 1, h - 3, h - 2, c);
    nd_fill_rect(s, nd_rect(cx - h + 1, cy + h - 6, b - 2, 3), c);
    nd_fill_circle(s, cx, cy + h - 9, 2, c);
    nd_hline(s, cx - h + 3, cx + h - 3, cy + h - 3, c);
    break;
  default:
    break;
  }
}

static void draw_icon(ng_widget_t *w) {
  nd_surface_t     *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  UINT8             b = (w->u.icon.size != 0u) ? w->u.icon.size : 20u;
  UINT32            hot = ng_anim_weight(w->hover_p);
  UINT32            pressed = ng_anim_weight(w->press_p);
  nd_color_t        fg = ng_color_mix(t->text, t->accent, hot);
  INT32             cx = w->abs.x + w->abs.w / 2;
  INT32             cy = w->abs.y + w->abs.h / 2;

  if (hot != 0u) {
    nd_round_blend_rect(s, nd_rect(w->abs.x + 2, w->abs.y + 2, w->abs.w - 4,
                                   w->abs.h - 4),
                        6, t->ctrl_hover, (UINT8)hot);
  }
  if (pressed != 0u) {
    nd_round_blend_rect(s, nd_rect(w->abs.x + 3, w->abs.y + 3, w->abs.w - 6,
                                   w->abs.h - 6),
                        5, t->ctrl_border, (UINT8)pressed);
  }
  if ((w->flags & NG_WF_ENABLED) == 0u) {
    fg = t->text_dim;
  }
  if (w->u.icon.img != 0) {
    /* A decoded image icon: blitted at the requested size, centred in the
     * widget, tinted with the same colour the vector shape would use so
     * light and dark themes both stay legible. */
    const nd_icon_t *ic = w->u.icon.img;

    nd_icon_blit(s, ic, cx - (INT32)(ic->w / 2u), cy - (INT32)(ic->h / 2u), fg,
                 (UINT8)((w->flags & NG_WF_ENABLED) == 0u ? 150u : 255u));
    return;
  }
  icon_glyph(s, cx, cy, (INT32)b, w->u.icon.kind, fg);
}

static void draw_swatch(ng_widget_t *w) {
  nd_surface_t     *s = g_ctx.surf;
  const ng_theme_t *t = &g_ctx.theme;
  INT32             r = (w->abs.w < w->abs.h ? w->abs.w : w->abs.h) / 2 - 5;
  INT32             cx = w->abs.x + w->abs.w / 2;
  INT32             cy = w->abs.y + w->abs.h / 2;

  if (r < 3) {
    r = 3;
  }
  if ((w->state & (NG_ST_HOVER | NG_ST_PRESSED)) != 0u) {
    nd_circle(s, cx, cy, r + 3, t->text_dim);
  }
  nd_fill_circle(s, cx, cy, r, w->u.swatch.color);
  if (w->u.swatch.selected != 0u) {
    nd_circle(s, cx, cy, r + 3, t->accent);
    nd_circle(s, cx, cy, r + 4, t->accent);
  }
}

static void draw_menu(ng_widget_t *w) {
  const ng_theme_t *t = &g_ctx.theme;
  nd_surface_t *s = g_ctx.surf;
  INT32 yy = w->abs.y + 4;
  UINT32 i;

  nd_liquid_panel(s, w->abs, NG_CONTROL_CORNER + 4);
  if (w->abs.h > 10) {
    nd_fill_rect(s, nd_rect(w->abs.x + 2, w->abs.y + 4, 2,
                            w->abs.h - 8), t->accent);
  }
  for (i = 0; i < w->u.menu.count; i++) {
    const char *label = w->u.menu.labels[i];
    UINT8 flags = w->u.menu.flags[i];
    INT32 rh = menu_row_h(w, i);

    if ((flags & NG_MENU_SEPARATOR) != 0u) {
      nd_fill_rect(s, nd_rect(w->abs.x + 8, yy + 4, w->abs.w - 16, 1),
                   t->win_border);
      yy += rh;
      continue;
    }
    if ((INT32)i == w->u.menu.hover &&
        (flags & NG_MENU_DISABLED) == 0u) {
      nd_round_rect(s, nd_rect(w->abs.x + 4, yy, w->abs.w - 8, rh - 2), 5,
                    t->ctrl_hover);
    }
    if ((flags & NG_MENU_CHECKED) != 0u) {
      nd_round_rect(s, nd_rect(w->abs.x + 8, yy + (rh - 6) / 2, 6, 6), 3,
                    t->accent);
    }
    if (label != 0 && label[0] != '\0') {
      nd_color_t fg = (flags & NG_MENU_DISABLED) != 0u ? t->text_dim
                    : (flags & NG_MENU_DANGER) != 0u ? nd_tokens()->danger
                                                     : t->text;
      INT32 lx = w->abs.x + ((flags & NG_MENU_CHECKED) != 0u ? 18 : 16);

      nd_text(s, lx, yy + 5, label, fg, 1);
    }
    yy += rh;
  }
}

static void draw_self(ng_widget_t *w) {
  switch (w->type) {
  case NG_DESKTOP:
    /* Photo wallpaper when one is decoded, Fluent Mica gradient otherwise.
     * Mica is painted first so a decoded image overrides it, giving both
     * a consistent three-layer look when there is no wallpaper package. */
    nd_mica_rect(g_ctx.surf, w->abs);
    nd_wallpaper_paint(g_ctx.surf, &w->abs, g_ctx.theme.desktop_top,
                      g_ctx.theme.desktop_bottom);
    break;
  case NG_WINDOW:
    draw_window(w);
    break;
  case NG_PANEL:
    if (w->u.panel.radius != 0u) {
      if (w->u.panel.frame != 0u) {
        /* Floating shell surfaces (dock, start, quick settings) are Liquid
         * Glass: the wallpaper behind them is defocused and tinted, and the
         * rim carries the light from above. The dock's opacity preference
         * picks how dense that tint is or swaps it for an opaque card. */
        if (w->u.panel.glass == 2u) {
          nd_round_rect(g_ctx.surf, w->abs, (INT32)w->u.panel.radius,
                        g_ctx.theme.win_bg);
          nd_round_rim(g_ctx.surf, w->abs, (INT32)w->u.panel.radius, 150, 54);
        } else if (w->u.panel.glass == 1u) {
          nd_liquid_panel_alpha(g_ctx.surf, w->abs,
                                (INT32)w->u.panel.radius,
                                (UINT8)(nd_theme_is_dark() ? 204 : 188));
        } else {
          nd_liquid_panel(g_ctx.surf, w->abs, (INT32)w->u.panel.radius);
        }
      } else {
        nd_round_rect(g_ctx.surf, w->abs, (INT32)w->u.panel.radius,
                      w->u.panel.color);
      }
    } else {
      nd_fill_rect(g_ctx.surf, w->abs, w->u.panel.color);
    }
    break;
  case NG_LABEL:
    draw_label(w);
    break;
  case NG_BUTTON:
    draw_button(w);
    break;
  case NG_CHECKBOX:
    draw_checkbox(w);
    break;
  case NG_TEXTBOX:
    draw_textbox(w);
    break;
  case NG_SLIDER:
    draw_slider(w);
    break;
  case NG_PROGRESS:
    draw_progress(w);
    break;
  case NG_LIST:
    draw_list(w);
    break;
  case NG_TREE:
    draw_tree(w);
    break;
  case NG_ICON:
    draw_icon(w);
    break;
  case NG_SWATCH:
    draw_swatch(w);
    break;
  case NG_CONTEXT_MENU:
    draw_menu(w);
    break;
  default:
    break;
  }
}

void ng_set_overlay(ng_widget_t *w, int on) {
  if (w == 0) {
    return;
  }
  if (on != 0) {
    w->flags |= NG_WF_OVERLAY;
  } else {
    w->flags &= ~NG_WF_OVERLAY;
  }
  ng_damage_widget(w);
}

void ng_set_paper_ink(ng_widget_t *w, int on) {
  if (w == 0) {
    return;
  }
  if (on != 0) {
    w->flags |= NG_WF_INK_PAPER;
  } else {
    w->flags &= ~NG_WF_INK_PAPER;
  }
  ng_damage_widget(w);
}

static void draw_widget(ng_widget_t *w) {
  ng_widget_t *c;

  if ((w->flags & NG_WF_VISIBLE) == 0u) {
    return;
  }
  if ((w->flags & NG_WF_OVERLAY) != 0u) {
    return; /* drawn by the overlay pass, above the client windows */
  }
  if (w->type != NG_DESKTOP &&
      !rect_hits(w->type == NG_WINDOW ? window_visual(w->abs) : w->abs,
                 g_ctx.surf->clip)) {
    return; /* outside the damage rectangle, children included */
  }
  draw_self(w);
  for (c = w->first; c != 0; c = c->next) {
    draw_widget(c);
  }
}

void ng_render(nd_rect_t clip) {
  nd_rect_t area;

  if (!g_ready) {
    return;
  }
  area = nd_rect_intersect(clip, nd_rect(0, 0, g_ctx.surf->w, g_ctx.surf->h));
  if (nd_rect_empty(area)) {
    return;
  }
  nd_surface_set_clip(g_ctx.surf, area);
  /* What the glass reads: the wallpaper, not the surface being painted. A
   * scanline repaint then reproduces exactly the full frame, which is the
   * property scripts/display-selftest.c pins down. */
  nd_liquid_set_backdrop(nd_wallpaper_backdrop());
  draw_widget(g_ctx.root);
  /* The IME popup is a layer of its own: drawn last, inside the damage
   * rectangle like everything else. */
  nd_ime_draw(g_ctx.surf);
  nd_surface_reset_clip(g_ctx.surf);
  g_ctx.frame++;
}

static void widget_shift_y(ng_widget_t *w, INT32 dy) {
  ng_widget_t *c;

  w->abs.y += dy;
  for (c = w->first; c != 0; c = c->next) {
    widget_shift_y(c, dy);
  }
}

/* A settling overlay slides up from below its final position. Hit testing
 * keeps using the final rectangle, so an early click still lands on the
 * control the user aimed at. */
static INT32 appear_dy(const ng_widget_t *w) {
  UINT32 e;

  if (w == 0 || w->appear_p >= 1000u) {
    return 0;
  }
  e = ng_ease_out_cubic((UINT32)w->appear_p);
  return (INT32)(((1000u - e) * (UINT32)NG_ANIM_APPEAR_OFFSET + 500u) / 1000u);
}

/* Draw one overlay subtree: same recursion as draw_widget, but only
 * widgets that are visible (the overlay flag is a property of the root of
 * the subtree). */
static void draw_widget_overlay(ng_widget_t *w) {
  ng_widget_t *c;
  INT32        dy;

  if ((w->flags & NG_WF_VISIBLE) == 0u) {
    return;
  }
  dy = appear_dy(w);
  if (dy != 0) {
    widget_shift_y(w, dy);
  }
  if (w->type != NG_DESKTOP &&
      !rect_hits(w->type == NG_WINDOW ? window_visual(w->abs) : w->abs,
                 g_ctx.surf->clip)) {
    if (dy != 0) {
      widget_shift_y(w, -dy);
    }
    return;
  }
  draw_self(w);
  for (c = w->first; c != 0; c = c->next) {
    draw_widget_overlay(c);
  }
  if (dy != 0) {
    widget_shift_y(w, -dy);
  }
}

/* Is (x,y) inside a visible overlay card? The window manager asks before
 * its own hit test, so an open start menu owns the pointer instead of the
 * window that happens to be under it. */
int ng_overlay_hit(INT32 x, INT32 y) {
  UINT32 i;

  if (!g_ready) {
    return 0;
  }
  for (i = 0; i < g_used; i++) {
    ng_widget_t *w = &g_pool[i];

    if ((w->flags & NG_WF_OVERLAY) == 0u ||
        (w->flags & NG_WF_VISIBLE) == 0u) {
      continue;
    }
    if (nd_rect_contains(w->abs, x, y)) {
      return 1;
    }
  }
  return 0;
}

/* Second pass: overlay widgets and the IME popup, after the windows. */
void ng_render_overlay(nd_rect_t clip) {
  nd_rect_t area;
  UINT32    i;

  if (!g_ready) {
    return;
  }
  area = nd_rect_intersect(clip, nd_rect(0, 0, g_ctx.surf->w, g_ctx.surf->h));
  if (nd_rect_empty(area)) {
    return;
  }
  nd_surface_set_clip(g_ctx.surf, area);
  for (i = 0; i < g_used; i++) {
    if ((g_pool[i].flags & NG_WF_OVERLAY) != 0u &&
        (g_pool[i].flags & NG_WF_VISIBLE) != 0u) {
      if (g_pool[i].parent == 0 || (g_pool[i].parent->flags & NG_WF_OVERLAY) == 0u) {
        draw_widget_overlay(&g_pool[i]);
      }
    }
  }
  nd_ime_draw(g_ctx.surf);
  nd_surface_reset_clip(g_ctx.surf);
}

void ng_render_all(void) {
  if (g_ready) {
    ng_render(nd_rect(0, 0, g_ctx.surf->w, g_ctx.surf->h));
  }
}

/* ---- events ----------------------------------------------------------- */

static void slider_set_from_x(ng_widget_t *w, INT32 x) {
  INT32 x0 = w->abs.x + 8;
  INT32 x1 = w->abs.x + w->abs.w - 8;
  INT32 span = x1 - x0;
  INT32 v;

  if (span <= 0) {
    return;
  }
  if (x < x0) {
    x = x0;
  }
  if (x > x1) {
    x = x1;
  }
  v = w->u.slider.min +
      (INT32)(((INT64)(x - x0) * (w->u.slider.max - w->u.slider.min)) / span);
  if (v != w->u.slider.value) {
    w->u.slider.value = v;
    ng_damage_widget(w);
    if (w->on_value != 0) {
      w->on_value(&g_ctx, w, v);
    }
  }
}

static void button_fire(ng_widget_t *w) {
  (void)ng_fire(w);
}

static void checkbox_toggle(ng_widget_t *w) {
  w->u.check.checked = (UINT8)(w->u.check.checked == 0u ? 1u : 0u);
  ng_damage_widget(w);
  button_fire(w);
}

/* Remove the bytes [from, to) and put the caret at `from`. */
static void edit_delete(ng_widget_t *w, UINT32 from, UINT32 to) {
  UINT32 i;

  if (to <= from || to > w->u.edit.len) {
    return;
  }
  for (i = from; i + (to - from) <= w->u.edit.len; i++) {
    w->u.edit.buf[i] = w->u.edit.buf[i + (to - from)];
  }
  w->u.edit.len -= (to - from);
  w->u.edit.cursor = from;
  ng_damage_widget(w);
}

static void textbox_key(ng_widget_t *w, UINT32 key) {
  switch (key) {
  case ND_KEY_LEFT:
    w->u.edit.cursor = edit_prev(w, w->u.edit.cursor);
    ng_damage_widget(w);
    return;
  case ND_KEY_RIGHT:
    w->u.edit.cursor = edit_skip(w, w->u.edit.cursor, 1);
    ng_damage_widget(w);
    return;
  case ND_KEY_HOME:
    w->u.edit.cursor = 0;
    ng_damage_widget(w);
    return;
  case ND_KEY_END:
    w->u.edit.cursor = w->u.edit.len;
    ng_damage_widget(w);
    return;
  case ND_KEY_BACK:
    edit_delete(w, edit_prev(w, w->u.edit.cursor), w->u.edit.cursor);
    return;
  case ND_KEY_DELETE:
    edit_delete(w, w->u.edit.cursor, edit_skip(w, w->u.edit.cursor, 1));
    return;
  case ND_KEY_ENTER:
    button_fire(w);
    return;
  default:
    break;
  }

  /* Any printable codepoint goes straight in. Control keys live above the
   * Unicode range, so the test does not need to enumerate them. */
  if (key >= 0x20u && key <= 0x10FFFFu) {
    (void)ng_edit_insert_cp(w, key);
  }
}


static void list_click(ng_widget_t *w, INT32 y) {
  INT32 row = w->u.list.top + (y - (w->abs.y + 1)) / NG_ROW_H;

  if (row < 0 || (UINT32)row >= w->u.list.count) {
    return;
  }
  if (row == w->u.list.sel) {
    return;
  }
  w->u.list.sel = row;
  ng_damage_widget(w);
  if (w->on_value != 0) {
    w->on_value(&g_ctx, w, row);
  }
}

static void list_scroll(ng_widget_t *w, INT32 delta) {
  INT32 rows = list_visible_rows(w);
  INT32 max_top = (INT32)w->u.list.count - rows;

  if (max_top < 0) {
    max_top = 0;
  }
  w->u.list.top += delta;
  if (w->u.list.top < 0) {
    w->u.list.top = 0;
  }
  if (w->u.list.top > max_top) {
    w->u.list.top = max_top;
  }
  ng_damage_widget(w);
}

static void tree_click(ng_widget_t *w, INT32 x, INT32 y) {
  INT32 row;
  INT32 idx;

  if (y < w->abs.y + 1) {
    return;
  }
  row = (y - (w->abs.y + 1)) / NG_ROW_H;
  idx = tree_row_node(w, row);
  if (idx < 0) {
    return;
  }
  {
    ng_tnode_t *n = &w->u.tree.nodes[idx];
    INT32 box_x = w->abs.x + 2 + 6 + (INT32)n->depth * 16;

    if (n->has_children != 0u && x >= box_x && x < box_x + 12) {
      n->expanded = (UINT8)(n->expanded == 0u ? 1u : 0u);
      ng_damage_widget(w);
      return;
    }
  }
  if (w->u.tree.sel != row) {
    w->u.tree.sel = row;
    ng_damage_widget(w);
    if (w->on_value != 0) {
      w->on_value(&g_ctx, w, row);
    }
  }
}

static void set_hover(ng_widget_t *w) {
  if (g_ctx.hover == w) {
    return;
  }
  if (g_ctx.hover != 0) {
    g_ctx.hover->state &= ~NG_ST_HOVER;
    ng_damage_widget(g_ctx.hover);
  }
  g_ctx.hover = w;
  if (w != 0) {
    w->state |= NG_ST_HOVER;
    ng_damage_widget(w);
  }
}

static void window_drag_to(ng_widget_t *win, INT32 x, INT32 y) {
  nd_rect_t old = win->abs;
  INT32 nx = x - g_ctx.drag_dx;
  INT32 ny = y - g_ctx.drag_dy;

  if (nx < -win->abs.w + 60) {
    nx = -win->abs.w + 60;
  }
  if (ny < 0) {
    ny = 0;
  }
  if (nx > g_ctx.surf->w - 60) {
    nx = g_ctx.surf->w - 60;
  }
  if (ny > g_ctx.surf->h - NG_TITLE_H) {
    ny = g_ctx.surf->h - NG_TITLE_H;
  }
  if (nx == old.x && ny == old.y) {
    return;
  }
  win->rect.x = nx;
  win->rect.y = ny;
  ng_layout();
  ng_damage(window_visual(old));
  ng_damage_widget(win);
}

/* Tab traversal in tree order. The list is rebuilt on every Tab rather
 * than maintained incrementally: a few dozen widgets make that free, and
 * it stays correct when widgets are shown or hidden. */
static ng_widget_t *g_order[NG_POOL_SIZE];
static UINT32      g_order_n;

static void collect_focusable(ng_widget_t *w) {
  ng_widget_t *c;

  if (w != g_ctx.root && (w->flags & NG_WF_VISIBLE) != 0u &&
      (w->flags & NG_WF_FOCUSABLE) != 0u) {
    if (g_order_n < NG_POOL_SIZE) {
      g_order[g_order_n++] = w;
    }
  }
  for (c = w->first; c != 0; c = c->next) {
    collect_focusable(c);
  }
}

static ng_widget_t *focus_step(ng_widget_t *cur, int forward) {
  UINT32 i;
  UINT32 start;
  UINT32 step;
  int    found = 0;

  g_order_n = 0;
  collect_focusable(g_ctx.root);
  if (g_order_n == 0u) {
    return 0;
  }
  start = 0;
  for (i = 0; i < g_order_n; i++) {
    if (g_order[i] == cur) {
      start = i;
      found = 1;
      break;
    }
  }
  step = forward ? 1u : (g_order_n - 1u);
  if (!found) {
    /* Nothing focused yet: the first Tab must land on the first widget,
     * not on the one after it. Choose the index whose successor is 0 (or
     * n-1 when going backwards). */
    start = forward ? (g_order_n - 1u) : 0u;
  }
  return g_order[(start + step) % g_order_n];
}

/* Keyboard routing starts from the stored focus rather than a pointer hit.
 * For textboxes the IME gets first refusal; only keys it leaves unconsumed
 * reach the editor's ordinary caret and deletion handling. */
static void key_dispatch(const nd_event_t *ev) {
  ng_widget_t *w = g_ctx.focus;

  if (ev->key == ND_KEY_TAB) {
    ng_focus_set(focus_step(w, (ev->mods & ND_MOD_SHIFT) == 0u));
    return;
  }
  if (w == 0) {
    return;
  }
  switch (w->type) {
  case NG_BUTTON:
  case NG_ICON:
  case NG_SWATCH:
    if (ev->key == ND_KEY_ENTER || ev->key == ' ') {
      w->state |= NG_ST_PRESSED;
      ng_damage_widget(w);
      button_fire(w);
      w->state &= ~NG_ST_PRESSED;
      ng_damage_widget(w);
    }
    break;
  case NG_CHECKBOX:
    if (ev->key == ' ') {
      checkbox_toggle(w);
    }
    break;
  case NG_TEXTBOX:
    /* A disabled box takes no keystrokes at all: it must not edit its text
     * behind a greyed-out control, and Enter on it must not run an action. */
    if ((w->flags & NG_WF_ENABLED) == 0u) {
      return;
    }
    /* Ctrl+Space toggles Chinese (pinyin) / Latin passthrough. The IME
     * hands a key back only when it is idle and the key is not a Latin
     * letter in Chinese mode, or when Latin mode is active. */
    if (ev->key == ' ' && (ev->mods & ND_MOD_CTRL) != 0u) {
      nd_ime_set_en(!nd_ime_en());
      ng_damage_widget(w);
      return;
    }
    if (!nd_ime_key(w, ev->key)) {
      textbox_key(w, ev->key);
    }
    break;
  case NG_SLIDER:
    if (ev->key == ND_KEY_LEFT) {
      w->u.slider.value--;
      if (w->u.slider.value < w->u.slider.min) {
        w->u.slider.value = w->u.slider.min;
      }
      ng_damage_widget(w);
      if (w->on_value != 0) {
        w->on_value(&g_ctx, w, w->u.slider.value);
      }
    } else if (ev->key == ND_KEY_RIGHT) {
      w->u.slider.value++;
      if (w->u.slider.value > w->u.slider.max) {
        w->u.slider.value = w->u.slider.max;
      }
      ng_damage_widget(w);
      if (w->on_value != 0) {
        w->on_value(&g_ctx, w, w->u.slider.value);
      }
    }
    break;
  case NG_LIST:
    if (ev->key == ND_KEY_UP || ev->key == ND_KEY_DOWN) {
      INT32 delta = (ev->key == ND_KEY_UP) ? -1 : 1;
      INT32 next = w->u.list.sel + delta;
      if (next < 0) {
        next = 0;
      }
      if ((UINT32)next >= w->u.list.count) {
        next = (INT32)w->u.list.count - 1;
      }
      if (next != w->u.list.sel) {
        w->u.list.sel = next;
        if (w->u.list.sel < w->u.list.top) {
          w->u.list.top = w->u.list.sel;
        } else if (w->u.list.sel >= w->u.list.top + list_visible_rows(w)) {
          w->u.list.top = w->u.list.sel - list_visible_rows(w) + 1;
        }
        ng_damage_widget(w);
        if (w->on_value != 0) {
          w->on_value(&g_ctx, w, next);
        }
      }
    }
    break;
  case NG_TREE:
    if (ev->key == ND_KEY_UP || ev->key == ND_KEY_DOWN) {
      INT32 next = w->u.tree.sel;
      if (next < 0) {
        next = w->u.tree.top;
      } else if (ev->key == ND_KEY_DOWN) {
        next = tree_next_visible(w, next);
      } else {
        INT32 i = 0;
        while (i < (INT32)w->u.tree.count && i < next) {
          i++;
        }
        next = (i > 0) ? i - 1 : 0;
      }
      if (next >= 0 && (UINT32)next < w->u.tree.count) {
        w->u.tree.sel = next;
        ng_damage_widget(w);
      }
    } else if (ev->key == ND_KEY_ENTER && w->u.tree.sel >= 0 &&
               (UINT32)w->u.tree.sel < w->u.tree.count) {
      ng_tnode_t *n = &w->u.tree.nodes[w->u.tree.sel];
      if (n->has_children != 0u) {
        n->expanded = (UINT8)(n->expanded == 0u ? 1u : 0u);
        ng_damage_widget(w);
      }
    }
    break;
  default:
    break;
  }
}

static void menu_fire(ng_widget_t *m, INT32 idx) {
  UINT8 f;

  if (m == 0 || idx < 0 || (UINT32)idx >= m->u.menu.count || m->on_value == 0) {
    return;
  }
  f = m->u.menu.flags[idx];
  if ((f & (NG_MENU_DISABLED | NG_MENU_SEPARATOR)) == 0u) {
    m->on_value(&g_ctx, m, m->u.menu.ids[idx]);
  }
}

/* Set while a left press started inside the open menu; a release only
 * selects an item when the matching press was there. */
static int g_menu_down;

/* Right-click routing for the shared menu. Returns 1 when the event was
 * consumed, so ordinary widgets never see a right press as a left one. */
static int menu_dispatch(const nd_event_t *ev) {
  ng_widget_t *m = g_ctx.menu;
  int visible;

  if (m == 0) {
    return 0;
  }
  visible = (m->flags & NG_WF_VISIBLE) != 0u;
  if (!visible) {
    if (ev->type == ND_EV_MOUSE_DOWN &&
        (ev->button & ND_BUTTON_RIGHT) != 0u && m->on_action != 0) {
      m->on_action(&g_ctx, m);
      return 1;
    }
    return 0;
  }
  if (ev->type == ND_EV_KEY) {
    /* Keys belong to the focused control, not to the menu. Swallowing them
     * made the whole shell untypable whenever a context menu was open. */
    return 0;
  }
  if (ev->type == ND_EV_MOUSE_MOVE) {
    INT32 idx = menu_index_at(m, ev->x, ev->y);

    if (idx != m->u.menu.hover) {
      ng_damage_widget(m);
      m->u.menu.hover = idx;
      ng_damage_widget(m);
    }
    if (idx < 0) {
      set_hover(0);
    }
    return 1;
  }
  if (ev->type == ND_EV_MOUSE_DOWN) {
    g_menu_down = 0;
    if ((ev->button & ND_BUTTON_RIGHT) != 0u) {
      INT32 idx = menu_index_at(m, ev->x, ev->y);

      ng_menu_close(m);
      if (idx >= 0) {
        menu_fire(m, idx);
      } else if (m->on_action != 0) {
        m->on_action(&g_ctx, m);
      }
      return 1;
    }
    if ((ev->button & ND_BUTTON_LEFT) != 0u) {
      if (nd_rect_contains(m->abs, ev->x, ev->y)) {
        INT32 idx = menu_index_at(m, ev->x, ev->y);

        g_menu_down = 1;
        if (idx != m->u.menu.hover) {
          ng_damage_widget(m);
          m->u.menu.hover = idx;
          ng_damage_widget(m);
        }
        return 1;
      }
      ng_menu_close(m);
      return 0;
    }
    return 1;
  }
  if (ev->type == ND_EV_MOUSE_UP) {
    if ((ev->button & ND_BUTTON_LEFT) != 0u &&
        nd_rect_contains(m->abs, ev->x, ev->y)) {
      INT32 idx = menu_index_at(m, ev->x, ev->y);

      /* A release only selects an item when the matching press started
       * inside the menu. Otherwise a press that closed one menu could
       * fire an item in the menu that reopened under the pointer. */
      if (g_menu_down != 0) {
        ng_menu_close(m);
        if (idx >= 0) {
          menu_fire(m, idx);
        }
      }
    }
    g_menu_down = 0;
    return 1;
  }
  return 1;
}

void ng_dispatch(const nd_event_t *ev) {
  if (!g_ready || ev == 0) {
    return;
  }
  g_ctx.mouse_x = ev->x;
  g_ctx.mouse_y = ev->y;

  switch (ev->type) {
  case ND_EV_MOUSE_MOVE:
    if (menu_dispatch(ev)) {
      return;
    }
    if (g_ctx.drag_win != 0) {
      window_drag_to(g_ctx.drag_win, ev->x, ev->y);
      return;
    }
    if (g_ctx.capture != 0 && g_ctx.capture->type == NG_SLIDER) {
      slider_set_from_x(g_ctx.capture, ev->x);
      return;
    }
    set_hover(hit_test(ev->x, ev->y));
    break;

  case ND_EV_MOUSE_DOWN: {
    ng_widget_t *w;

    if (menu_dispatch(ev)) {
      return;
    }
    if ((ev->button & ND_BUTTON_RIGHT) != 0u) {
      g_ctx.buttons |= ev->button;
      return;
    }
    /* Only the left button operates a widget. This used to fall straight
     * through into the left path, so the middle button pressed whatever sat
     * under the pointer - dock icon, launcher tile, checkbox, text box - and
     * the matching release fired it, with a middle click on a text box
     * moving its caret to the click point. Windows leaves the middle button
     * alone on a control, and the shell has nothing to do with it either. */
    if ((ev->button & ND_BUTTON_LEFT) == 0u) {
      g_ctx.buttons |= ev->button;
      return;
    }
    w = hit_test(ev->x, ev->y);
    /* A press that follows a lost release must not be judged against the
     * previous widget. The old capture was cleared on the release, so a
     * dropped release left the next click looking at a widget that was
     * never pressed - the "first click does nothing" symptom. */
    if (g_ctx.capture != 0) {
      ng_widget_t *stale = g_ctx.capture;

      stale->state &= ~NG_ST_PRESSED;
      g_ctx.capture = 0;
      ng_damage_widget(stale);
    }
    set_hover(w);

    g_ctx.buttons |= ev->button;
    if (w == 0) {
      ng_focus_set(0);
      break;
    }
    if (w->type == NG_WINDOW) {
      /* Same 46x32 cell ng_draw_caption paints: a 16x14 box inside it
       * made most of the close button start a drag instead. */
      nd_rect_t close_box =
          nd_rect(w->abs.x + w->abs.w - 46, w->abs.y, 46, 32);
      ng_raise(w);
      if (ev->y < w->abs.y + NG_TITLE_H) {
        if (w->u.window.closable != 0u &&
            nd_rect_contains(close_box, ev->x, ev->y)) {
          button_fire(w);
          break;
        }
        g_ctx.drag_win = w;
        g_ctx.drag_dx = ev->x - w->abs.x;
        g_ctx.drag_dy = ev->y - w->abs.y;
        w->state |= NG_ST_DRAG;
        ng_focus_set(0);
        break;
      }
      ng_focus_set(0);
      break;
    }
    ng_raise(w);
    if ((w->flags & NG_WF_FOCUSABLE) != 0u) {
      ng_focus_set(w);
    }
    switch (w->type) {
    case NG_BUTTON:
    case NG_ICON:
    case NG_SWATCH:
      w->state |= NG_ST_PRESSED;
      /* Capture the press: the release must be judged against the same
       * button even if the pointer drifts a pixel or two, which is what
       * a physical mouse always does. */
      g_ctx.capture = w;
      ng_damage_widget(w);
      break;
    case NG_CHECKBOX:
      w->state |= NG_ST_PRESSED;
      g_ctx.capture = w;
      ng_damage_widget(w);
      break;
    case NG_TEXTBOX:
      /* Caret placement by measured width, so a click between two Chinese
       * characters lands on the boundary between them. */
      {
        INT32  rel = ev->x - (w->abs.x + NG_PAD);
        UINT32 off = w->u.edit.scroll;
        INT32  acc = 0;

        if (rel <= 0) {
          off = w->u.edit.scroll;
        } else {
          while (off < w->u.edit.len) {
            const char *p = w->u.edit.buf + off;
            UINT32      cp = nd_utf8_next(&p);
            UINT32      nxt = (UINT32)(p - w->u.edit.buf);
            INT32       adv = (INT32)nd_char_adv(cp, NG_TEXT_SCALE);

            if (acc + adv / 2 > rel) {
              break;
            }
            acc += adv;
            off = nxt;
          }
        }
        w->u.edit.cursor = off;
        ng_damage_widget(w);
      }
      break;
    case NG_SLIDER:
      g_ctx.capture = w;
      slider_set_from_x(w, ev->x);
      break;
    case NG_LIST:
      list_click(w, ev->y);
      break;
    case NG_TREE:
      tree_click(w, ev->x, ev->y);
      break;
    default:
      break;
    }
    break;
  }

  case ND_EV_MOUSE_UP: {
    ng_widget_t *w;

    if (menu_dispatch(ev)) {
      return;
    }
    if ((ev->button & ND_BUTTON_LEFT) == 0u) {
      /* The right button opens the shell's context menu and the middle
       * button is inert: neither owns the press-capture the left path
       * clears, and a middle release must not fire the button a left press
       * left behind. */
      g_ctx.buttons &= (UINT8)~ev->button;
      return;
    }
    w = g_ctx.capture != 0 ? g_ctx.capture : hit_test(ev->x, ev->y);

    g_ctx.buttons &= (UINT8)~ev->button;
    if (g_ctx.drag_win != 0) {
      g_ctx.drag_win->state &= ~NG_ST_DRAG;
      ng_damage_widget(g_ctx.drag_win);
      g_ctx.drag_win = 0;
      break;
    }
    g_ctx.capture = 0;
    if (w == 0) {
      break;
    }
    if ((w->type == NG_BUTTON || w->type == NG_ICON ||
         w->type == NG_SWATCH) && (w->state & NG_ST_PRESSED) != 0u) {
      w->state &= ~NG_ST_PRESSED;
      ng_damage_widget(w);
      if (nd_rect_contains(w->abs, ev->x, ev->y)) {
        button_fire(w);
      }
    } else if (w->type == NG_CHECKBOX && (w->state & NG_ST_PRESSED) != 0u) {
      w->state &= ~NG_ST_PRESSED;
      if (nd_rect_contains(w->abs, ev->x, ev->y)) {
        checkbox_toggle(w);
      } else {
        ng_damage_widget(w);
      }
    }
    break;
  }

  case ND_EV_KEY:
    key_dispatch(ev);
    break;

  case ND_EV_WHEEL: {
    ng_widget_t *w = g_ctx.hover;
    if (w == 0) {
      w = hit_test(ev->x, ev->y);
    }
    if (w != 0 && w->type == NG_LIST && ev->dy != 0) {
      /* Wheel delta is positive away from the user (up), while list.top
       * moves down as it grows. A zero delta used to fall into the else
       * branch and scroll the list up by three rows. */
      list_scroll(w, -(INT32)ev->dy * 3);
    }
    break;
  }

  default:
    break;
  }
}
