/**
 * Novus OS - touch gesture recogniser and digitizer coordinate mapper.
 * See nd_touch.h for the gesture contract.
 */

#include "nd_touch.h"
#include "nd_input.h"

static nd_touch_config_t g_cfg = {
  500u, 14u, 56u, 24u, 28u, 24u,
  1u, 1u, 1u, 1u,
  ND_TOUCH_MODE_AUTO, 0u, 0u, 0u
};

static nd_touch_stats_t g_stats;

static INT32 t_abs(INT32 v) { return v < 0 ? -v : v; }

static INT32 t_clamp_i32(INT32 v, INT32 lo, INT32 hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

const nd_touch_config_t *nd_touch_config(void) { return &g_cfg; }

void nd_touch_config_defaults(nd_touch_config_t *cfg) {
  if (cfg == 0) {
    return;
  }
  cfg->long_press_ms = 500u;
  cfg->tap_slop = 14u;
  cfg->swipe_threshold = 56u;
  cfg->edge_width = 24u;
  cfg->scroll_step = 28u;
  cfg->pinch_step = 24u;
  cfg->enabled = 1u;
  cfg->two_finger_scroll = 1u;
  cfg->pinch_zoom = 1u;
  cfg->edge_swipe = 1u;
  cfg->mode = ND_TOUCH_MODE_AUTO;
  cfg->orientation = 0u;
  cfg->invert_x = 0u;
  cfg->invert_y = 0u;
}

int nd_touch_config_valid(const nd_touch_config_t *cfg) {
  if (cfg == 0) {
    return 0;
  }
  if (cfg->enabled > 1u || cfg->two_finger_scroll > 1u ||
      cfg->pinch_zoom > 1u || cfg->edge_swipe > 1u ||
      cfg->invert_x > 1u || cfg->invert_y > 1u) {
    return 0;
  }
  if (cfg->mode > ND_TOUCH_MODE_POINTER || cfg->orientation > 3u) {
    return 0;
  }
  if (cfg->long_press_ms < 200u || cfg->long_press_ms > 1500u) {
    return 0;
  }
  if (cfg->tap_slop < 4u || cfg->tap_slop > 48u) {
    return 0;
  }
  if (cfg->swipe_threshold < 16u || cfg->swipe_threshold > 240u) {
    return 0;
  }
  if (cfg->edge_width < 8u || cfg->edge_width > 96u) {
    return 0;
  }
  if (cfg->scroll_step < 8u || cfg->scroll_step > 96u) {
    return 0;
  }
  if (cfg->pinch_step < 8u || cfg->pinch_step > 96u) {
    return 0;
  }
  return 1;
}

static int t_cfg_equal(const nd_touch_config_t *a,
                       const nd_touch_config_t *b) {
  return a->long_press_ms == b->long_press_ms &&
         a->tap_slop == b->tap_slop &&
         a->swipe_threshold == b->swipe_threshold &&
         a->edge_width == b->edge_width &&
         a->scroll_step == b->scroll_step &&
         a->pinch_step == b->pinch_step &&
         a->enabled == b->enabled &&
         a->two_finger_scroll == b->two_finger_scroll &&
         a->pinch_zoom == b->pinch_zoom &&
         a->edge_swipe == b->edge_swipe &&
         a->mode == b->mode &&
         a->orientation == b->orientation &&
         a->invert_x == b->invert_x &&
         a->invert_y == b->invert_y;
}

int nd_touch_config_set(const nd_touch_config_t *cfg) {
  nd_touch_config_t next;
  int changed;

  if (cfg == 0) {
    return 0;
  }
  next = *cfg;
  next.enabled = next.enabled != 0u ? 1u : 0u;
  next.two_finger_scroll = next.two_finger_scroll != 0u ? 1u : 0u;
  next.pinch_zoom = next.pinch_zoom != 0u ? 1u : 0u;
  next.edge_swipe = next.edge_swipe != 0u ? 1u : 0u;
  next.invert_x = next.invert_x != 0u ? 1u : 0u;
  next.invert_y = next.invert_y != 0u ? 1u : 0u;
  if (next.mode > ND_TOUCH_MODE_POINTER) {
    next.mode = ND_TOUCH_MODE_AUTO;
  }
  next.orientation &= 3u;
  next.long_press_ms = (UINT16)t_clamp_i32((INT32)next.long_press_ms,
                                           200, 1500);
  next.tap_slop = (UINT16)t_clamp_i32((INT32)next.tap_slop, 4, 48);
  next.swipe_threshold = (UINT16)t_clamp_i32((INT32)next.swipe_threshold,
                                             16, 240);
  next.edge_width = (UINT16)t_clamp_i32((INT32)next.edge_width, 8, 96);
  next.scroll_step = (UINT16)t_clamp_i32((INT32)next.scroll_step, 8, 96);
  next.pinch_step = (UINT16)t_clamp_i32((INT32)next.pinch_step, 8, 96);
  changed = t_cfg_equal(&next, &g_cfg) ? 0 : 1;
  g_cfg = next;
  return changed;
}

void nd_touch_config_reset(void) {
  nd_touch_config_t d;

  nd_touch_config_defaults(&d);
  g_cfg = d;
}

const nd_touch_stats_t *nd_touch_stats(void) { return &g_stats; }

void nd_touch_stats_reset(void) {
  g_stats = (nd_touch_stats_t){0};
}

void nd_touch_note_kind(UINT8 kind) {
  if (kind == ND_TOUCH_KIND_SCREEN) {
    g_stats.screens++;
  } else if (kind == ND_TOUCH_KIND_PAD) {
    g_stats.pads++;
  }
}

int nd_touch_uses_gestures(UINT8 kind) {
  if (g_cfg.enabled == 0u || g_cfg.mode == ND_TOUCH_MODE_POINTER) {
    return 0;
  }
  if (g_cfg.mode == ND_TOUCH_MODE_FULL) {
    return kind == ND_TOUCH_KIND_SCREEN || kind == ND_TOUCH_KIND_PAD;
  }
  return kind == ND_TOUCH_KIND_SCREEN;
}

/* ---- coordinate mapping ------------------------------------------------ */

static INT32 t_norm(INT32 v, INT32 lo, INT32 hi) {
  INT64 span;
  INT64 offset;

  if (hi == lo) {
    return 0;
  }
  if (hi < lo) {
    INT32 t = lo;
    lo = hi;
    hi = t;
  }
  if (v < lo) {
    v = lo;
  }
  if (v > hi) {
    v = hi;
  }
  span = (INT64)hi - (INT64)lo;
  offset = (INT64)v - (INT64)lo;
  return (INT32)((offset * 65535) / span);
}

void nd_touch_map_point(INT32 raw_x, INT32 raw_y,
                        INT32 x_min, INT32 x_max,
                        INT32 y_min, INT32 y_max,
                        INT32 w, INT32 h,
                        INT32 *out_x, INT32 *out_y) {
  INT32 nx = t_norm(raw_x, x_min, x_max);
  INT32 ny = t_norm(raw_y, y_min, y_max);
  INT32 ox;
  INT32 oy;
  INT32 sx;
  INT32 sy;

  if (g_cfg.invert_x != 0u) {
    nx = 65535 - nx;
  }
  if (g_cfg.invert_y != 0u) {
    ny = 65535 - ny;
  }
  switch (g_cfg.orientation & 3u) {
  case 1u:
    ox = 65535 - ny;
    oy = nx;
    break;
  case 2u:
    ox = 65535 - nx;
    oy = 65535 - ny;
    break;
  case 3u:
    ox = ny;
    oy = 65535 - nx;
    break;
  default:
    ox = nx;
    oy = ny;
    break;
  }
  if (w <= 0 || h <= 0) {
    sx = 0;
    sy = 0;
  } else {
    sx = (INT32)(((INT64)ox * (INT64)(w - 1)) / 65535);
    sy = (INT32)(((INT64)oy * (INT64)(h - 1)) / 65535);
    sx = t_clamp_i32(sx, 0, w - 1);
    sy = t_clamp_i32(sy, 0, h - 1);
  }
  if (out_x != 0) {
    *out_x = sx;
  }
  if (out_y != 0) {
    *out_y = sy;
  }
}

/* ---- event output ------------------------------------------------------ */

static void touch_out(nd_touch_state_t *st, UINT8 kind, UINT8 button,
                      UINT8 mods, UINT8 down, INT32 x, INT32 y,
                      INT32 value, UINT32 key) {
  nd_touch_out_t ev;

  if (st->emit == 0) {
    return;
  }
  ev.kind = kind;
  ev.button = button;
  ev.mods = mods;
  ev.down = down;
  ev.x = x;
  ev.y = y;
  ev.value = value;
  ev.key = key;
  st->emit(st->user, &ev);
}

static void out_move(nd_touch_state_t *st, INT32 x, INT32 y) {
  touch_out(st, ND_TOUCH_OUT_MOVE, 0u, 0u, 0u, x, y, 0, 0u);
}

static void out_button(nd_touch_state_t *st, INT32 x, INT32 y, UINT8 button,
                       UINT8 down) {
  touch_out(st, ND_TOUCH_OUT_BUTTON, button, 0u, down, x, y, 0, 0u);
}

static void out_wheel(nd_touch_state_t *st, INT32 x, INT32 y, INT32 notches,
                      UINT8 mods) {
  if (notches == 0) {
    return;
  }
  touch_out(st, ND_TOUCH_OUT_WHEEL, 0u, mods, 0u, x, y, notches, 0u);
}

static void out_key(nd_touch_state_t *st, UINT32 key, UINT8 mods) {
  touch_out(st, ND_TOUCH_OUT_KEY, 0u, mods, 0u, st->last_x, st->last_y, 0,
            key);
}

static void touch_fire_tap(nd_touch_state_t *st, INT32 x, INT32 y) {
  out_move(st, x, y);
  out_button(st, x, y, ND_BUTTON_LEFT, 1u);
  out_button(st, x, y, ND_BUTTON_LEFT, 0u);
  g_stats.taps++;
}

static void touch_fire_long(nd_touch_state_t *st, INT32 x, INT32 y) {
  out_move(st, x, y);
  out_button(st, x, y, ND_BUTTON_RIGHT, 1u);
  out_button(st, x, y, ND_BUTTON_RIGHT, 0u);
  g_stats.long_presses++;
}

static void touch_begin_drag(nd_touch_state_t *st, INT32 x, INT32 y) {
  out_move(st, st->start_x, st->start_y);
  out_button(st, st->start_x, st->start_y, ND_BUTTON_LEFT, 1u);
  if (x != st->start_x || y != st->start_y) {
    out_move(st, x, y);
  }
  st->last_x = x;
  st->last_y = y;
  st->state = ND_TOUCH_ST_DRAG;
  g_stats.drags++;
}

static void touch_end_drag(nd_touch_state_t *st) {
  out_move(st, st->last_x, st->last_y);
  out_button(st, st->last_x, st->last_y, ND_BUTTON_LEFT, 0u);
  st->state = ND_TOUCH_ST_IDLE;
}

static void touch_edge_update(nd_touch_state_t *st, INT32 x) {
  INT32 dx = x - st->start_x;

  if (st->edge_fired != 0u) {
    return;
  }
  if (t_abs(dx) < (INT32)g_cfg.swipe_threshold) {
    return;
  }
  if (st->edge_dir == 1u) {
    out_key(st, ND_KEY_LEFT, ND_MOD_ALT);
    g_stats.edge_backs++;
  } else if (st->edge_dir == 2u) {
    out_key(st, ND_KEY_RIGHT, ND_MOD_ALT);
    g_stats.edge_forwards++;
  } else {
    return;
  }
  st->edge_fired = 1u;
  g_stats.swipes++;
}

/* ---- multi-touch ------------------------------------------------------- */

static void multi_begin(nd_touch_state_t *st, const nd_touch_contact_t *c,
                        UINT32 now_ms) {
  INT32 x1 = c[0].x;
  INT32 y1 = c[0].y;
  INT32 x2 = c[1].x;
  INT32 y2 = c[1].y;
  INT32 mx = (x1 + x2) / 2;
  INT32 my = (y1 + y2) / 2;

  if (st->state == ND_TOUCH_ST_DRAG) {
    touch_end_drag(st);
  }
  st->state = ND_TOUCH_ST_MULTI;
  st->m_have = 1u;
  st->m_tap_ok = 1u;
  st->m_scrolled = 0u;
  st->m_pinched = 0u;
  st->m_swiped = 0u;
  st->m_start_ms = now_ms;
  st->m_start_mx = mx;
  st->m_start_my = my;
  st->m_last_mx = mx;
  st->m_last_my = my;
  st->m_last_dist = t_abs(x1 - x2) + t_abs(y1 - y2);
  st->m_acc_x = 0;
  st->m_acc_y = 0;
  st->m_acc_d = 0;
  st->last_x = mx;
  st->last_y = my;
}

static void multi_update(nd_touch_state_t *st, const nd_touch_contact_t *c,
                         UINT32 now_ms) {
  INT32 x1 = c[0].x;
  INT32 y1 = c[0].y;
  INT32 x2 = c[1].x;
  INT32 y2 = c[1].y;
  INT32 mx = (x1 + x2) / 2;
  INT32 my = (y1 + y2) / 2;
  INT32 dist = t_abs(x1 - x2) + t_abs(y1 - y2);
  INT32 dmx = mx - st->m_last_mx;
  INT32 dmy = my - st->m_last_my;
  INT32 dd = dist - st->m_last_dist;
  INT32 total_dx = mx - st->m_start_mx;
  INT32 total_dy = my - st->m_start_my;

  if (!st->m_have) {
    multi_begin(st, c, now_ms);
    return;
  }
  if (t_abs(total_dx) > (INT32)g_cfg.tap_slop ||
      t_abs(total_dy) > (INT32)g_cfg.tap_slop) {
    st->m_tap_ok = 0u;
  }
  if ((UINT32)(now_ms - st->m_start_ms) >= (UINT32)g_cfg.long_press_ms) {
    st->m_tap_ok = 0u;
  }
  if (g_cfg.pinch_zoom != 0u && st->m_scrolled == 0u) {
    st->m_acc_d += dd;
    if (t_abs(st->m_acc_d) >= (INT32)g_cfg.pinch_step) {
      INT32 notches = st->m_acc_d / (INT32)g_cfg.pinch_step;

      if (notches != 0) {
        out_wheel(st, mx, my, notches, ND_MOD_CTRL);
        g_stats.pinch_notches += (UINT32)t_abs(notches);
        st->m_pinched = 1u;
        st->m_tap_ok = 0u;
        st->m_acc_d -= notches * (INT32)g_cfg.pinch_step;
      }
    }
  }
  if (g_cfg.two_finger_scroll != 0u && st->m_pinched == 0u) {
    st->m_acc_y += dmy;
    while (t_abs(st->m_acc_y) >= (INT32)g_cfg.scroll_step) {
      INT32 notches = st->m_acc_y / (INT32)g_cfg.scroll_step;

      if (notches == 0) {
        break;
      }
      out_wheel(st, mx, my, notches, 0u);
      g_stats.scroll_notches += (UINT32)t_abs(notches);
      if (st->m_scrolled == 0u) {
        st->m_scrolled = 1u;
        g_stats.swipes++;
      }
      st->m_tap_ok = 0u;
      st->m_acc_y -= notches * (INT32)g_cfg.scroll_step;
    }
    if (st->m_swiped == 0u &&
        t_abs(total_dx) >= (INT32)g_cfg.swipe_threshold &&
        t_abs(total_dx) > t_abs(total_dy) * 2) {
      if (total_dx > 0) {
        out_key(st, ND_KEY_LEFT, ND_MOD_ALT);
      } else {
        out_key(st, ND_KEY_RIGHT, ND_MOD_ALT);
      }
      st->m_swiped = 1u;
      st->m_tap_ok = 0u;
      g_stats.swipes++;
    }
  }
  /* Horizontal accumulation is kept so the state is ready if horizontal
   * scrolling is added to the input protocol later. */
  st->m_acc_x += dmx;
  st->m_last_mx = mx;
  st->m_last_my = my;
  st->m_last_dist = dist;
  st->last_x = mx;
  st->last_y = my;
}

/* ---- public state machine ---------------------------------------------- */

void nd_touch_state_init(nd_touch_state_t *st, nd_touch_emit_fn emit,
                         void *user) {
  if (st == 0) {
    return;
  }
  *st = (nd_touch_state_t){0};
  st->emit = emit;
  st->user = user;
}

void nd_touch_cancel(nd_touch_state_t *st) {
  if (st == 0) {
    return;
  }
  if (st->state == ND_TOUCH_ST_DRAG) {
    out_move(st, st->last_x, st->last_y);
    out_button(st, st->last_x, st->last_y, ND_BUTTON_LEFT, 0u);
  }
  st->state = ND_TOUCH_ST_IDLE;
  st->m_have = 0u;
  st->m_tap_ok = 0u;
  st->m_wait_tap = 0u;
}

void nd_touch_tick(nd_touch_state_t *st, UINT32 now_ms) {
  if (st == 0) {
    return;
  }
  if (st->state == ND_TOUCH_ST_PENDING &&
      (UINT32)(now_ms - st->start_ms) >= (UINT32)g_cfg.long_press_ms) {
    touch_fire_long(st, st->last_x, st->last_y);
    st->state = ND_TOUCH_ST_LONG;
  } else if (st->state == ND_TOUCH_ST_MULTI && st->m_tap_ok != 0u &&
             (UINT32)(now_ms - st->m_start_ms) >=
                 (UINT32)g_cfg.long_press_ms) {
    st->m_tap_ok = 0u;
  }
}

void nd_touch_frame(nd_touch_state_t *st, UINT32 now_ms,
                    const nd_touch_contact_t *contacts, int n,
                    UINT32 screen_w, UINT32 screen_h) {
  INT32 x = 0;
  INT32 y = 0;

  if (st == 0) {
    return;
  }
  if (n < 0) {
    n = 0;
  }
  if ((UINT32)n > ND_TOUCH_MAX_CONTACTS) {
    n = (int)ND_TOUCH_MAX_CONTACTS;
  }
  g_stats.frames++;
  g_stats.active_contacts = (UINT32)n;
  if ((UINT32)n > g_stats.max_contacts) {
    g_stats.max_contacts = (UINT32)n;
  }
  screen_w = screen_w == 0u ? 1u : screen_w;
  screen_h = screen_h == 0u ? 1u : screen_h;
  st->screen_w = screen_w;
  st->screen_h = screen_h;

  if (n == 0) {
    switch (st->state) {
    case ND_TOUCH_ST_PENDING:
      if ((UINT32)(now_ms - st->start_ms) >= (UINT32)g_cfg.long_press_ms) {
        touch_fire_long(st, st->last_x, st->last_y);
      } else {
        touch_fire_tap(st, st->last_x, st->last_y);
      }
      st->state = ND_TOUCH_ST_IDLE;
      break;
    case ND_TOUCH_ST_DRAG:
      touch_end_drag(st);
      break;
    case ND_TOUCH_ST_LONG:
    case ND_TOUCH_ST_EDGE:
      st->state = ND_TOUCH_ST_IDLE;
      break;
    case ND_TOUCH_ST_MULTI:
      if (st->m_tap_ok != 0u &&
          (UINT32)(now_ms - st->m_start_ms) <=
              (UINT32)g_cfg.long_press_ms) {
        out_move(st, st->m_last_mx, st->m_last_my);
        out_button(st, st->m_last_mx, st->m_last_my, ND_BUTTON_RIGHT, 1u);
        out_button(st, st->m_last_mx, st->m_last_my, ND_BUTTON_RIGHT, 0u);
        g_stats.two_finger_taps++;
      }
      st->state = ND_TOUCH_ST_IDLE;
      st->m_have = 0u;
      break;
    case ND_TOUCH_ST_WAIT_UP:
      if (st->m_wait_tap != 0u &&
          (UINT32)(now_ms - st->m_wait_ms) <= 160u) {
        out_button(st, st->m_wait_x, st->m_wait_y, ND_BUTTON_RIGHT, 1u);
        out_button(st, st->m_wait_x, st->m_wait_y, ND_BUTTON_RIGHT, 0u);
        g_stats.two_finger_taps++;
      }
      st->state = ND_TOUCH_ST_IDLE;
      st->m_have = 0u;
      st->m_wait_tap = 0u;
      break;
    default:
      st->state = ND_TOUCH_ST_IDLE;
      break;
    }
    return;
  }
  if (contacts == 0) {
    return;
  }

  /* Multi-finger input takes priority over a single-finger gesture from the
   * moment the second contact appears. */
  if (n >= 2) {
    if (st->state == ND_TOUCH_ST_MULTI) {
      multi_update(st, contacts, now_ms);
    } else {
      multi_begin(st, contacts, now_ms);
    }
    return;
  }

  /* Exactly one contact. */
  x = contacts[0].x;
  y = contacts[0].y;

  switch (st->state) {
  case ND_TOUCH_ST_IDLE:
    st->start_ms = now_ms;
    st->start_x = x;
    st->start_y = y;
    st->last_x = x;
    st->last_y = y;
    st->edge_dir = 0u;
    st->edge_fired = 0u;
    st->state = ND_TOUCH_ST_PENDING;
    break;
  case ND_TOUCH_ST_PENDING: {
    INT32 dx = x - st->start_x;
    INT32 dy = y - st->start_y;
    INT32 adx = t_abs(dx);
    INT32 ady = t_abs(dy);

    st->last_x = x;
    st->last_y = y;
    if (adx <= (INT32)g_cfg.tap_slop &&
        ady <= (INT32)g_cfg.tap_slop) {
      break;
    }
    if (g_cfg.edge_swipe != 0u && adx > ady &&
        adx >= (INT32)g_cfg.tap_slop) {
      int from_left = st->start_x <= (INT32)g_cfg.edge_width;
      int from_right = st->start_x >=
                       (INT32)st->screen_w - 1 - (INT32)g_cfg.edge_width;

      if ((from_left && dx > 0) || (from_right && dx < 0)) {
        st->edge_dir = from_left ? 1u : 2u;
        st->edge_fired = 0u;
        st->state = ND_TOUCH_ST_EDGE;
        touch_edge_update(st, x);
        break;
      }
    }
    touch_begin_drag(st, x, y);
    break;
  }
  case ND_TOUCH_ST_DRAG:
    if (x != st->last_x || y != st->last_y) {
      st->last_x = x;
      st->last_y = y;
      out_move(st, x, y);
    }
    break;
  case ND_TOUCH_ST_EDGE:
    st->last_x = x;
    st->last_y = y;
    touch_edge_update(st, x);
    break;
  case ND_TOUCH_ST_LONG:
    st->last_x = x;
    st->last_y = y;
    break;
  case ND_TOUCH_ST_MULTI:
    /* One finger lifted before its partner. Allow a two-finger tap whose
     * fingers did not lift in the same report, but never turn it into a
     * single-finger click. */
    st->m_wait_tap = st->m_tap_ok;
    st->m_wait_ms = now_ms;
    st->m_wait_x = st->m_last_mx;
    st->m_wait_y = st->m_last_my;
    st->state = ND_TOUCH_ST_WAIT_UP;
    break;
  case ND_TOUCH_ST_WAIT_UP:
    if (st->m_wait_tap != 0u &&
        (t_abs(x - st->m_wait_x) > (INT32)g_cfg.tap_slop ||
         t_abs(y - st->m_wait_y) > (INT32)g_cfg.tap_slop)) {
      st->m_wait_tap = 0u;
    }
    st->last_x = x;
    st->last_y = y;
    break;
  default:
    st->state = ND_TOUCH_ST_IDLE;
    break;
  }
}
