#include <stdio.h>
#include <stdlib.h>
#include "../graphics/nvgui.c"
#include "../kernel/shared_mem.h"
#include "../fs/novusfs/novusfs.h"
#include "../graphics/nd_font_uni.h"
#include "../graphics/nd_ttf.h"
#include "../kernel/rtc.h"
#include "../kernel/klog.h"
#define g_ready wp_ready
#include "../graphics/nd_wallpaper.c"
#undef g_ready

#define REQUIRE(c) do { \
  if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } \
} while (0)

static shared_mem_t handoff;
static int failures;
static nd_event_t events[128];
static UINT32 head, tail;
static int font_present;
static void *font_buffer;

void *kmalloc(UINT64 size) { return calloc(1, (size_t)size); }
void kfree(void *ptr) { free(ptr); }
void *phys_to_virt(UINT64 phys) { return (void *)(UINTN)phys; }
shared_mem_t *shared_mem_get(void) { return &handoff; }

void klog_emit(klog_level_t level, const char *text) {
  puts(text);
  if (level <= KLOG_ERR) failures++;
}

void kputs(const char *text) {
  fputs(text, stdout);
  if (text[0] == '[' && text[1] == 'N' && text[2] == 'D' &&
      text[3] == ']' && text[5] == 'F') failures++;
}
void kputs_hex(UINT64 value) { printf("0x%llx", value); }
int rtc_now(UINT8 *hour, UINT8 *minute) {
  *hour = 12; *minute = 0;
  return 1;
}
void nd_input_push(const nd_event_t *ev) {
  REQUIRE(head - tail < 128u);
  events[head++ % 128u] = *ev;
}
int nd_input_pop(nd_event_t *ev) {
  if (tail == head) return 0;
  *ev = events[tail++ % 128u];
  return 1;
}

UINT32 novusfs_lookup_path(novusfs_fs_t *fs, UINT32 ino, const char *path) {
  (void)fs; (void)ino; (void)path;
  return font_present ? 2u : 0u;
}
int novusfs_stat(novusfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  UINT32 i, count = 0;
  (void)fs; (void)ino;
  for (i = 0; i < 32; i++) {
    UINT8 bits = g_uni_valid[(g_uni_slot_count - 1u) * 32u + i];
    while (bits != 0) { count += bits & 1u; bits >>= 1; }
  }
  *size = ((UINT64)g_uni_base[g_uni_slot_count - 1] + count) * ND_UNI_GLYPH_BYTES;
  *mode = 0;
  return 0;
}
INT64 novusfs_read(novusfs_fs_t *fs, UINT32 ino, UINT64 off,
                   void *dst, UINT64 length) {
  (void)fs; (void)ino; (void)off;
  font_buffer = dst;
  memset(dst, 0xAA, length);
  return (INT64)length;
}

static void check_font_without_live_root(void) {
  novusfs_fs_t fs = {0};
  UINT32 wide;
  nd_font_set_data(NULL);
  REQUIRE(handoff.live_root_base == 0);
  REQUIRE(nd_font_load_from(&fs) == -1);
  REQUIRE(nd_glyph_find(0x4E2D, &wide) != NULL && wide == 16);
  REQUIRE(nd_glyph_find(0x10FFFF, &wide) == NULL);
  REQUIRE(nd_text_width("AB", 1) == 12);
  font_present = 1;
  /* The installed filesystem's font can load without dereferencing any
   * live-image physical addresses, even when none was staged. */
  REQUIRE(nd_font_load_from(&fs) == 0);
  REQUIRE(nd_glyph_find(0x4E2D, &wide) != NULL);
  nd_font_set_data(NULL);
  kfree(font_buffer);
}

static void check_metrics(void) {
  const char mixed[] = "A\xE4\xB8\xAD";
  nd_surface_t s;
  UINT32 expected[32 * 16];
  REQUIRE(nd_text_width(NULL, 1) == 0);
  REQUIRE(nd_text_width_n(NULL, 0, 1) == 0);
  REQUIRE(nd_text_width("AB", 1) == 12);
  REQUIRE(nd_text_width("AB", 2) == 24);
  REQUIRE(nd_text_width_n(mixed, 3, 1) == 6);
  REQUIRE(nd_text_width_n(mixed, 4, 1) == 22);
  REQUIRE(nd_text_height(mixed, 2) == 32);
  REQUIRE(nd_surface_create(&s, 32, 16) == 0);
  nd_text(&s, 0, 0, "A", ND_RGB(255, 255, 255), 1);
  memcpy(expected, s.px, sizeof(expected));
  nd_clear(&s, 0);
  nd_text_limit(&s, 0, 0, "AB", 11, ND_RGB(255, 255, 255), 1);
  REQUIRE(memcmp(expected, s.px, sizeof(expected)) == 0);
  nd_text_limit(&s, 0, 0, "AB", 12, ND_RGB(255, 255, 255), 1);
  REQUIRE(memcmp(expected, s.px, sizeof(expected)) != 0);
  nd_surface_destroy(&s);
}

/* Oblique text (`nd_text_slant`). The face only has an upright design, so
 * italic is a per-row x offset: the run must lean right at the top, keep its
 * baseline and its advances, and lose no ink. The three properties are
 * checked separately because each one alone can be satisfied by a wrong
 * implementation: a shifted run keeps ink but moves the baseline, a
 * doubled-width run keeps the lean but breaks wrap, and a clipped lean
 * loses the top of the first letter. */
static void row_ink(const nd_surface_t *s, INT32 y, INT32 x0, INT32 x1,
                    INT32 *lo, INT32 *hi) {
  INT32 x;
  *lo = -1;
  *hi = -1;
  for (x = x0; x < x1; x++) {
    if (nd_get_pixel(s, x, y) != ND_RGB(0, 0, 0)) {
      if (*lo < 0) *lo = x;
      *hi = x;
    }
  }
}

static UINT32 ink_count(const nd_surface_t *s, INT32 x0, INT32 y0, INT32 w,
                        INT32 h) {
  UINT32 n = 0;
  INT32  x, y;
  for (y = y0; y < y0 + h; y++)
    for (x = x0; x < x0 + w; x++)
      if (nd_get_pixel(s, x, y) != ND_RGB(0, 0, 0)) n++;
  return n;
}

