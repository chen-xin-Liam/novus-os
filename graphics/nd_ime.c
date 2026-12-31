/**
 * Novus OS - pinyin input method (M9).
 *
 * Compose -> look up -> commit. The dictionary is a sorted syllable table
 * plus a common-word phrase table (both generated). Single-syllable input
 * lists its characters; multi-syllable input tries an exact phrase match
 * ("nihao" -> 你好) and falls back to combining the top character of each
 * syllable with the last syllable's candidates. Results longer than six are
 * paged, and a selected word is committed as 1..ND_IME_MAX_COMMIT codepoints.
 */

#include "kernel.h"
#include "nd_internal.h"
#include "nd_ime.h"
#include "nvgui.h"

#if CONFIG_NOVUS_GUI

#define POPUP_SPREAD 8
#define POPUP_W      376
#define POPUP_H      52
#define POPUP_SLOT   60

typedef struct {
  UINT8  len;
  UINT32 cp[ND_IME_MAX_COMMIT];
} nd_ime_cand_t;

typedef struct {
  int           active;
  char          py[ND_IME_MAX_PY + 1];
  nd_ime_cand_t cand[ND_IME_MAX_CANDS];
  UINT8         n;    /* candidates found */
  UINT8         sel;  /* highlighted one, 0..n-1 across all pages */
  nd_rect_t     box;  /* where the popup was drawn last */
  int           drawn;
} nd_ime_t;

static nd_ime_t g_ime;
static int      g_en; /* 0 = Chinese (pinyin), 1 = Latin passthrough */

static UINT32 str_len(const char *s) {
  UINT32 n = 0;

  while (s[n] != '\0') {
    n++;
  }
  return n;
}

static int str_equal(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == *b;
}

static int str_less(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return (UINT8)*a < (UINT8)*b;
}

/* Exact syllable match for a length-delimited substring of the composing
 * buffer. Returns the syllable index or -1. */
