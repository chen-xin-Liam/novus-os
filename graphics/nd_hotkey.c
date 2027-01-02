/**
 * Novus OS - global hotkey framework (state, conflict checks, text format).
 */

#include "uefi.h"
#include "nd_hotkey.h"

#define HK_MOD_MASK ((UINT8)(ND_MOD_SHIFT | ND_MOD_CTRL | ND_MOD_ALT))

static const nd_hotkey_binding_t k_defaults[ND_HOTKEY_ACTION_COUNT] = {
    { ' ',        ND_MOD_ALT,                1u, {0u, 0u} },
    { ND_KEY_F4,  ND_MOD_ALT,                1u, {0u, 0u} },
    { ND_KEY_TAB, ND_MOD_ALT,                1u, {0u, 0u} },
    { ND_KEY_TAB, (UINT8)(ND_MOD_ALT | ND_MOD_SHIFT), 1u, {0u, 0u} },
    { 'd',        (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1u, {0u, 0u} },
    { 'k',        (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1u, {0u, 0u} },
    { ' ',        ND_MOD_CTRL,               1u, {0u, 0u} },
};

static const char *const k_action_ids[ND_HOTKEY_ACTION_COUNT] = {
    "launcher", "close_window", "window_next", "window_prev",
    "show_desktop", "preview", "ime_toggle",
};

static nd_hotkey_binding_t g_bind[ND_HOTKEY_ACTION_COUNT] =
{
    { ' ',        ND_MOD_ALT,                1u, {0u, 0u} },
    { ND_KEY_F4,  ND_MOD_ALT,                1u, {0u, 0u} },
    { ND_KEY_TAB, ND_MOD_ALT,                1u, {0u, 0u} },
    { ND_KEY_TAB, (UINT8)(ND_MOD_ALT | ND_MOD_SHIFT), 1u, {0u, 0u} },
    { 'd',        (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1u, {0u, 0u} },
    { 'k',        (UINT8)(ND_MOD_CTRL | ND_MOD_ALT), 1u, {0u, 0u} },
    { ' ',        ND_MOD_CTRL,               1u, {0u, 0u} },
};

static UINT32 g_hk_version = 1u;
static int    g_hk_capture;
static int    g_hk_last_conflict = ND_HOTKEY_NO_CONFLICT;

static int hk_streq_ci(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    char ca = *a;
    char cb = *b;

    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return 0;
    a++;
    b++;
  }
  return (*a == '\0' && *b == '\0');
}

static int hk_streq(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return (*a == '\0' && *b == '\0');
}

static UINT32 hk_normalize_key(UINT32 key) {
  if (key >= 'A' && key <= 'Z') {
    return key + 32u;
  }
  return key;
}

static int hk_conflict_for(int action, UINT32 key, UINT8 mods);

static int hk_same(const nd_hotkey_binding_t *a,
                   const nd_hotkey_binding_t *b) {
  return a->key == b->key && a->mods == b->mods && a->enabled == b->enabled;
}

static int hk_action_from_id_n(const char *id, UINT32 n) {
  char tmp[24];
  int  i;

  if (n == 0u || n >= sizeof(tmp)) {
    return -1;
  }
  for (i = 0; i < (int)n; i++) {
    tmp[i] = id[i];
  }
  tmp[n] = '\0';
  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    if (hk_streq(tmp, k_action_ids[i])) {
      return i;
    }
  }
  return -1;
}

const char *nd_hotkey_action_id(int action) {
  if (action < 0 || action >= ND_HOTKEY_ACTION_COUNT) {
    return "";
  }
  return k_action_ids[action];
}

int nd_hotkey_action_from_id(const char *id) {
  int i;

  if (id == 0) {
    return -1;
  }
  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    if (hk_streq(id, k_action_ids[i])) {
      return i;
    }
  }
  return -1;
}

void nd_hotkey_reset_all(void) {
  int    i;
  int    changed = 0;

  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    if (!hk_same(&g_bind[i], &k_defaults[i])) {
      g_bind[i] = k_defaults[i];
      changed = 1;
    }
  }
  g_hk_capture = 0;
  g_hk_last_conflict = ND_HOTKEY_NO_CONFLICT;
  if (changed) {
    g_hk_version++;
  }
}