static void check_oblique_text(void) {
  nd_surface_t s;
  UINT32 upright[64 * 32];
  UINT32 ink_u, ink_i;
  INT32  fy, ly, lo_u, hi_u, lo_i, hi_i, y;
  const INT32 ox = 4, oy = 4;

  REQUIRE(nd_surface_create(&s, 64, 32) == 0);
  /* 1. slant = 0 is exactly the upright drawing, byte for byte. A client
   *    that sends the flag cleared must not see a different face. */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text(&s, ox, oy, "T", ND_RGB(255, 255, 255), 1);
  memcpy(upright, s.px, sizeof(upright));

  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text_slant(&s, ox, oy, "T", ND_RGB(255, 255, 255), 1, 0);
  REQUIRE(memcmp(upright, s.px, sizeof(upright)) == 0);

  /* Where the upright glyph starts: the cell has a margin above the cap
   * height, so the first *inked* row is used rather than row 0. */
  fy = -1;
  for (y = oy; y < oy + 16 && fy < 0; y++) {
    row_ink(&s, y, ox, ox + 32, &lo_u, &hi_u);
    if (lo_u >= 0) fy = y;
  }
  REQUIRE(fy >= 0);
  ink_u = ink_count(&s, ox, oy, 32, 16);

  /* 2. The leaned run really leans: the same row moves right. */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text_slant(&s, ox, oy, "T", ND_RGB(255, 255, 255), 1, 1);
  ink_i = ink_count(&s, ox, oy, 32, 16);
  row_ink(&s, fy, ox, ox + 32, &lo_i, &hi_i);
  REQUIRE(lo_i > lo_u);
  REQUIRE(hi_i > hi_u);
  /* ...and it leans far enough to be worth having: a one pixel offset reads
   *    as the upright face in a screenshot, so require a real step. */
  REQUIRE(lo_i >= lo_u + 2);

  /* 3. The baseline stays put: "l" reaches the bottom of the cell, and the
   *    last inked row must be the same row at the same place - a shift that
   *    moved every row would have moved this one too. */
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text(&s, ox, oy, "l", ND_RGB(255, 255, 255), 1);
  ly = -1;
  for (y = oy + 15; y >= oy; y--) {
    row_ink(&s, y, ox, ox + 32, &lo_u, &hi_u);
    if (lo_u >= 0) {
      ly = y;
      break;
    }
  }
  REQUIRE(ly >= 0);
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text_slant(&s, ox, oy, "l", ND_RGB(255, 255, 255), 1, 1);
  row_ink(&s, ly, ox, ox + 32, &lo_i, &hi_i);
  REQUIRE(lo_i == lo_u);
  REQUIRE(hi_i == hi_u);

  /* 4. Nothing is lost: a lean repaints the same coverage a pixel over, so
   *    the ink count must stay within a sliver of the upright run. */
  REQUIRE(ink_i + 8u >= ink_u);
  REQUIRE(ink_i <= ink_u + 8u);

  /* 5. The lean never runs past the overhang the WM books for it
   *    (`height / ND_TEXT_SLANT_ROWS + 1`): at most (rows - 1) /
   *    ND_TEXT_SLANT_ROWS pixels further right than the upright glyph
   *    reaches, whatever face is loaded. A bigger shift gets clipped by the
   *    damage rectangle on a partial repaint. */
  {
    INT32 hi_max = -1;

    nd_clear(&s, ND_RGB(0, 0, 0));
    nd_text(&s, ox, oy, "T", ND_RGB(255, 255, 255), 1);
    for (y = oy; y < oy + 16; y++) {
      INT32 lo;
      INT32 hi;
      row_ink(&s, y, ox, ox + 40, &lo, &hi);
      if (hi > hi_max) hi_max = hi;
    }
    REQUIRE(hi_max >= 0);
    nd_clear(&s, ND_RGB(0, 0, 0));
    nd_text_slant(&s, ox, oy, "T", ND_RGB(255, 255, 255), 1, 1);
    hi_i = -1;
    for (y = oy; y < oy + 16; y++) {
      INT32 lo;
      INT32 hi;
      row_ink(&s, y, ox, ox + 40, &lo, &hi);
      if (hi > hi_i) hi_i = hi;
    }
    REQUIRE(hi_i >= 0);
    REQUIRE(hi_i <= hi_max + (INT32)(ND_CJK_H - 1u) / (INT32)ND_TEXT_SLANT_ROWS);
  }

  /* 6. Metrics are untouched: an italic page wraps exactly like an upright
   *    one, or every already-rendered page would re-flow. */
  REQUIRE(nd_text_width("italic", 1) == 6 * 6);
  REQUIRE(nd_text_width("T", 1) == 6);

  nd_surface_destroy(&s);
}

static void check_icons(nd_surface_t *s) {
  UINT32 kind;
  for (kind = NG_ICON_FILES; kind <= NG_ICON_VOLUME; kind++) {
    UINT32 ink = 0;
    INT32 x, y;
    if (kind != NG_ICON_TERM && kind != NG_ICON_DEVICES &&
        kind != NG_ICON_FILES && kind != NG_ICON_VOLUME) continue;
    nd_clear(s, ND_RGB(0, 0, 0));
    icon_glyph(s, 32, 32, 24, (UINT8)kind, ND_RGB(255, 255, 255));
    for (y = 20; y < 44; y++)
      for (x = 20; x < 44; x++)
        if (nd_get_pixel(s, x, y) != ND_RGB(0, 0, 0)) ink++;
    REQUIRE(ink > 40 && ink < 300);
    REQUIRE(nd_get_pixel(s, 32, 32) == ND_RGB(0, 0, 0));
  }
}

static void check_placeholder_bounds(nd_surface_t *s) {
  char text[8] = "";
  ng_ctx_t *ctx = ng_init(s);
  ng_widget_t *edit;
  const nd_color_t background = ND_RGB(10, 20, 30);
  INT32 x, y;
  REQUIRE(ctx != NULL);
  edit = ng_textbox(ng_create(ctx->root, NG_TEXTBOX, 20, 20, 200, 34),
                    text, sizeof(text), "\xE6\x90\x9C\xE7\xB4\xA2");
  ng_layout();
  nd_clear(s, background);
  draw_textbox(edit);
  for (y = 54; y < 68; y++)
    for (x = 20; x < 220; x++)
      REQUIRE(nd_get_pixel(s, x, y) == background);
  ng_shutdown();
}

/* A committed pinyin character is a multi-byte codepoint inserted at the
 * caret, and the caret is often at offset 0 (an empty search box). The old
 * shift loop read `buf[i - len]` while `i > off`, so for off < len the
 * unsigned source index wrapped to 0xFFFFFFFF and the read landed four
 * gigabytes above the buffer: the kernel took a #PF the first time a user
 * pressed Enter on a composition. */
static void check_multibyte_insert(nd_surface_t *s) {
  char text[8] = "";
  ng_ctx_t *ctx = ng_init(s);
  ng_widget_t *edit;

  REQUIRE(ctx != NULL);
  edit = ng_textbox(ng_create(ctx->root, NG_TEXTBOX, 20, 20, 200, 34),
                    text, sizeof(text), 0);
  ng_layout();
  REQUIRE(edit->u.edit.len == 0u);
  REQUIRE(ng_edit_insert_cp(edit, 0x6587u) == 1); /* 文 */
  REQUIRE(edit->u.edit.len == 3u);
  REQUIRE(strcmp(text, "\xE6\x96\x87") == 0);
  /* Same codepoint again, but at the head of the buffer. */
  edit->u.edit.cursor = 0;
  REQUIRE(ng_edit_insert_cp(edit, 0x4E2Du) == 1); /* 中 */
  REQUIRE(edit->u.edit.len == 6u);
  REQUIRE(edit->u.edit.cursor == 3u);
  REQUIRE(strcmp(text, "\xE4\xB8\xAD\xE6\x96\x87") == 0);
  /* Capacity guard still refuses the third character (6 + 3 + 1 > 8). */
  REQUIRE(ng_edit_insert_cp(edit, 0x4E2Du) == 0);
  REQUIRE(edit->u.edit.len == 6u);
  ng_shutdown();
}