static int lookup_syllable_n(const char *py, UINT32 len) {
  UINT32 lo = 0;
  UINT32 hi = g_ime_count;

  while (lo < hi) {
    UINT32      mid = (lo + hi) / 2u;
    const char *s = g_ime_pool + g_ime_off[mid];
    UINT32      i;
    int         cmp = 0;

    for (i = 0; i < len; i++) {
      if (s[i] == '\0') {
        cmp = -1;
        break;
      }
      if ((UINT8)s[i] != (UINT8)py[i]) {
        cmp = ((UINT8)s[i] < (UINT8)py[i]) ? -1 : 1;
        break;
      }
    }
    if (cmp == 0 && s[len] != '\0') {
      cmp = 1; /* the syllable continues after the requested length */
    }
    if (cmp == 0) {
      return (int)mid;
    }
    if (cmp < 0) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  return -1;
}

/* True when at least one syllable starts with the length-delimited prefix. */
static int syllable_prefix_n(const char *py, UINT32 len) {
  UINT32 lo = 0;
  UINT32 hi = g_ime_count;

  while (lo < hi) {
    UINT32      mid = (lo + hi) / 2u;
    const char *s = g_ime_pool + g_ime_off[mid];
    UINT32      i;
    int         cmp = 0;

    for (i = 0; i < len; i++) {
      if (s[i] == '\0') {
        cmp = -1; /* syllable shorter than the prefix */
        break;
      }
      if ((UINT8)s[i] != (UINT8)py[i]) {
        cmp = ((UINT8)s[i] < (UINT8)py[i]) ? -1 : 1;
        break;
      }
    }
    if (cmp == 0) {
      return 1; /* this syllable starts with the prefix (or is equal) */
    }
    if (cmp < 0) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  return 0;
}

/* A composing buffer is valid when it can be split into zero or more complete
 * syllables followed by a prefix of one syllable (including empty). This is
 * what lets "nihao" stay open after "ni" while "nihx" is refused. */
static int input_prefix_valid(const char *py) {
  UINT32 len = str_len(py);
  UINT8  reach[ND_IME_MAX_PY + 1];
  UINT32 i;
  UINT32 l;

  if (len > ND_IME_MAX_PY) {
    return 0;
  }
  memset(reach, 0, sizeof(reach));
  reach[0] = 1u;
  for (i = 0; i <= len; i++) {
    if (!reach[i]) {
      continue;
    }
    if (syllable_prefix_n(py + i, len - i)) {
      return 1;
    }
    for (l = 1u; l <= 6u && i + l <= len; l++) {
      if (lookup_syllable_n(py + i, l) >= 0) {
        reach[i + l] = 1u;
      }
    }
  }
  return 0;
}

/* Split a finished pinyin string into complete syllables, preferring the
 * fewest syllables. Returns the number of syllables (0 when it cannot be
 * segmented). `syl` receives syllable table indices. */
static UINT32 segment_pinyin(const char *py, UINT16 *syl) {
  UINT32 len = str_len(py);
  UINT8  best[ND_IME_MAX_PY + 1];
  UINT8  prev[ND_IME_MAX_PY + 1];
  UINT16 prevsyl[ND_IME_MAX_PY + 1];
  UINT16 tmp[ND_IME_MAX_PY + 1];
  UINT32 i;
  UINT32 n = 0;
  UINT32 pos;

  if (len == 0u || len > ND_IME_MAX_PY) {
    return 0u;
  }
  for (i = 0; i <= len; i++) {
    best[i] = 0xFFu;
    prev[i] = 0u;
    prevsyl[i] = 0u;
  }
  best[0] = 0u;
  for (i = 0; i < len; i++) {
    UINT32 l;

    if (best[i] == 0xFFu) {
      continue;
    }
    for (l = 1u; l <= 6u && i + l <= len; l++) {
      int idx = lookup_syllable_n(py + i, l);

      if (idx >= 0 && (UINT32)best[i] + 1u < (UINT32)best[i + l]) {
        best[i + l] = (UINT8)(best[i] + 1u);
        prev[i + l] = (UINT8)i;
        prevsyl[i + l] = (UINT16)idx;
      }
    }
  }
  if (best[len] == 0xFFu) {
    return 0u;
  }
  pos = len;
  while (pos > 0u && n < sizeof(tmp)) {
    tmp[n++] = prevsyl[pos];
    pos = prev[pos];
  }
  for (i = 0; i < n; i++) {
    syl[i] = tmp[n - 1u - i];
  }
  return n;
}

/* Append one candidate at the end if the same codepoint sequence is not
 * already present and there is room. */
static void add_cand(nd_ime_cand_t *list, UINT8 *n, const UINT32 *cp,
                     UINT32 len) {
  UINT32 i;
  UINT32 j;

  if (len == 0u || len > ND_IME_MAX_COMMIT || *n >= ND_IME_MAX_CANDS) {
    return;
  }
  for (i = 0; i < *n; i++) {
    if (list[i].len != len) {
      continue;
    }
    for (j = 0; j < len; j++) {
      if (list[i].cp[j] != cp[j]) {
        break;
      }
    }
    if (j == len) {
      return; /* duplicate */
    }
  }
  list[*n].len = (UINT8)len;
  for (j = 0; j < len; j++) {
    list[*n].cp[j] = cp[j];
  }
  (*n)++;
}

/* Exact multi-syllable word lookup in the generated phrase table. Results
 * stay in table order, which the generator keeps frequency-ordered. */
static void add_phrases(const char *py, nd_ime_cand_t *list, UINT8 *n) {
  UINT32 lo = 0;
  UINT32 hi = g_ime_phrase_count;
  UINT32 i;

  while (lo < hi) {
    UINT32      mid = (lo + hi) / 2u;
    const char *s = g_ime_phrase_pool + g_ime_phrase_off[mid];

    if (str_less(s, py)) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  for (i = lo; i < g_ime_phrase_count; i++) {
    const char *s = g_ime_phrase_pool + g_ime_phrase_off[i];

    if (!str_equal(s, py)) {
      break;
    }
    add_cand(list, n, g_ime_phrase_cand + g_ime_phrase_start[i],
             g_ime_phrase_len[i]);
  }
}

/* Fill the candidate list for the current composing buffer: words first,
 * then the single syllable's characters, then a deterministic fallback for
 * multi-syllable input that is not in the phrase table. */
static void refresh(void) {
  UINT8 n = 0;
  UINT16 syl[ND_IME_MAX_PY + 1];
  UINT32 len = str_len(g_ime.py);
  int idx;
  UINT32 parts;
  UINT32 i;

  if (len == 0u) {
    g_ime.active = 0;
    g_ime.n = 0;
    g_ime.sel = 0;
    return;
  }
  add_phrases(g_ime.py, g_ime.cand, &n);

  idx = lookup_syllable_n(g_ime.py, len);
  if (idx >= 0) {
    UINT32 cnt = g_ime_len[idx];

    if (cnt > ND_IME_CANDS) {
      cnt = ND_IME_CANDS;
    }
    for (i = 0; i < cnt; i++) {
      UINT32 cp = g_ime_cand[g_ime_start[idx] + i];

      add_cand(g_ime.cand, &n, &cp, 1u);
    }
  }

  parts = segment_pinyin(g_ime.py, syl);
  if (parts >= 2u && parts <= ND_IME_MAX_COMMIT) {
    UINT32 prefix[ND_IME_MAX_COMMIT];
    UINT32 last = parts - 1u;

    for (i = 0; i < last; i++) {
      UINT32 sidx = syl[i];

      prefix[i] = (g_ime_len[sidx] != 0u) ? g_ime_cand[g_ime_start[sidx]] : 0u;
    }
    idx = syl[last];
    if (idx >= 0) {
      UINT32 cnt = g_ime_len[idx];

      if (cnt > ND_IME_CANDS) {
        cnt = ND_IME_CANDS;
      }
      for (i = 0; i < cnt; i++) {
        prefix[last] = g_ime_cand[g_ime_start[idx] + i];
        add_cand(g_ime.cand, &n, prefix, parts);
      }
    }
  }

  g_ime.n = n;
  g_ime.sel = 0;
}

/* Where nd_ime_draw() would put the popup for the current caret, in screen
 * coordinates. The geometry has to match draw_popup() exactly, or the repaint
 * rectangle and the painted popup drift apart. */
static void clamp_popup(nd_surface_t *s, INT32 *bx, INT32 *by);

/* draw_popup() also paints a drop shadow that spreads outside the box, so the
 * rectangle to repaint is the box grown by that spread on every side; damaging
 * the box alone would leave a ring of shadow behind once the popup goes away. */
static nd_rect_t popup_visual(INT32 bx, INT32 by) {
  return nd_rect(bx - POPUP_SPREAD, by - POPUP_SPREAD,
                 POPUP_W + POPUP_SPREAD * 2, POPUP_H + POPUP_SPREAD * 2);
}

static nd_rect_t popup_target(void) {
  ng_ctx_t   *ctx = ng_ctx_get();
  nd_rect_t  caret;
  INT32      bx;
  INT32      by;

  if (ctx == 0 || ctx->surf == 0 || !ng_focus_caret(&caret)) {
    return nd_rect(0, 0, 0, 0);
  }
  bx = caret.x - 6;
  by = caret.y + 24;
  if (by + POPUP_H > (INT32)ctx->surf->h - 8) {
    by = caret.y - POPUP_H - 8;
  }
  clamp_popup(ctx->surf, &bx, &by);
  return popup_visual(bx, by);
}

/* Anything that changes the composition has to repaint the candidate window.
 * The first version only damaged the box the popup had already been painted
 * into, and the popup is drawn on top of the caret's widget - not inside it -
 * so the one repaint a keystroke triggers (the text box's own rectangle)
 * never covered a single popup pixel. In a window the WM repaints the whole
 * client, which hid the bug; in the shell's cards the field is the whole
 * damage region, so pinyin typed there produced no composing text and no
 * candidates at all. Damage the place the popup belongs, every time. */
static void damage_popup(void) {
  if (g_ime.drawn) {
    ng_damage(popup_visual(g_ime.box.x, g_ime.box.y));
  }
  ng_damage(popup_target());
}

static void ime_clear(void) {
  g_ime.active = 0;
  g_ime.n = 0;
  g_ime.sel = 0;
  g_ime.py[0] = '\0';
}

/* Drop the composition and repaint the popup's pixels. take_commit() can
 * rely on the caret still being there (it damages the target box as well);
 * this one is called exactly when the caret may already be gone - a card
 * hiding, the focus moving to another widget - so the box the popup was
 * last painted into is the only rectangle known to be dirty. */
void nd_ime_cancel(void) {
  if (!g_ime.active && !g_ime.drawn) {
    return;
  }
  if (g_ime.drawn) {
    ng_damage(popup_visual(g_ime.box.x, g_ime.box.y));
  }
  ng_damage(popup_target());
  ime_clear();
  g_ime.drawn = 0;
}

/* Finish the composition and hand back the selected candidate's codepoints
 * (zero codepoints when the candidate list was empty). */
static void take_commit(UINT32 *out, UINT32 cap, UINT32 *count) {
  UINT32 len = 0;
  UINT32 i;

  if (g_ime.n != 0u && g_ime.sel < g_ime.n) {
    len = g_ime.cand[g_ime.sel].len;
    if (len > cap) {
      len = cap;
    }
    for (i = 0; i < len; i++) {
      out[i] = g_ime.cand[g_ime.sel].cp[i];
    }
  }
  *count = len;
  damage_popup();
  ime_clear();
  g_ime.drawn = 0;
}

void nd_ime_init(void) {
  memset(&g_ime, 0, sizeof(g_ime));
  g_en = 0;
  kputs("[IME] pinyin up: ");
  kputs_hex(g_ime_count);
  kputs(" syllables, ");
  kputs_hex(g_ime_start[g_ime_count - 1u] + g_ime_len[g_ime_count - 1u]);
  kputs(" characters, ");
  kputs_hex(g_ime_phrase_count);
  kputs(" phrases\n");
}

void nd_ime_set_en(int en) {
  if (g_en == (en != 0)) {
    return;
  }
  /* Switching away from Chinese ends any open composition; the text box
   * keeps whatever was already committed. */
  if (g_ime.active) {
    damage_popup();
    ime_clear();
  }
  g_en = (en != 0);
}

int nd_ime_en(void) { return g_en; }

int nd_ime_active(void) { return g_ime.active; }

void nd_ime_bounds(INT32 *x, INT32 *y, INT32 *w, INT32 *h) {
  if (x != 0) {
    *x = g_ime.box.x;
  }
  if (y != 0) {
    *y = g_ime.box.y;
  }
  if (w != 0) {
    *w = g_ime.box.w;
  }
  if (h != 0) {
    *h = g_ime.box.h;
  }
}

static void page_move(int delta) {
  UINT32 pages = ((UINT32)g_ime.n + ND_IME_CANDS - 1u) / ND_IME_CANDS;
  UINT32 page = (UINT32)g_ime.sel / ND_IME_CANDS;

  if (g_ime.n == 0u || pages <= 1u) {
    return;
  }
  if (delta > 0) {
    page = (page + 1u) % pages;
  } else {
    page = (page + pages - 1u) % pages;
  }
  g_ime.sel = (UINT8)(page * ND_IME_CANDS);
  damage_popup();
}

/* One keystroke through the composition state machine. Returns 1 when the
 * IME consumed the key, and stores 0..ND_IME_MAX_COMMIT codepoints in `out`
 * when that key completed a composition. The caller decides where the text
 * goes: a text box (nd_ime_key) or a window over the WM protocol
 * (nd_ime_key_ex). */
static int ime_step(UINT32 key, UINT32 *out, UINT32 cap, UINT32 *count) {
  UINT32 len = str_len(g_ime.py);

  *count = 0;
  if (!g_ime.active) {
    if (!g_en && key >= 'a' && key <= 'z' && len + 1u < sizeof(g_ime.py)) {
      g_ime.py[len] = (char)key;
      g_ime.py[len + 1u] = '\0';
      if (!input_prefix_valid(g_ime.py)) {
        g_ime.py[len] = '\0'; /* not the start of any syllable */
        return 1;
      }
      g_ime.active = 1;
      refresh();
      damage_popup();
      return 1;
    }
    return 0; /* Latin mode, or a non-letter key: hand it to the text box */
  }

  /* Composing. */
  if (key >= 'a' && key <= 'z') {
    if (len + 1u < sizeof(g_ime.py)) {
      g_ime.py[len] = (char)key;
      g_ime.py[len + 1u] = '\0';
      if (!input_prefix_valid(g_ime.py)) {
        g_ime.py[len] = '\0'; /* keep the last valid prefix */
        return 1;
      }
      damage_popup();
      refresh();
    }
    return 1;
  }
  if (key >= '1' && key <= '6') {
    UINT32 base = ((UINT32)g_ime.sel / ND_IME_CANDS) * ND_IME_CANDS;
    UINT32 idx = base + (key - '1');

    if (idx < g_ime.n) {
      g_ime.sel = (UINT8)idx;
      take_commit(out, cap, count);
    }
    return 1;
  }
  switch (key) {
  case ' ':
  case ND_KEY_ENTER:
    if (g_ime.n != 0u) {
      take_commit(out, cap, count);
    } else {
      damage_popup();
      ime_clear();
      g_ime.drawn = 0;
    }
    return 1;
  case ND_KEY_BACK:
    damage_popup();
    if (len > 0u) {
      g_ime.py[len - 1u] = '\0';
      if (g_ime.py[0] == '\0') {
        ime_clear();
        g_ime.drawn = 0;
      } else {
        refresh();
        g_ime.active = 1;
      }
    } else {
      ime_clear();
      g_ime.drawn = 0;
    }
    return 1;
  case ND_KEY_LEFT:
    if (g_ime.n != 0u) {
      damage_popup();
      g_ime.sel = (UINT8)((g_ime.sel + g_ime.n - 1u) % g_ime.n);
    }
    return 1;
  case ND_KEY_RIGHT:
    if (g_ime.n != 0u) {
      damage_popup();
      g_ime.sel = (UINT8)((g_ime.sel + 1u) % g_ime.n);
    }
    return 1;
  case ND_KEY_PGUP:
  case '-':
  case ',':
    page_move(-1);
    return 1;
  case ND_KEY_PGDN:
  case '=':
  case '.':
    page_move(1);
    return 1;
  case ND_KEY_ESC:
    nd_ime_cancel();
    return 1;
  default:
    return 1; /* composing owns the keyboard until it ends */
  }
}

int nd_ime_key(void *editw, UINT32 key) {
  ng_widget_t *edit = (ng_widget_t *)editw;
  UINT32       cps[ND_IME_MAX_COMMIT];
  UINT32       count = 0;
  UINT32       i;
  int          consumed;

  if (edit == 0 || edit->type != NG_TEXTBOX) {
    return 0;
  }
  consumed = ime_step(key, cps, ND_IME_MAX_COMMIT, &count);
  if (consumed) {
    for (i = 0; i < count; i++) {
      (void)ng_edit_insert_cp(edit, cps[i]);
    }
  }
  return consumed;
}

int nd_ime_key_ex(UINT32 key, UINT32 *out, UINT32 cap, UINT32 *count) {
  UINT32 tmp[ND_IME_MAX_COMMIT];
  UINT32 n = 0;
  int    consumed;

  if (out == 0 || cap == 0u) {
    out = tmp;
    cap = ND_IME_MAX_COMMIT;
  } else if (cap > ND_IME_MAX_COMMIT) {
    cap = ND_IME_MAX_COMMIT;
  }
  consumed = ime_step(key, out, cap, &n);
  if (count != 0) {
    *count = n;
  }
  return consumed;
}

/* ---- drawing ---------------------------------------------------------- */

static void draw_popup(nd_surface_t *s, INT32 bx, INT32 by) {
  const ng_theme_t *t = &ng_ctx_get()->theme;
  UINT32            first = (UINT32)g_ime.sel / ND_IME_CANDS * ND_IME_CANDS;
  UINT32            pages = ((UINT32)g_ime.n + ND_IME_CANDS - 1u) / ND_IME_CANDS;
  UINT32            i;

  g_ime.box = nd_rect(bx, by, POPUP_W, POPUP_H);

  nd_shadow(s, g_ime.box, 8, 60);
  nd_round_rect(s, g_ime.box, 8, t->win_bg);
  nd_round_frame(s, g_ime.box, 8, 1, t->win_border);

  /* Composing text and page counter ("1/2"). */
  nd_text(s, bx + 10, by + 9, g_ime.py, t->text_dim, 1);
  if (pages > 1u) {
    char  pg[4];
    UINT32 w;

    pg[0] = (char)('1' + (UINT32)g_ime.sel / ND_IME_CANDS);
    pg[1] = '/';
    pg[2] = (char)('1' + pages - 1u);
    pg[3] = '\0';
    w = nd_text_width(pg, 1);
    nd_text(s, bx + POPUP_W - 8 - (INT32)w, by + 9, pg, t->text_dim, 1);
  }

  /* Candidates: digit + word, highlighted cell for the selected one. */
  for (i = first; i < g_ime.n && i < first + ND_IME_CANDS; i++) {
    INT32  cx = bx + 8 + (INT32)(i - first) * POPUP_SLOT;
    char   num[2];
    char   utf8[ND_IME_MAX_COMMIT * 4 + 1];
    UINT32 len = 0;
    UINT32 k;

    if (i == g_ime.sel) {
      nd_round_rect(s, nd_rect(cx - 2, by + 24, POPUP_SLOT - 2, 22), 4,
                    t->accent);
    }
    num[0] = (char)('1' + (i - first));
    num[1] = '\0';
    nd_text(s, cx, by + 30, num,
            (i == g_ime.sel) ? t->accent_text : t->text_dim, 1);
    for (k = 0; k < g_ime.cand[i].len && len + 4u < sizeof(utf8); k++) {
      len += nd_utf8_encode(g_ime.cand[i].cp[k], utf8 + len);
    }
    if (len != 0u) {
      utf8[len] = '\0';
      nd_text(s, cx + 10, by + 24, utf8,
              (i == g_ime.sel) ? t->accent_text : t->text, 1);
    }
  }
  g_ime.drawn = 1;
}

static void clamp_popup(nd_surface_t *s, INT32 *bx, INT32 *by) {
  if (*bx + POPUP_W > (INT32)s->w - 8) {
    *bx = (INT32)s->w - POPUP_W - 8;
  }
  if (*bx < 8) {
    *bx = 8;
  }
  if (*by + POPUP_H > (INT32)s->h - 8) {
    *by = (INT32)s->h - POPUP_H - 8;
  }
  if (*by < 8) {
    *by = 8;
  }
}

void nd_ime_draw(nd_surface_t *s) {
  nd_rect_t caret;
  INT32     bx;
  INT32     by;

  if (!g_ime.active || s == 0) {
    return;
  }
  if (!ng_focus_caret(&caret)) {
    return;
  }
  bx = caret.x - 6;
  by = caret.y + 24;
  if (by + POPUP_H > (INT32)s->h - 8) {
    by = caret.y - POPUP_H - 8; /* flip above the caret near the bottom */
  }
  clamp_popup(s, &bx, &by);
  draw_popup(s, bx, by);
}

void nd_ime_draw_at(nd_surface_t *s, INT32 x, INT32 y) {
  if (!g_ime.active || s == 0) {
    return;
  }
  clamp_popup(s, &x, &y);
  draw_popup(s, x, y);
}

#else /* !CONFIG_NOVUS_GUI */

void nd_ime_init(void) {}
int  nd_ime_key(void *edit, UINT32 key) {
  (void)edit;
  (void)key;
  return 0;
}
void nd_ime_draw(nd_surface_t *s) { (void)s; }
void nd_ime_draw_at(nd_surface_t *s, INT32 x, INT32 y) {
  (void)s;
  (void)x;
  (void)y;
}
int nd_ime_key_ex(UINT32 key, UINT32 *out, UINT32 cap, UINT32 *count) {
  (void)key;
  (void)out;
  (void)cap;
  if (count != 0) {
    *count = 0;
  }
  return 0;
}
int  nd_ime_active(void) { return 0; }
void nd_ime_cancel(void) {}
void nd_ime_bounds(INT32 *x, INT32 *y, INT32 *w, INT32 *h) {
  (void)x;
  (void)y;
  (void)w;
  (void)h;
}
void nd_ime_set_en(int en) { (void)en; }
int  nd_ime_en(void) { return 1; } /* no IME: everything passes through */

#endif