int nd_hotkey_reset_action(int action) {
  if (action < 0 || action >= ND_HOTKEY_ACTION_COUNT) {
    return ND_HOTKEY_EBADACTION;
  }
  g_hk_last_conflict = ND_HOTKEY_NO_CONFLICT;
  if (!hk_same(&g_bind[action], &k_defaults[action])) {
    int conflict = k_defaults[action].enabled != 0u
                       ? hk_conflict_for(action, k_defaults[action].key,
                                         k_defaults[action].mods)
                       : ND_HOTKEY_NO_CONFLICT;

    if (conflict != ND_HOTKEY_NO_CONFLICT) {
      g_hk_last_conflict = conflict;
      return ND_HOTKEY_ECONFLICT;
    }
    g_bind[action] = k_defaults[action];
    g_hk_version++;
  }
  return ND_HOTKEY_OK;
}

const nd_hotkey_binding_t *nd_hotkey_binding(int action) {
  if (action < 0 || action >= ND_HOTKEY_ACTION_COUNT) {
    return 0;
  }
  return &g_bind[action];
}

UINT32 nd_hotkey_version(void) { return g_hk_version; }

int nd_hotkey_last_conflict(void) { return g_hk_last_conflict; }

int nd_hotkey_validate(UINT32 key, UINT8 mods) {
  if ((mods & (UINT8)~HK_MOD_MASK) != 0u) {
    return 0;
  }
  if ((mods & (ND_MOD_CTRL | ND_MOD_ALT)) == 0u) {
    return 0;
  }
  if (key >= 0x20u && key <= 0x7Eu) {
    /* '+' is the chord separator, so it has no unambiguous text form. */
    return key == '+' ? 0 : 1;
  }
  if (key >= ND_KEY_ESC && key <= ND_KEY_PGDN) {
    return 1;
  }
  return 0;
}

static int hk_conflict_for(int action, UINT32 key, UINT8 mods) {
  int i;

  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    if (i == action || g_bind[i].enabled == 0u) {
      continue;
    }
    if (g_bind[i].key == key && g_bind[i].mods == mods) {
      return i;
    }
  }
  return ND_HOTKEY_NO_CONFLICT;
}

int nd_hotkey_set_binding(int action, UINT32 key, UINT8 mods, int enabled) {
  nd_hotkey_binding_t next;

  if (action < 0 || action >= ND_HOTKEY_ACTION_COUNT) {
    g_hk_last_conflict = ND_HOTKEY_NO_CONFLICT;
    return ND_HOTKEY_EBADACTION;
  }
  g_hk_last_conflict = ND_HOTKEY_NO_CONFLICT;
  key = hk_normalize_key(key);
  mods = (UINT8)(mods & HK_MOD_MASK);
  if (enabled != 0) {
    int conflict;

    if (!nd_hotkey_validate(key, mods)) {
      return ND_HOTKEY_EINVAL;
    }
    conflict = hk_conflict_for(action, key, mods);
    if (conflict != ND_HOTKEY_NO_CONFLICT) {
      g_hk_last_conflict = conflict;
      return ND_HOTKEY_ECONFLICT;
    }
  }
  next.key = key;
  next.mods = mods;
  next.enabled = (enabled != 0) ? 1u : 0u;
  next.pad[0] = 0u;
  next.pad[1] = 0u;
  if (!hk_same(&g_bind[action], &next)) {
    g_bind[action] = next;
    g_hk_version++;
  }
  return ND_HOTKEY_OK;
}

int nd_hotkey_match(const nd_event_t *ev) {
  int action;

  if (ev == 0 || ev->type != ND_EV_KEY || g_hk_capture != 0) {
    return -1;
  }
  for (action = 0; action < ND_HOTKEY_ACTION_COUNT; action++) {
    if (nd_hotkey_matches(action, ev)) {
      return action;
    }
  }
  return -1;
}

int nd_hotkey_matches(int action, const nd_event_t *ev) {
  const nd_hotkey_binding_t *b;
  UINT8 mods;

  if (ev == 0 || ev->type != ND_EV_KEY ||
      action < 0 || action >= ND_HOTKEY_ACTION_COUNT) {
    return 0;
  }
  b = &g_bind[action];
  if (b->enabled == 0u) {
    return 0;
  }
  mods = (UINT8)(ev->mods & HK_MOD_MASK);
  return hk_normalize_key(ev->key) == b->key && mods == b->mods;
}

int nd_hotkey_set_capture(int on) {
  g_hk_capture = (on != 0) ? 1 : 0;
  return g_hk_capture;
}

int nd_hotkey_capture(void) { return g_hk_capture; }

/* ---- text formatting -------------------------------------------------- */

typedef struct {
  char  *out;
  UINT32 cap;
  UINT32 n;
} hk_writer_t;