/* Enter on a text box runs the action it was given - that is how the start
 * menu's search box launches the match it found - and a disabled box takes no
 * keys at all: neither an edit nor an Enter action may slip through a control
 * the user sees greyed out. */
static int g_fire_count;

static void count_action(ng_ctx_t *ctx, ng_widget_t *w) {
  (void)ctx;
  (void)w;
  g_fire_count++;
}

static void check_textbox_enter_action(nd_surface_t *s) {
  char        text[8] = "abc";
  nd_event_t  ev;
  ng_ctx_t   *ctx = ng_init(s);
  ng_widget_t *edit;

  REQUIRE(ctx != NULL);
  g_fire_count = 0;
  edit = ng_textbox(ng_create(ctx->root, NG_TEXTBOX, 20, 20, 200, 34),
                    text, sizeof(text), 0);
  ng_textbox_action(edit, count_action);
  ng_layout();
  ng_focus_set(edit);

  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_KEY;
  ev.key = ND_KEY_ENTER;
  ng_dispatch(&ev);
  REQUIRE(g_fire_count == 1);

  ng_set_enabled(edit, 0);
  ng_dispatch(&ev);
  REQUIRE(g_fire_count == 1);           /* disabled: Enter runs nothing */
  /* A digit, not a letter: in pinyin mode a letter would start a composition
   * and be consumed by the IME instead of reaching the box. */
  ev.key = '1';
  ng_dispatch(&ev);
  REQUIRE(edit->u.edit.len == 3u);      /* disabled: no character lands */
  REQUIRE(strcmp(text, "abc") == 0);

  ng_set_enabled(edit, 1);
  ng_dispatch(&ev);
  REQUIRE(edit->u.edit.len == 4u);
  REQUIRE(strcmp(text, "abc1") == 0);
  ng_shutdown();
}

/* ---- IME: multi-syllable phrases, paging and Unicode commit ------------- */

static void ime_clear_box(char *text, size_t cap, ng_widget_t *edit) {
  memset(text, 0, cap);
  edit->u.edit.len = 0;
  edit->u.edit.cursor = 0;
  nd_ime_cancel();
}

static void ime_tap(UINT32 key) {
  nd_event_t ev;

  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_KEY;
  ev.key = key;
  ng_dispatch(&ev);
}

static void ime_type(const char *s) {
  while (*s != '\0') {
    ime_tap((UINT32)(unsigned char)*s);
    s++;
  }
}

static void check_ime_chinese(nd_surface_t *s) {
  char        text[64] = "";
  ng_ctx_t   *ctx = ng_init(s);
  ng_widget_t *edit;

  REQUIRE(ctx != NULL);
  edit = ng_textbox(ng_create(ctx->root, NG_TEXTBOX, 20, 20, 400, 34),
                    text, sizeof(text), 0);
  ng_layout();
  ng_focus_set(edit);
  nd_ime_init();

  /* Multi-syllable phrase hit: "nihao" -> 你好, committed as one word. */
  ime_type("nihao");
  REQUIRE(nd_ime_active());
  ime_tap(' ');
  REQUIRE(!nd_ime_active());
  REQUIRE(strcmp(text, "\xE4\xBD\xA0\xE5\xA5\xBD") == 0); /* 你好 */

  /* A letter that cannot extend any segmentation is refused without
   * corrupting the buffer: "nihx" stays "nih", then "ao" completes 你好. */
  ime_clear_box(text, sizeof(text), edit);
  ime_type("nihxao");
  REQUIRE(nd_ime_active());
  ime_tap(' ');
  REQUIRE(strcmp(text, "\xE4\xBD\xA0\xE5\xA5\xBD") == 0);

  /* Phrase-table entries win over character-by-character fallback. */
  ime_clear_box(text, sizeof(text), edit);
  ime_type("zhongguo");
  ime_tap(' ');
  REQUIRE(strcmp(text, "\xE4\xB8\xAD\xE5\x9B\xBD") == 0); /* 中国 */

  ime_clear_box(text, sizeof(text), edit);
  ime_type("shijie");
  ime_tap(' ');
  REQUIRE(strcmp(text, "\xE4\xB8\x96\xE7\x95\x8C") == 0); /* 世界 */

  /* Three-syllable input with no phrase entry uses the deterministic
   * top-character fallback: wo+ai+ni -> 我爱你. */
  ime_clear_box(text, sizeof(text), edit);
  ime_type("woaini");
  ime_tap(' ');
  REQUIRE(strcmp(text, "\xE6\x88\x91\xE7\x88\xB1\xE4\xBD\xA0") == 0); /* 我爱你 */

  /* "xian" has 1 phrase (西安) + 6 single chars = 7 candidates: page 1
   * shows 西安..现, page 2 holds 县. PgDn/PgUp and digit selection work
   * across pages. */
  ime_clear_box(text, sizeof(text), edit);
  ime_type("xian");
  ime_tap(ND_KEY_PGDN);
  ime_tap('1');
  REQUIRE(strcmp(text, "\xE5\x8E\xBF") == 0); /* 县 */

  ime_clear_box(text, sizeof(text), edit);
  ime_type("xian");
  ime_tap(ND_KEY_PGDN);
  ime_tap(ND_KEY_PGUP);
  ime_tap(' ');
  REQUIRE(strcmp(text, "\xE8\xA5\xBF\xE5\xAE\x89") == 0); /* 西安 */

  /* Left/right selection walks the candidate list; the selected entry is
   * what space commits. ni = 你 呢 ..., so Right picks 呢. */
  ime_clear_box(text, sizeof(text), edit);
  ime_type("ni");
  ime_tap(ND_KEY_RIGHT);
  ime_tap(' ');
  REQUIRE(strcmp(text, "\xE5\x91\xA2") == 0); /* 呢 */

  /* Esc drops the composition and leaves the keyboard to the text box. */
  ime_clear_box(text, sizeof(text), edit);
  ime_type("ni");
  ime_tap(ND_KEY_ESC);
  REQUIRE(!nd_ime_active());
  ime_tap(' ');
  REQUIRE(strcmp(text, " ") == 0);

  /* Latin mode passes letters straight through and starts no composition. */
  ime_clear_box(text, sizeof(text), edit);
  nd_ime_set_en(1);
  ime_tap('a');
  REQUIRE(!nd_ime_active());
  REQUIRE(strcmp(text, "a") == 0);
  nd_ime_set_en(0);

  ng_shutdown();
}

/* The middle button is not the left button.
 *
 * Every press used to land in the left-button path: the widget under the
 * pointer was pressed, a text box moved its caret to the click point, and the
 * matching release fired the action. A middle click on a dock icon therefore
 * launched the app, exactly like a left click, and on a launcher tile it
 * launched one too. Windows leaves the middle button alone on a control; this
 * asserts the shell does the same and that the left button still works. */
