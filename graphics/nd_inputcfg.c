/**
 * Novus OS - mouse and keyboard input configuration (core implementation).
 */

#include "uefi.h"
#include "nd_inputcfg.h"

static nd_inputcfg_t g_cfg = {
    ND_INPUTCFG_SPEED_DEFAULT,
    ND_INPUTCFG_ACCEL_DEFAULT,
    ND_INPUTCFG_REPEAT_DEFAULT_MS,
    0u,
    1u,
};

static INT32 g_rem_x;
static INT32 g_rem_y;

const nd_inputcfg_t *nd_inputcfg_get(void) { return &g_cfg; }

UINT32 nd_inputcfg_version(void) { return g_cfg.version; }

void nd_inputcfg_move_clear(void) {
  g_rem_x = 0;
  g_rem_y = 0;
}

static int ic_changed(const nd_inputcfg_t *next) {
  return next->speed != g_cfg.speed || next->accel != g_cfg.accel ||
         next->repeat_delay_ms != g_cfg.repeat_delay_ms ||
         next->swap_buttons != g_cfg.swap_buttons;
}

static void ic_commit(const nd_inputcfg_t *next) {
  if (ic_changed(next)) {
    g_cfg.speed = next->speed;
    g_cfg.accel = next->accel;
    g_cfg.repeat_delay_ms = next->repeat_delay_ms;
    g_cfg.swap_buttons = next->swap_buttons;
    g_cfg.version++;
  }
  nd_inputcfg_move_clear();
}

void nd_inputcfg_reset(void) {
  nd_inputcfg_t next;

  next.speed = ND_INPUTCFG_SPEED_DEFAULT;
  next.accel = ND_INPUTCFG_ACCEL_DEFAULT;
  next.repeat_delay_ms = ND_INPUTCFG_REPEAT_DEFAULT_MS;
  next.swap_buttons = 0u;
  next.version = g_cfg.version;
  ic_commit(&next);
}

int nd_inputcfg_set_speed(UINT32 percent) {
  nd_inputcfg_t next;

  if (percent < ND_INPUTCFG_SPEED_MIN || percent > ND_INPUTCFG_SPEED_MAX) {
    return ND_INPUTCFG_EINVAL;
  }
  next = g_cfg;
  next.speed = percent;
  ic_commit(&next);
  return ND_INPUTCFG_OK;
}

int nd_inputcfg_set_accel(UINT32 percent) {
  nd_inputcfg_t next;

  if (percent > ND_INPUTCFG_ACCEL_MAX) {
    return ND_INPUTCFG_EINVAL;
  }
  next = g_cfg;
  next.accel = percent;
  ic_commit(&next);
  return ND_INPUTCFG_OK;
}

int nd_inputcfg_set_repeat_delay(UINT32 ms) {
  nd_inputcfg_t next;

  if (ms < ND_INPUTCFG_REPEAT_MIN_MS || ms > ND_INPUTCFG_REPEAT_MAX_MS) {
    return ND_INPUTCFG_EINVAL;
  }
  next = g_cfg;
  next.repeat_delay_ms = ms;
  ic_commit(&next);
  return ND_INPUTCFG_OK;
}

int nd_inputcfg_set_swap_buttons(int on) {
  nd_inputcfg_t next;

  next = g_cfg;
  next.swap_buttons = (on != 0) ? 1u : 0u;
  ic_commit(&next);
  return ND_INPUTCFG_OK;
}

int nd_inputcfg_set(UINT32 id, UINT32 value) {
  switch (id) {
  case ND_INPUTCFG_ID_SPEED:
    return nd_inputcfg_set_speed(value);
  case ND_INPUTCFG_ID_ACCEL:
    return nd_inputcfg_set_accel(value);
  case ND_INPUTCFG_ID_REPEAT_DELAY:
    return nd_inputcfg_set_repeat_delay(value);
  case ND_INPUTCFG_ID_SWAP_BUTTONS:
    if (value > 1u) {
      return ND_INPUTCFG_EINVAL;
    }
    return nd_inputcfg_set_swap_buttons(value != 0u ? 1 : 0);
  default:
    return ND_INPUTCFG_EINVAL;
  }
}