static void hk_w_ch(hk_writer_t *w, char c) {
  if (w->cap > 0u && w->n + 1u < w->cap) {
    w->out[w->n] = c;
  }
  w->n++;
  if (w->cap > 0u) {
    UINT32 end = (w->n < w->cap) ? w->n : (w->cap - 1u);
    w->out[end] = '\0';
  }
}

static void hk_w_str(hk_writer_t *w, const char *s) {
  while (*s != '\0') {
    hk_w_ch(w, *s++);
  }
}

const char *nd_hotkey_key_name(UINT32 key) {
  static const char *const names[ND_KEY_PGDN - ND_KEY_ESC + 1u] = {
      "Esc", "Up", "Down", "Left", "Right", "Delete", "Home", "End", "Tab",
      "Enter", "Backspace",
      "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11",
      "F12", "PgUp", "PgDn",
  };

  if (key >= ND_KEY_ESC && key <= ND_KEY_PGDN) {
    return names[key - ND_KEY_ESC];
  }
  if (key == ' ') return "Space";
  if (key == '+') return "Plus";
  return 0;
}

UINT32 nd_hotkey_format_chord(UINT32 key, UINT8 mods, char *out, UINT32 cap) {
  hk_writer_t w;
  const char *name;

  w.out = out;
  w.cap = cap;
  w.n = 0u;
  if (cap > 0u) {
    out[0] = '\0';
  }
  if (key == 0u) {
    return 0u;
  }
  if ((mods & ND_MOD_CTRL) != 0u) {
    hk_w_str(&w, "Ctrl+");
  }
  if ((mods & ND_MOD_ALT) != 0u) {
    hk_w_str(&w, "Alt+");
  }
  if ((mods & ND_MOD_SHIFT) != 0u) {
    hk_w_str(&w, "Shift+");
  }
  name = nd_hotkey_key_name(key);
  if (name != 0) {
    hk_w_str(&w, name);
  } else if (key >= 0x20u && key <= 0x7Eu) {
    char c = (char)key;

    if (c >= 'a' && c <= 'z') {
      c = (char)(c - 'a' + 'A');
    }
    hk_w_ch(&w, c);
  }
  if (out != 0 && cap > 0u) {
    return (w.n < cap) ? w.n : (cap - 1u);
  }
  return w.n;
}

UINT32 nd_hotkey_format(int action, char *out, UINT32 cap) {
  const nd_hotkey_binding_t *b;

  if (cap > 0u && out != 0) {
    out[0] = '\0';
  }
  if (action < 0 || action >= ND_HOTKEY_ACTION_COUNT) {
    return 0u;
  }
  b = &g_bind[action];
  if (b->enabled == 0u || b->key == 0u) {
    return 0u;
  }
  return nd_hotkey_format_chord(b->key, b->mods, out, cap);
}

/* ---- config parsing --------------------------------------------------- */

static int hk_name_to_key(const char *s, UINT32 n, UINT32 *out) {
  static const struct {
    const char *name;
    UINT32      key;
  } table[] = {
      { "space", ' ' },       { "esc", ND_KEY_ESC },
      { "up", ND_KEY_UP },    { "down", ND_KEY_DOWN },
      { "left", ND_KEY_LEFT }, { "right", ND_KEY_RIGHT },
      { "delete", ND_KEY_DELETE }, { "home", ND_KEY_HOME },
      { "end", ND_KEY_END },  { "tab", ND_KEY_TAB },
      { "enter", ND_KEY_ENTER }, { "backspace", ND_KEY_BACK },
      { "f1", ND_KEY_F1 },    { "f2", ND_KEY_F2 },
      { "f3", ND_KEY_F3 },    { "f4", ND_KEY_F4 },
      { "f5", ND_KEY_F5 },    { "f6", ND_KEY_F6 },
      { "f7", ND_KEY_F7 },    { "f8", ND_KEY_F8 },
      { "f9", ND_KEY_F9 },    { "f10", ND_KEY_F10 },
      { "f11", ND_KEY_F11 },  { "f12", ND_KEY_F12 },
      { "pgup", ND_KEY_PGUP }, { "pgdn", ND_KEY_PGDN },
  };
  char tmp[16];
  UINT32 i;

  if (n == 1u) {
    char c = s[0];

    if (c >= 0x20 && c <= 0x7E && c != '+') {
      *out = hk_normalize_key((UINT32)(UINT8)c);
      return 1;
    }
    return 0;
  }
  if (n == 0u || n >= sizeof(tmp)) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    tmp[i] = s[i];
  }
  tmp[n] = '\0';
  for (i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (hk_streq_ci(tmp, table[i].name)) {
      *out = table[i].key;
      return 1;
    }
  }
  return 0;
}