static void check_middle_button_inert(nd_surface_t *s) {
  static char  text[8] = "abc";
  nd_event_t   ev;
  ng_ctx_t    *ctx = ng_init(s);
  ng_widget_t *btn;
  ng_widget_t *edit;

  REQUIRE(ctx != NULL);
  g_fire_count = 0;
  btn = ng_button(ng_create(ctx->root, NG_BUTTON, 40, 40, 160, 36), "OK",
                  count_action);
  edit = ng_textbox(ng_create(ctx->root, NG_TEXTBOX, 40, 120, 200, 34),
                    text, sizeof(text), 0);
  REQUIRE(btn != NULL && edit != NULL);
  ng_layout();

  memset(&ev, 0, sizeof(ev));
  ev.button = ND_BUTTON_MIDDLE;
  ev.x = btn->abs.x + btn->abs.w / 2;
  ev.y = btn->abs.y + btn->abs.h / 2;
  ev.type = ND_EV_MOUSE_DOWN;
  ng_dispatch(&ev);
  REQUIRE((btn->state & NG_ST_PRESSED) == 0u); /* never pressed */
  ev.type = ND_EV_MOUSE_UP;
  ng_dispatch(&ev);
  REQUIRE(g_fire_count == 0);                  /* and never fired */

  /* A middle click at the right end of a text box must not drag the caret
   * there: that is what made a middle click look like a left one. The caret
   * starts at the head, so any move to the end is the bug. */
  edit->u.edit.cursor = 0;
  ev.type = ND_EV_MOUSE_DOWN;
  ev.x = edit->abs.x + edit->abs.w - 4;
  ev.y = edit->abs.y + edit->abs.h / 2;
  ng_dispatch(&ev);
  ev.type = ND_EV_MOUSE_UP;
  ng_dispatch(&ev);
  REQUIRE(edit->u.edit.cursor == 0u);

  /* The left button still presses and fires. */
  ev.button = ND_BUTTON_LEFT;
  ev.x = btn->abs.x + btn->abs.w / 2;
  ev.y = btn->abs.y + btn->abs.h / 2;
  ev.type = ND_EV_MOUSE_DOWN;
  ng_dispatch(&ev);
  REQUIRE((btn->state & NG_ST_PRESSED) != 0u);
  ev.type = ND_EV_MOUSE_UP;
  ng_dispatch(&ev);
  REQUIRE(g_fire_count == 1);
  ng_shutdown();
}

/* Darkest ink inside a widget's box, ignoring the background. */
static UINT32 ink_min_luma(nd_surface_t *s, ng_widget_t *w, nd_color_t bg) {
  INT32  x, y;
  UINT32 best = 255u;

  for (y = w->abs.y; y < w->abs.y + w->abs.h; y++) {
    for (x = w->abs.x; x < w->abs.x + w->abs.w; x++) {
      UINT32 c = nd_get_pixel(s, x, y);
      UINT32 l;

      if (c == bg) {
        continue;
      }
      l = (ND_RED(c) + ND_GREEN(c) + ND_BLUE(c)) / 3u;
      if (l < best) {
        best = l;
      }
    }
  }
  return best;
}

/* The launcher dims every entry with ng_set_enabled() while the search box
 * holds a query, and button_fire() refuses to launch a disabled one. The tile
 * branch of draw_button() never consulted that flag: an app that did not
 * match the query kept full-contrast ink and its pointer wash, so it looked
 * live and clicking it did nothing. Both tile backgrounds are covered here -
 * the panel tiles of the start menu, and the photo tiles that sample their
 * own ink. */
static void check_tile_disabled_ink(nd_surface_t *s) {
  ng_ctx_t    *ctx = ng_init(s);
  ng_widget_t *tile;
  const nd_color_t bg = ND_RGB(255, 255, 255);
  UINT32 on;
  UINT32 off;

  REQUIRE(ctx != NULL);
  tile = ng_button_icon(ng_create(ctx->root, NG_BUTTON, 10, 10, 136, 100),
                        "Files", NG_ICON_FILES, 0);
  REQUIRE(tile != NULL);
  ng_layout();
  nd_clear(s, bg);
  draw_button(tile);
  on = ink_min_luma(s, tile, bg);
  REQUIRE(on < 90u); /* enabled: the theme's text ink */
  ng_set_enabled(tile, 0);
  nd_clear(s, bg);
  draw_button(tile);
  off = ink_min_luma(s, tile, bg);
  REQUIRE(off > on + 40u); /* disabled: text_dim, visibly lighter */
  /* The light theme's dim ink is 0x5F6368 (luma 99), so the bar is "clearly
   * above the enabled ink", not "above a made-up grey". */
  REQUIRE(off >= 90u);

  /* Same tile standing on the photo. Its ink is sampled from the wallpaper
   * under it, so it is near black on a light one and near white on a dark
   * one - either way, a disabled tile must leave that extreme for a mid grey
   * that clears both. */
  ng_set_enabled(tile, 1);
  ng_set_paper_ink(tile, 1);
  nd_clear(s, bg);
  draw_button(tile);
  on = ink_min_luma(s, tile, bg);
  REQUIRE(on < 60u || on > 200u);
  ng_set_enabled(tile, 0);
  nd_clear(s, bg);
  draw_button(tile);
  off = ink_min_luma(s, tile, bg);
  REQUIRE(off >= 130u && off <= 190u);
  REQUIRE(on + 40u < off || off + 40u < on);
  ng_shutdown();
}

static void check_repaints(nd_surface_t *s) {
  UINT32 *reference = malloc((size_t)s->w * s->h * 4);
  ng_ctx_t *ctx = ng_init(s);
  ng_widget_t *win;
  INT32 y;

  REQUIRE(reference && ctx);
  win = ng_create(ctx->root, NG_WINDOW, 303, 242, 420, 250);
  ng_window(win, "AB", 1);
  ng_render_all();
  memcpy(reference, s->px, (UINT64)s->w * s->h * 4);
  nd_clear(s, ND_RGB(255, 255, 255));
  /* Scanline damage must reproduce a full frame, including shadow-only
   * rows and rounded edges, without any untouched white/black bands. */
  for (y = 0; y < s->h; y++) ng_render(nd_rect(0, y, s->w, 1));
  {
    long bad = 0, shown = 0;

    for (y = 0; y < s->w * s->h; y++) {
      if (reference[y] != s->px[y]) {
        bad++;
        if (shown < 8) {
          fprintf(stderr, "repaint mismatch (%d,%d): %08x != %08x\n",
                  y % s->w, y / s->w, reference[y], s->px[y]);
          shown++;
        }
      }
    }
    if (bad != 0) {
      fprintf(stderr, "repaint: %ld of %ld pixels differ\n", bad,
              (long)s->w * s->h);
    }
    REQUIRE(bad == 0);
  }
  {
    nd_event_t ev = {0};
    nd_rect_t damage;
    ev.type = ND_EV_MOUSE_DOWN;
    ev.button = ND_BUTTON_LEFT;
    ev.x = 315; ev.y = 250;
    ng_dispatch(&ev);
    ev.type = ND_EV_MOUSE_MOVE;
    ev.x += 20; ev.y += 15;
    ng_dispatch(&ev);
    ev.type = ND_EV_MOUSE_UP;
    ng_dispatch(&ev);
    REQUIRE(win->rect.x == 323 && win->rect.y == 257);
    REQUIRE(ng_take_damage(&damage));
    ng_render(damage);
    memcpy(reference, s->px, (UINT64)s->w * s->h * 4);
    ng_render_all();
    REQUIRE(memcmp(reference, s->px, (UINT64)s->w * s->h * 4) == 0);
  }
  ng_show(win, 0);
  {
    nd_rect_t damage;
    REQUIRE(ng_take_damage(&damage));
    ng_render(damage);
  }
  memcpy(reference, s->px, (UINT64)s->w * s->h * 4);
  ng_render_all();
  REQUIRE(memcmp(reference, s->px, (UINT64)s->w * s->h * 4) == 0);
  ng_shutdown();
  free(reference);
}