UINT32 nd_inputcfg_repeat_ticks(void) {
  return (g_cfg.repeat_delay_ms + 9u) / 10u;
}

UINT32 nd_inputcfg_repeat_interval_ticks(void) {
  return (ND_INPUTCFG_REPEAT_INTERVAL_MS + 9u) / 10u;
}

UINT8 nd_inputcfg_map_buttons(UINT8 buttons) {
  if (g_cfg.swap_buttons == 0u) {
    return buttons;
  }
  return (UINT8)((buttons & (UINT8)~0x03u) |
                 ((buttons & 0x01u) << 1) |
                 ((buttons & 0x02u) >> 1));
}

static UINT32 ic_abs32(INT32 v) {
  if (v < 0) {
    return (UINT32)(-(v + 1)) + 1u;
  }
  return (UINT32)v;
}

static INT32 ic_scale_axis(INT32 delta, UINT32 eff, INT32 *rem) {
  INT64 total = (INT64)delta * (INT64)eff + (INT64)*rem;
  INT64 q = total / 100;
  INT64 r = total % 100;

  *rem = (INT32)r;
  if (q > 32767) {
    q = 32767;
  } else if (q < -32767) {
    q = -32767;
  }
  return (INT32)q;
}

void nd_inputcfg_move(INT32 dx, INT32 dy, INT32 *out_dx, INT32 *out_dy) {
  UINT32 eff = g_cfg.speed;
  UINT32 mag;

  if (g_cfg.accel > 0u && (dx != 0 || dy != 0)) {
    mag = ic_abs32(dx) + ic_abs32(dy);
    if (mag > 32u) {
      mag = 32u;
    }
    /* At accel=100% a movement of 32 px or more doubles the pointer step;
     * smaller movements get a proportionally smaller boost. */
    eff += (g_cfg.speed * g_cfg.accel * mag) / (100u * 32u);
  }
  if (out_dx != 0) {
    *out_dx = ic_scale_axis(dx, eff, &g_rem_x);
  }
  if (out_dy != 0) {
    *out_dy = ic_scale_axis(dy, eff, &g_rem_y);
  }
}

/* ---- text config ------------------------------------------------------ */

typedef struct {
  char  *out;
  UINT32 cap;
  UINT32 n;
} ic_writer_t;

static void ic_w_ch(ic_writer_t *w, char c) {
  if (w->cap > 0u && w->n + 1u < w->cap) {
    w->out[w->n] = c;
  }
  w->n++;
  if (w->cap > 0u) {
    UINT32 end = (w->n < w->cap) ? w->n : (w->cap - 1u);

    w->out[end] = '\0';
  }
}

static void ic_w_str(ic_writer_t *w, const char *s) {
  while (*s != '\0') {
    ic_w_ch(w, *s++);
  }
}

static void ic_w_uint(ic_writer_t *w, UINT32 v) {
  char   tmp[12];
  UINT32 n = 0u;

  do {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u && n < sizeof(tmp));
  while (n > 0u) {
    ic_w_ch(w, tmp[--n]);
  }
}

UINT32 nd_inputcfg_serialize(char *out, UINT32 cap) {
  ic_writer_t w;

  w.out = out;
  w.cap = cap;
  w.n = 0u;
  if (out == 0 || cap == 0u) {
    return 0u;
  }
  out[0] = '\0';
  ic_w_str(&w, "# Novus OS input settings v1\n");
  ic_w_str(&w, "speed=");
  ic_w_uint(&w, g_cfg.speed);
  ic_w_ch(&w, '\n');
  ic_w_str(&w, "accel=");
  ic_w_uint(&w, g_cfg.accel);
  ic_w_ch(&w, '\n');
  ic_w_str(&w, "repeat_delay_ms=");
  ic_w_uint(&w, g_cfg.repeat_delay_ms);
  ic_w_ch(&w, '\n');
  ic_w_str(&w, "swap_buttons=");
  ic_w_uint(&w, g_cfg.swap_buttons);
  ic_w_ch(&w, '\n');
  if (w.n < cap) {
    return w.n;
  }
  return cap - 1u;
}