static int hk_parse_chord(const char *s, UINT32 len, UINT32 *key_out,
                          UINT8 *mods_out) {
  UINT32 i = 0u;
  UINT32 key = 0u;
  UINT8  mods = 0u;
  int    have_key = 0;

  while (i < len) {
    UINT32 start;
    UINT32 end;
    char   tok[24];
    UINT32 tn;
    UINT32 j;

    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    start = i;
    while (i < len && s[i] != '+') i++;
    end = i;
    while (end > start && (s[end - 1u] == ' ' || s[end - 1u] == '\t')) end--;
    tn = end - start;
    if (tn == 0u || tn >= sizeof(tok)) {
      return 0;
    }
    for (j = 0u; j < tn; j++) {
      tok[j] = s[start + j];
    }
    tok[tn] = '\0';
    if (hk_streq_ci(tok, "ctrl") || hk_streq_ci(tok, "control")) {
      mods = (UINT8)(mods | ND_MOD_CTRL);
    } else if (hk_streq_ci(tok, "alt")) {
      mods = (UINT8)(mods | ND_MOD_ALT);
    } else if (hk_streq_ci(tok, "shift")) {
      mods = (UINT8)(mods | ND_MOD_SHIFT);
    } else {
      if (have_key) {
        return 0;
      }
      if (!hk_name_to_key(tok, tn, &key)) {
        return 0;
      }
      have_key = 1;
    }
    if (i < len && s[i] == '+') {
      i++;
      if (i >= len) {
        return 0; /* trailing separator */
      }
    }
  }
  if (!have_key || !nd_hotkey_validate(key, mods)) {
    return 0;
  }
  *key_out = key;
  *mods_out = mods;
  return 1;
}

int nd_hotkey_parse_config(const char *text, UINT32 len) {
  UINT32 pos = 0u;
  int    applied = 0;

  if (text == 0) {
    return 0;
  }
  g_hk_last_conflict = ND_HOTKEY_NO_CONFLICT;
  while (pos < len) {
    char   line[160];
    UINT32 n = 0u;
    UINT32 start = 0u;
    UINT32 eq;
    UINT32 end;
    int    action;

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
    if (eq >= n) {
      continue;
    }
    end = eq;
    while (end > start && (line[end - 1u] == ' ' || line[end - 1u] == '\t')) {
      end--;
    }
    action = hk_action_from_id_n(line + start, end - start);
    if (action < 0) {
      continue;
    }
    eq++;
    while (eq < n && (line[eq] == ' ' || line[eq] == '\t')) eq++;
    if (hk_streq_ci(line + eq, "off")) {
      const nd_hotkey_binding_t *b = &g_bind[action];

      if (nd_hotkey_set_binding(action, b->key, b->mods, 0) == ND_HOTKEY_OK) {
        applied++;
      }
    } else {
      UINT32 key = 0u;
      UINT8  mods = 0u;

      if (!hk_parse_chord(line + eq, n - eq, &key, &mods)) {
        continue;
      }
      if (nd_hotkey_set_binding(action, key, mods, 1) == ND_HOTKEY_OK) {
        applied++;
      }
    }
  }
  return applied;
}

UINT32 nd_hotkey_serialize(char *out, UINT32 cap) {
  hk_writer_t w;
  int i;

  w.out = out;
  w.cap = cap;
  w.n = 0u;
  if (cap > 0u && out != 0) {
    out[0] = '\0';
  }
  hk_w_str(&w, "# Novus OS global hotkeys v1\n");
  for (i = 0; i < ND_HOTKEY_ACTION_COUNT; i++) {
    const nd_hotkey_binding_t *b = &g_bind[i];

    hk_w_str(&w, k_action_ids[i]);
    hk_w_ch(&w, '=');
    if (b->enabled == 0u) {
      hk_w_str(&w, "off");
    } else {
      char   chord[48];
      UINT32 n = nd_hotkey_format_chord(b->key, b->mods, chord, sizeof(chord));

      chord[n < sizeof(chord) ? n : (sizeof(chord) - 1u)] = '\0';
      hk_w_str(&w, chord);
    }
    hk_w_ch(&w, '\n');
  }
  if (cap > 0u && out != 0) {
    UINT32 end = (w.n < cap) ? w.n : (cap - 1u);

    out[end] = '\0';
    return end;
  }
  return w.n;
}