static void check_wallpaper(void) {
  nd_surface_t src, dst;
  UINT32 x, y;
  REQUIRE(nd_surface_create(&src, 8, 4) == 0);
  REQUIRE(nd_surface_create(&dst, 4, 4) == 0);
  for (y = 0; y < 4; y++)
    for (x = 0; x < 8; x++)
      src.px[y * 8 + x] = ND_RGB(x * 30, y * 60, 10);
  wp_cover(&dst, &src);
  for (y = 0; y < 4; y++)
    for (x = 0; x < 4; x++)
      REQUIRE(dst.px[y * 4 + x] == src.px[y * 8 + x + 2]);
  g_img = dst;
  wp_ready = 1;
  {
    UINT32 average = nd_wallpaper_luma(nd_rect(0, 0, 4, 4), 0);
    REQUIRE(average > 50 && average < 150);
    REQUIRE(nd_wallpaper_luma(nd_rect(-10, -10, 2, 2),
                             ND_RGB(255, 255, 255)) == 255);
  }
  nd_clear(&src, ND_RGB(0, 0, 0));
  nd_surface_set_clip(&src, nd_rect(1, 1, 2, 2));
  {
    nd_rect_t area = nd_rect(0, 0, 4, 4);
    nd_wallpaper_paint(&src, &area, 0, 0);
  }
  REQUIRE(src.px[9] == dst.px[5]);
  REQUIRE(src.px[0] == ND_RGB(0, 0, 0));
  wp_ready = 0;
  memset(&g_img, 0, sizeof(g_img));
  nd_surface_destroy(&src);
  nd_surface_destroy(&dst);
  REQUIRE(nd_surface_create(&src, 1, 1) == 0);
  REQUIRE(nd_surface_create(&dst, 3, 5) == 0);
  src.px[0] = ND_RGB(12, 34, 56);
  wp_cover(&dst, &src);
  for (x = 0; x < 15; x++) REQUIRE(dst.px[x] == src.px[0]);
  nd_surface_destroy(&src);
  nd_surface_destroy(&dst);
}

static void put_le32(UINT8 *p, UINT32 value) {
  UINT32 i;
  for (i = 0; i < 4; i++) p[i] = (UINT8)(value >> (i * 8));
}

static void check_staged_wallpaper(const UINT8 *jpeg, UINT32 length) {
  UINT32 offset = WPKG_HEADER_SIZE + 4 * WPKG_ENTRY_SIZE;
  UINT32 total = offset + length;
  UINT8 *package = calloc(1, total);
  const UINT8 *data;
  UINT32 size;
  UINT32 *previous;
  nd_surface_t surface;
  nd_rect_t area = nd_rect(0, 0, 1024, 768);

  REQUIRE(package != NULL);
  memcpy(package, "NWPK", 4);
  put_le32(package + WPKG_OFF_VERSION, WPKG_VERSION);
  put_le32(package + WPKG_OFF_COUNT, 4);
  put_le32(package + WPKG_OFF_TOTAL, total);
  put_le32(package + WPKG_HEADER_SIZE + WPKG_EOFF_OFFSET, offset);
  put_le32(package + WPKG_HEADER_SIZE + WPKG_EOFF_SIZE, length);
  memcpy(package + offset, jpeg, length);
  handoff.wpkg_img_base = (UINT64)(UINTN)package;
  handoff.wpkg_img_size = total;
  REQUIRE(nd_wallpaper_init(area.w, area.h) == 0);
  REQUIRE(nd_wallpaper_ready());
  REQUIRE(nd_surface_create(&surface, area.w, area.h) == 0);
  nd_wallpaper_paint(&surface, &area, 0, 0);
  REQUIRE(memcmp(surface.px, g_img.px, (size_t)area.w * area.h * 4) == 0);
  check_repaints(&surface);
  previous = g_img.px;
  REQUIRE(nd_wallpaper_set(1) == -1);
  REQUIRE(nd_wallpaper_current() == 0);
  REQUIRE(nd_wallpaper_set(1) == -1);
  REQUIRE(g_img.px == previous && nd_wallpaper_ready());
  put_le32(package + WPKG_HEADER_SIZE + WPKG_ENTRY_SIZE + WPKG_EOFF_OFFSET, offset);
  put_le32(package + WPKG_HEADER_SIZE + WPKG_ENTRY_SIZE + WPKG_EOFF_SIZE, length);
  REQUIRE(nd_wallpaper_set(1) == 0);
  REQUIRE(g_img.px != previous);
  put_le32(package + WPKG_OFF_TOTAL, WPKG_HEADER_SIZE);
  /* The active and previous photo are usable even if decoding is now
   * impossible: switching back must use the cached scaled surface. */
  REQUIRE(nd_wallpaper_set(0) == 0);
  REQUIRE(g_img.px == previous);
  REQUIRE(wp_locate(0, &data, &size) == -1);
  REQUIRE(data == NULL && size == 0);
  put_le32(package + WPKG_OFF_TOTAL, total);
  for (size = 2; size < 4; size++) {
    UINT8 *entry = package + WPKG_HEADER_SIZE + size * WPKG_ENTRY_SIZE;
    put_le32(entry + WPKG_EOFF_OFFSET, offset);
    put_le32(entry + WPKG_EOFF_SIZE, length);
    REQUIRE(nd_wallpaper_set(size) == 0);
  }
  for (size = 0; size < WP_CACHE_SIZE; size++) {
    REQUIRE(g_cache[size].image.px != NULL);
    REQUIRE(g_cache[size].index != 1);
  }
  REQUIRE(nd_wallpaper_set(0) == 0);
  REQUIRE(g_img.px == previous);
  nd_surface_destroy(&surface);
  handoff.wpkg_img_base = handoff.wpkg_img_size = 0;
  REQUIRE(nd_wallpaper_init(800, 600) == -1);
  REQUIRE(!nd_wallpaper_ready());
  REQUIRE(nd_wallpaper_luma(area, ND_RGB(0, 0, 0)) == 0);
  for (size = 0; size < WP_CACHE_SIZE; size++) REQUIRE(g_cache[size].image.px == NULL);
  free(package);
  puts("[TEST] staged package, photo repaint and failed selection rollback PASS");
}