static int ic_char_eq_ci(char a, char b) {
  if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
  if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
  return a == b;
}

static int ic_name_eq(const char *s, UINT32 n, const char *lit) {
  UINT32 i = 0u;

  while (i < n && lit[i] != '\0') {
    if (!ic_char_eq_ci(s[i], lit[i])) return 0;
    i++;
  }
  return i == n && lit[i] == '\0';
}

static int ic_parse_u32(const char *s, UINT32 n, UINT32 *out) {
  UINT32 i;
  UINT32 v = 0u;

  if (n == 0u) return 0;
  for (i = 0u; i < n; i++) {
    UINT32 d;

    if (s[i] < '0' || s[i] > '9') return 0;
    d = (UINT32)(s[i] - '0');
    if (v > (0xFFFFFFFFu - d) / 10u) return 0;
    v = v * 10u + d;
  }
  *out = v;
  return 1;
}

int nd_inputcfg_parse_config(const char *text, UINT32 len) {
  UINT32 pos = 0u;
  int    applied = 0;

  if (text == 0) return 0;
  while (pos < len) {
    char   line[128];
    UINT32 n = 0u;
    UINT32 start = 0u;
    UINT32 eq;
    UINT32 end;
    UINT32 v;
    int    ok = 0;

    while (pos < len && text[pos] != '\n') {
      if (text[pos] == '\0') {
        return applied;
      }
      if (n + 1u < sizeof(line)) {
        line[n++] = text[pos];
      }
      pos++;
    }
    if (pos < len && text[pos] == '\n') {
      pos++;
    }
    line[n] = '\0';
    while (n > 0u && (line[n - 1u] == '\r' || line[n - 1u] == ' ' ||
                      line[n - 1u] == '\t')) {
      line[--n] = '\0';
    }
    while (start < n && (line[start] == ' ' || line[start] == '\t')) {
      start++;
    }
    if (start >= n || line[start] == '#') {
      continue;
    }
    eq = start;
    while (eq < n && line[eq] != '=') eq++;
    if (eq >= n) continue;
    end = eq;
    while (end > start && (line[end - 1u] == ' ' || line[end - 1u] == '\t')) {
      end--;
    }
    /* end is the key length; the value starts after the '='. */
    eq++;
    while (eq < n && (line[eq] == ' ' || line[eq] == '\t')) {
      eq++;
    }
    if (!ic_parse_u32(line + eq, n - eq, &v)) {
      continue;
    }
    if (ic_name_eq(line + start, end - start, "speed")) {
      ok = nd_inputcfg_set(ND_INPUTCFG_ID_SPEED, v) == ND_INPUTCFG_OK;
    } else if (ic_name_eq(line + start, end - start, "accel")) {
      ok = nd_inputcfg_set(ND_INPUTCFG_ID_ACCEL, v) == ND_INPUTCFG_OK;
    } else if (ic_name_eq(line + start, end - start, "repeat_delay_ms") ||
               ic_name_eq(line + start, end - start, "repeat_delay")) {
      ok = nd_inputcfg_set(ND_INPUTCFG_ID_REPEAT_DELAY, v) == ND_INPUTCFG_OK;
    } else if (ic_name_eq(line + start, end - start, "swap_buttons")) {
      ok = nd_inputcfg_set(ND_INPUTCFG_ID_SWAP_BUTTONS, v) == ND_INPUTCFG_OK;
    }
    if (ok) {
      applied++;
    }
  }
  return applied;
}