/* State transitions: hover and press are an animated weight, not a state
 * bit that flips the look in one frame. The easing curves are LVGL's
 * ease-out / ease-in-out shapes in integer maths, and the ramp is counted
 * in shell ticks (100 Hz, so 8 ticks is the 80 ms hover fade). */
static void check_state_animation(nd_surface_t *s) {
  nd_event_t   ev;
  nd_damage_t  dmg;
  ng_ctx_t    *ctx = ng_init(s);
  ng_widget_t *btn;
  UINT32       i;
  UINT16       prev;
  nd_color_t   cold;
  nd_color_t   warm;

  REQUIRE(ctx != NULL);
  REQUIRE(ng_ease_linear(0) == 0u && ng_ease_linear(1000) == 1000u);
  REQUIRE(ng_ease_out_cubic(0) == 0u && ng_ease_out_cubic(1000) == 1000u);
  REQUIRE(ng_ease_in_out_cubic(0) == 0u && ng_ease_in_out_cubic(1000) == 1000u);
  REQUIRE(ng_ease_out_cubic(500) > 500u);          /* fast first, settles */
  REQUIRE(ng_ease_out_cubic(250) < ng_ease_out_cubic(500));
  REQUIRE(ng_ease_out_cubic(500) < ng_ease_out_cubic(750));
  REQUIRE(ng_ease_in_out_cubic(500) == 500u);
  REQUIRE(ng_ease_in_out_cubic(250) + ng_ease_in_out_cubic(750) == 1000u);
  REQUIRE(ng_anim_weight(0) == 0u && ng_anim_weight(1000) == 255u);
  REQUIRE(ng_anim_weight(500) > 128u);

  REQUIRE(ng_color_mix(ND_RGB(0, 0, 0), ND_RGB(255, 255, 255), 0) ==
          ND_RGB(0, 0, 0));
  REQUIRE(ng_color_mix(ND_RGB(0, 0, 0), ND_RGB(255, 255, 255), 256) ==
          ND_RGB(255, 255, 255));
  {
    nd_color_t mid = ng_color_mix(ND_RGB(0, 0, 0), ND_RGB(255, 255, 255), 128);

    REQUIRE(ND_RED(mid) >= 127u && ND_RED(mid) <= 128u);
  }

  btn = ng_button(ng_create(ctx->root, NG_BUTTON, 40, 40, 160, 36), "OK", 0);
  REQUIRE(btn != NULL);
  ng_layout();
  REQUIRE(btn->hover_p == 0u && btn->press_p == 0u);
  REQUIRE(ng_tick() == 0); /* nothing hovered: no work, no damage */

  /* Pointer enters: the state bit flips at once, the weight ramps. */
  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_MOUSE_MOVE;
  ev.x = btn->abs.x + btn->abs.w / 2;
  ev.y = btn->abs.y + btn->abs.h / 2;
  ng_dispatch(&ev);
  REQUIRE((btn->state & NG_ST_HOVER) != 0u);
  REQUIRE(btn->hover_p == 0u); /* not until a tick runs */

  prev = 0u;
  for (i = 0u; i < NG_ANIM_HOVER_TICKS; i++) {
    REQUIRE(ng_tick() == 1);
    REQUIRE(btn->hover_p > prev);
    prev = btn->hover_p;
  }
  REQUIRE(btn->hover_p == 1000u);
  REQUIRE(ng_anim_weight(btn->hover_p) == 255u);
  REQUIRE(ng_tick() == 0); /* settled */

  /* Pointer leaves: it fades back out over the same number of ticks. */
  ev.x = 2;
  ev.y = 2;
  ng_dispatch(&ev);
  REQUIRE((btn->state & NG_ST_HOVER) == 0u);
  for (i = 0u; i < NG_ANIM_HOVER_TICKS; i++) {
    REQUIRE(ng_tick() == 1);
  }
  REQUIRE(btn->hover_p == 0u);
  REQUIRE(ng_tick() == 0);

  /* Press ramps on its own, shorter clock and damages the widget. */
  ev.type = ND_EV_MOUSE_DOWN;
  ev.button = ND_BUTTON_LEFT;
  ev.x = btn->abs.x + btn->abs.w / 2;
  ev.y = btn->abs.y + btn->abs.h / 2;
  ng_dispatch(&ev);
  REQUIRE((btn->state & NG_ST_PRESSED) != 0u);
  nd_damage_reset(&dmg);
  for (i = 0u; i < NG_ANIM_PRESS_TICKS; i++) {
    REQUIRE(ng_tick() == 1);
  }
  REQUIRE(btn->press_p == 1000u);
  REQUIRE(ng_take_damage_region(&dmg) == 1);
  REQUIRE(!nd_damage_empty(&dmg));
  ev.type = ND_EV_MOUSE_UP;
  ng_dispatch(&ev);

  /* A disabled control neither hovers nor presses. */
  ng_set_enabled(btn, 0);
  btn->hover_p = 0u;
  btn->press_p = 0u;
  ev.type = ND_EV_MOUSE_MOVE;
  ev.x = btn->abs.x + btn->abs.w / 2;
  ev.y = btn->abs.y + btn->abs.h / 2;
  ng_dispatch(&ev);
  for (i = 0u; i < NG_ANIM_HOVER_TICKS + 1u; i++) {
    (void)ng_tick();
  }
  REQUIRE(btn->hover_p == 0u && btn->press_p == 0u);

  /* An intermediate weight is actually painted: the pill at half hover
   * differs from the pill at rest. */
  ng_set_enabled(btn, 1);
  ng_focus_set(0);
  btn->state = 0u;
  nd_clear(s, ND_RGB(10, 20, 30));
  btn->hover_p = 0u;
  btn->press_p = 0u;
  ng_render_all();
  cold = nd_get_pixel(s, btn->abs.x + btn->abs.w / 2, btn->abs.y + 6);
  nd_clear(s, ND_RGB(10, 20, 30));
  btn->hover_p = 500u;
  ng_render_all();
  warm = nd_get_pixel(s, btn->abs.x + btn->abs.w / 2, btn->abs.y + 6);
  REQUIRE(cold != warm);
  ng_shutdown();
}

static void check_anim_profile(nd_surface_t *s) {
  nd_event_t   ev;
  ng_ctx_t    *ctx = ng_init(s);
  ng_widget_t *overlay;
  ng_widget_t *btn;
  UINT32       i;
  INT32        final_y;
  const nd_anim_stats_t *st;

  REQUIRE(ctx != NULL);
  nd_anim_init();
  REQUIRE(nd_anim_cfg()->level == ND_ANIM_LEVEL_STANDARD);

  /* Overlay panels enter through the transition scheduler: appear_p starts
   * at 0, advances with nd_anim_tick()+ng_tick() and settles at 1000. The
   * temporary slide offset must not leak into the layout after a render. */
  overlay = ng_panel(ng_create(ctx->root, NG_PANEL, 80, 80, 240, 140),
                     ND_RGB(40, 44, 52));
  REQUIRE(overlay != NULL);
  overlay->flags |= NG_WF_OVERLAY;
  overlay->flags &= ~NG_WF_VISIBLE;
  ng_layout();
  final_y = overlay->abs.y;
  REQUIRE(overlay->appear_p == 1000u);
  ng_show(overlay, 1);
  REQUIRE(overlay->appear_p == 0u);
  REQUIRE(nd_anim_active() == 1u);
  REQUIRE(nd_anim_progress(ND_ANIM_ID_WIDGET_BASE +
                           (UINT32)(overlay - g_pool)) == 0u);
  for (i = 0u; i < 16u; i++) {
    (void)nd_anim_tick();
    REQUIRE(ng_tick() == 1);
    if (i == 7u) {
      REQUIRE(overlay->appear_p > 0u && overlay->appear_p < 1000u);
      ng_render_all();
      REQUIRE(overlay->abs.y == final_y);
    }
  }
  REQUIRE(overlay->appear_p == 1000u);
  REQUIRE(nd_anim_active() == 0u);
  REQUIRE(ng_tick() == 0);
  REQUIRE(nd_anim_stats()->completed >= 1u);

  /* Turning the master tier OFF makes a newly shown overlay appear on the
   * final frame immediately, with no live job and one skipped start. */
  REQUIRE(nd_anim_set_level(ND_ANIM_LEVEL_OFF) == 1);
  ng_show(overlay, 0);
  st = nd_anim_stats();
  i = st->skipped;
  ng_show(overlay, 1);
  REQUIRE(overlay->appear_p == 1000u);
  REQUIRE(nd_anim_active() == 0u);
  REQUIRE(nd_anim_stats()->skipped == i + 1u);

  /* Widget hover under OFF snaps to the target in a single tick instead of
   * fading over NG_ANIM_HOVER_TICKS. */
  btn = ng_button(ng_create(ctx->root, NG_BUTTON, 40, 40, 160, 36), "OK", 0);
  REQUIRE(btn != NULL);
  ng_layout();
  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_MOUSE_MOVE;
  ev.x = btn->abs.x + btn->abs.w / 2;
  ev.y = btn->abs.y + btn->abs.h / 2;
  ng_dispatch(&ev);
  REQUIRE(btn->hover_p == 0u);
  REQUIRE(ng_tick() == 1);
  REQUIRE(btn->hover_p == 1000u);
  REQUIRE(ng_tick() == 0);

  /* LOW keeps a half-length window fade and snaps nothing else. */
  REQUIRE(nd_anim_set_level(ND_ANIM_LEVEL_LOW) == 1);
  REQUIRE(nd_anim_enabled(ND_ANIM_CAT_WINDOW));
  REQUIRE(!nd_anim_enabled(ND_ANIM_CAT_TRANSITION));
  REQUIRE(!nd_anim_enabled(ND_ANIM_CAT_WIDGET));
  ng_show(overlay, 0);
  ng_show(overlay, 1);
  REQUIRE(overlay->appear_p == 1000u);
  REQUIRE(nd_anim_reset() == 1);
  ng_shutdown();
}

static void check_wheel_direction(nd_surface_t *s) {
  static const char *items[10] = {"0", "1", "2", "3", "4",
                                  "5", "6", "7", "8", "9"};
  nd_event_t    ev;
  ng_ctx_t     *ctx;
  ng_widget_t  *list;

  ctx = ng_init(s);
  REQUIRE(ctx != NULL);
  list = ng_list(ng_create(ctx->root, NG_LIST, 20, 20, 200, 110),
                 items, 10u, 0);
  ng_layout();
  list->u.list.top = 5;

  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_WHEEL;
  ev.x    = list->abs.x + list->abs.w / 2;
  ev.y    = list->abs.y + list->abs.h / 2;

  /* Positive delta is away from the user (up): earlier rows, smaller top. */
  ev.dy = 1;
  ng_dispatch(&ev);
  REQUIRE(list->u.list.top == 2);

  /* Negative delta is towards the user (down): later rows, larger top. */
  ev.dy = -1;
  ng_dispatch(&ev);
  REQUIRE(list->u.list.top == 5);

  /* A zero delta must not move the list at all. */
  ev.dy = 0;
  ng_dispatch(&ev);
  REQUIRE(list->u.list.top == 5);

  /* Downward scrolling clamps at the last full page. */
  list->u.list.top = 6;
  ev.dy = -1;
  ng_dispatch(&ev);
  REQUIRE(list->u.list.top == 6);
  ng_shutdown();
}

static void check_font_rendering(void) {
  FILE   *f;
  long    n;
  UINT8  *ttf;
  UINT32  px = 0, blk = 0;
  UINT32  full, ink, x, y;
  const UINT8 *g;
  nd_surface_t s;

  f = fopen("third_party/fonts/NotoSansSC-subset.ttf", "rb");
  REQUIRE(f != NULL);
  REQUIRE(fseek(f, 0, SEEK_END) == 0);
  n = ftell(f);
  REQUIRE(n > 1000);
  rewind(f);
  ttf = (UINT8 *)malloc((size_t)n);
  REQUIRE(ttf != NULL);
  REQUIRE(fread(ttf, 1, (size_t)n, f) == (size_t)n);
  fclose(f);

  nd_font_set_builtin_face(ttf, (UINT64)n);
  REQUIRE(nd_font_face_count() == 4u);
  REQUIRE(strcmp(nd_font_face_id(0), "sans") == 0);
  REQUIRE(strcmp(nd_font_face_id(1), "sans-bold") == 0);
  REQUIRE(strcmp(nd_font_face_id(2), "mono") == 0);
  REQUIRE(strcmp(nd_font_face_id(3), "mono-compact") == 0);
  REQUIRE(strcmp(nd_font_face_label(0), "Novus Sans") == 0);

  /* Default built-in sans face: real outline text, proportional Latin,
   * additive mixed-run widths and one 16-row cell on both scripts. */
  REQUIRE(nd_font_select("sans") == 0);
  REQUIRE(strcmp(nd_font_current_id(), "sans") == 0);
  REQUIRE(nd_text_width("AB", 1) > 12u);
  REQUIRE(nd_text_width("A", 1) != nd_text_width("i", 1));
  REQUIRE(nd_text_width("A\xE4\xB8\xAD", 1) ==
          nd_text_width("A", 1) + nd_text_width("\xE4\xB8\xAD", 1));
  REQUIRE(nd_text_height("A", 1) == 16u);
  REQUIRE(nd_text_height("A\xE4\xB8\xAD", 1) == 16u);
  REQUIRE(nd_font_select("sans") == 0);
  {
    UINT32 sans_a = nd_text_width("A", 1);

    REQUIRE(nd_font_select("sans-bold") == 0);
    REQUIRE(nd_text_width("A", 1) == sans_a);
    REQUIRE(nd_font_select("sans") == 0);
  }

  /* Grid-fit keeps a small hanzi stem solid instead of two half-grey
   * columns: 中 has horizontal and vertical strokes that now reach 255.
   * The unhinted face had only 12 full pixels in this glyph. */
  g = nd_glyph_gray(0x4E2Du, 1u, &px, &blk);
  REQUIRE(g != NULL && px == 16u && blk == 1u);
  full = 0;
  for (y = 0; y < 16u; y++) {
    for (x = 0; x < 16u; x++) {
      if (g[y * 16u + x] == 255u) full++;
    }
  }
  REQUIRE(full >= 40u);

  /* Baseline: A's ink bottom sits on the baseline near 中's bottom, not at
   * the very bottom of the cell. */
  REQUIRE(nd_surface_create(&s, 48, 32) == 0);
  nd_clear(&s, ND_RGB(0, 0, 0));
  nd_text(&s, 0, 0, "A", ND_RGB(255, 255, 255), 1);
  {
    INT32 ay0 = -1, ay1 = -1, cy0 = -1, cy1 = -1;
    for (y = 0; y < 16u; y++) {
      for (x = 0; x < 16u; x++) {
        if (nd_get_pixel(&s, (INT32)x, (INT32)y) != ND_RGB(0, 0, 0)) {
          if (ay0 < 0) ay0 = (INT32)y;
          ay1 = (INT32)y;
        }
      }
    }
    nd_clear(&s, ND_RGB(0, 0, 0));
    nd_text(&s, 0, 0, "\xE4\xB8\xAD", ND_RGB(255, 255, 255), 1);
    for (y = 0; y < 16u; y++) {
      for (x = 0; x < 16u; x++) {
        if (nd_get_pixel(&s, (INT32)x, (INT32)y) != ND_RGB(0, 0, 0)) {
          if (cy0 < 0) cy0 = (INT32)y;
          cy1 = (INT32)y;
        }
      }
    }
    REQUIRE(ay0 >= 0 && ay1 >= 0 && cy0 >= 0 && cy1 >= 0);
    REQUIRE(ay0 == 2 && ay1 == 13);
    REQUIRE(cy0 == 0 && cy1 == 15);
    REQUIRE(ay1 + 3 >= cy1);
  }

  /* Synthetic bold adds ink without changing advances. */
  {
    UINT32 reg_ink = 0, bold_ink = 0;
    REQUIRE(nd_font_select("sans") == 0);
    g = nd_glyph_gray(0x4E2Du, 1u, &px, &blk);
    for (y = 0; y < 256u; y++) reg_ink += g[y];
    REQUIRE(nd_font_select("sans-bold") == 0);
    REQUIRE(strcmp(nd_font_current_id(), "sans-bold") == 0);
    g = nd_glyph_gray(0x4E2Du, 1u, &px, &blk);
    for (y = 0; y < 256u; y++) bold_ink += g[y];
    REQUIRE(bold_ink > reg_ink);
  }

  /* Monospace face: equal advances for narrow and wide Latin, 8/16 px
   * cells; compact keeps the original 6 px ASCII cell. */
  REQUIRE(nd_font_select("mono") == 0);
  REQUIRE(nd_char_adv('i', 1) == 8u);
  REQUIRE(nd_char_adv('W', 1) == 8u);
  REQUIRE(nd_char_adv(0x4E2Du, 1) == 16u);
  REQUIRE(nd_text_height("iW", 1) == 16u);
  g = nd_glyph_gray('A', 1u, &px, &blk);
  REQUIRE(g != NULL && px == 16u);
  {
    UINT32 any = 0;
    for (y = 0; y < 256u; y++) any += g[y];
    REQUIRE(any > 0u);
  }
  REQUIRE(nd_font_select("mono-compact") == 0);
  REQUIRE(nd_char_adv('i', 1) == 6u);
  REQUIRE(nd_char_adv('W', 1) == 6u);
  REQUIRE(nd_text_width("AB", 1) == 12u);
  /* Legacy ASCII now shares the 16-row line cell and baseline. */
  g = nd_glyph_gray('I', 1u, &px, &blk);
  REQUIRE(g != NULL && px == 16u);
  {
    INT32 first = -1, last = -1;
    for (y = 0; y < 16u; y++) {
      for (x = 0; x < 5u; x++) {
        if (g[y * 16u + x] != 0u) {
          if (first < 0) first = (INT32)y;
          last = (INT32)y;
        }
      }
    }
    REQUIRE(first == 7 && last == 13);
  }

  /* Missing glyph fallback: Noto subset has no box-drawing / symbol
   * glyphs, but the bitmap atlas does, so they must still render ink
   * instead of a tofu box. */
  REQUIRE(nd_font_select("sans") == 0);
  {
    UINT32 cp;
    int found = 0;
    for (cp = 0x2000u; cp < 0x3200u && found == 0; cp++) {
      UINT32 tp = 0, tb = 0;
      const UINT8 *fg;

      if (nd_ttf_advance(cp) != 0u) continue;
      fg = nd_glyph_gray(cp, 1u, &tp, &tb);
      if (fg == 0) continue;
      ink = 0;
      for (y = 0; y < 256u; y++) ink += fg[y];
      if (ink > 0u) {
        found = 1;
      }
    }
    REQUIRE(found == 1);
  }

  /* Unknown ids are rejected and leave the current face untouched. */
  REQUIRE(nd_font_select("no-such-face") != 0);
  REQUIRE(strcmp(nd_font_current_id(), "sans") == 0);

  nd_surface_destroy(&s);
  nd_font_set_builtin_face(NULL, 0);
  nd_font_select("mono-compact");
  free(ttf);
}

int main(int argc, char **argv) {
  nd_surface_t surface;
  nd_selftest();
  REQUIRE(failures == 0);
  REQUIRE(ng_ctx_get() == NULL);
  REQUIRE(head == tail);
  check_metrics();
  check_oblique_text();
  check_font_without_live_root();
  REQUIRE(nd_surface_create(&surface, 1024, 768) == 0);
  check_icons(&surface);
  check_placeholder_bounds(&surface);
  check_multibyte_insert(&surface);
  check_textbox_enter_action(&surface);
  check_ime_chinese(&surface);
  check_middle_button_inert(&surface);
  check_tile_disabled_ink(&surface);
  check_repaints(&surface);
  check_wheel_direction(&surface);
  check_state_animation(&surface);
  check_anim_profile(&surface);
  check_wallpaper();
  check_font_rendering();
  nd_surface_destroy(&surface);
  if (argc == 3) {
    FILE *input = fopen(argv[1], "rb");
    FILE *output;
    long length;
    UINT8 *bytes;
    REQUIRE(input != NULL);
    REQUIRE(fseek(input, 0, SEEK_END) == 0);
    length = ftell(input);
    REQUIRE(length > 0);
    rewind(input);
    bytes = malloc((size_t)length);
    REQUIRE(bytes != NULL);
    REQUIRE(fread(bytes, 1, (size_t)length, input) == (size_t)length);
    fclose(input);
    REQUIRE(nd_jpeg_decode(bytes, (UINT32)length, 1, &surface) == 0);
    output = fopen(argv[2], "wb");
    REQUIRE(output != NULL);
    REQUIRE(fwrite(surface.px, 4, (size_t)surface.w * surface.h, output) ==
            (size_t)surface.w * surface.h);
    fclose(output);
    check_staged_wallpaper(bytes, (UINT32)length);
    free(bytes);
    nd_surface_destroy(&surface);
  }
  puts("[TEST] display metrics, icons, cleanup and scanline repaint PASS");
  return 0;
}
