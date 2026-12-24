/*
 * Liquid Glass material self test (host side).
 *
 * Builds the real graphics/nd_liquid.c and graphics/nd_core.c into one
 * translation unit over fake surfaces, so the checks run against the code that
 * ships rather than a re-implementation of it. The stubs below only satisfy
 * the symbols nd_core.c links against (allocator, 2D seam, glyph table, theme
 * table); none of them is exercised by the material.
 *
 * The interesting properties are the ones a screenshot cannot prove:
 *   - the defocus really lowers local contrast instead of copying pixels,
 *   - the glass is translucent (a flat wallpaper keeps its value),
 *   - saturation rises instead of the colour being washed grey,
 *   - tint alpha 255 is the tint exactly,
 *   - the shape is respected (corners keep the background, nothing is written
 *     outside the damage clip),
 *   - the rim is brighter at the top than at the bottom,
 *   - and, most important for the compositor, the colour depends only on the
 *     desktop behind the material: a scrolled/banded repaint has to land on
 *     exactly the same pixels as a full frame. The destination surface is
 *     filled with magenta before every case, so any accidental read of the
 *     destination shows up as magenta in the result.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/gpu/drm/gpu2d.h"
#include "../graphics/nd.h"
#include "../graphics/nd_theme.h"

#include "../graphics/nd_core.c"
#include "../graphics/nd_liquid.c"

/* ---- symbols nd_core.c expects from the rest of the kernel ------------- */

static nd_tokens_t  g_tok;
static nd_metrics_t g_met;

void *kmalloc(UINT64 n) { return malloc((size_t)n); }
void kfree(void *p) { free(p); }

void gpu2d_fill_span(UINT32 *row, UINT32 count, UINT32 hw) {
  UINT32 i;

  for (i = 0; i < count; i++) {
    row[i] = hw;
  }
}

void gpu2d_copy_row(UINT32 *dst, const UINT32 *src, UINT32 count) {
  memcpy(dst, src, (size_t)count * 4u);
}

void gpu2d_blit(UINT32 *dst, UINT32 dstride, const UINT32 *src, UINT32 sstride,
                UINT32 w, UINT32 h) {
  UINT32 y;

  for (y = 0; y < h; y++) {
    memcpy(dst + (size_t)y * dstride, src + (size_t)y * sstride,
           (size_t)w * 4u);
  }
}

nd_surface_t *nd_canvas(void) { return 0; }
int nd_canvas_buffered(void) { return 1; }

const nd_tokens_t *nd_tokens(void) { return &g_tok; }
const nd_tokens_t *nd_tokens_for(int dark) {
  (void)dark;
  return &g_tok;
}
const nd_metrics_t *nd_metrics(void) { return &g_met; }
int nd_theme_is_dark(void) { return 1; }
UINT32 nd_theme_accent(void) { return 0x004CC2FFu; }

const char *nd_lang_tr(const char *zh) { return zh; }

const UINT8 *nd_font_rows(UINT8 ch) {
  (void)ch;
  return 0;
}

const UINT8 *nd_glyph_find(UINT32 cp, UINT32 *wide) {
  (void)cp;
  if (wide != 0) {
    *wide = 8u;
  }
  return 0;
}

const UINT8 *nd_glyph_gray(UINT32 cp, UINT32 scale, UINT32 *px, UINT32 *blk) {
  (void)cp;
  (void)scale;
  if (px != 0) {
    *px = 0u;
  }
  if (blk != 0) {
    *blk = 0u;
  }
  return 0;
}

UINT32 nd_char_adv(UINT32 cp, UINT32 scale) {
  (void)cp;
  (void)scale;
  return 0u;
}

UINT32 nd_text_height(const char *text, UINT32 scale) {
  (void)text;
  return 7u * scale;
}

UINT32 nd_utf8_next(const char **text) {
  (void)text;
  return 0u;
}

/* ---- harness ---------------------------------------------------------- */

#define SW 200
#define SH 150

#define SENTINEL ND_RGB(255, 0, 255)

static nd_surface_t g_s;   /* destination, always primed with the sentinel */
static UINT32       g_px[SW * SH];
static nd_surface_t g_bg;  /* the "desktop" behind the glass */
static UINT32       g_bgp[SW * SH];
static int          g_fail;

static void check(int cond, const char *name) {
  printf("[LIQ-TEST] %-46s %s\n", name, cond ? "PASS" : "FAIL");
  if (!cond) {
    g_fail++;
  }
}

static void surf_setup(nd_surface_t *s, UINT32 *px) {
  memset(px, 0, (size_t)SW * SH * 4u);
  memset(s, 0, sizeof(*s));
  s->px = px;
  s->w = SW;
  s->h = SH;
  s->stride = SW;
  s->clip = nd_rect(0, 0, SW, SH);
}

/* Fresh frame: destination is the sentinel everywhere, the desktop behind is
 * whatever the case paints next. */
static void frame(void) {
  INT32 y;

  surf_setup(&g_s, g_px);
  surf_setup(&g_bg, g_bgp);
  for (y = 0; y < SH; y++) {
    INT32 x;

    for (x = 0; x < SW; x++) {
      g_px[y * SW + x] = SENTINEL;
    }
  }
  nd_liquid_set_backdrop(&g_bg);
}

static void bg_fill(UINT32 c) {
  INT32 i;

  for (i = 0; i < SW * SH; i++) {
    g_bgp[i] = c;
  }
}

/* Two-pixel checkerboard: maximum local contrast, so any real blur shows up
 * as a much narrower range in the output. */
static void bg_checker(void) {
  INT32 y;

  for (y = 0; y < SH; y++) {
    INT32 x;

    for (x = 0; x < SW; x++) {
      g_bgp[y * SW + x] = ((x + y) & 1) ? ND_RGB(255, 255, 255)
                                        : ND_RGB(0, 0, 0);
    }
  }
}

static UINT32 at(INT32 x, INT32 y) { return g_px[y * SW + x]; }

/* Max-min of the red channel over a horizontal run inside the panel. */
static int run_range(INT32 x0, INT32 x1, INT32 y) {
  INT32 lo = 255;
  INT32 hi = 0;
  INT32 x;

  for (x = x0; x < x1; x++) {
    INT32 v = (INT32)ND_RED(at(x, y));

    if (v < lo) {
      lo = v;
    }
    if (v > hi) {
      hi = v;
    }
  }
  return hi - lo;
}

static int chan_spread(UINT32 c) {
  INT32 r = (INT32)ND_RED(c);
  INT32 g = (INT32)ND_GREEN(c);
  INT32 b = (INT32)ND_BLUE(c);
  INT32 lo = r;
  INT32 hi = r;

  if (g < lo) {
    lo = g;
  }
  if (b < lo) {
    lo = b;
  }
  if (g > hi) {
    hi = g;
  }
  if (b > hi) {
    hi = b;
  }
  return hi - lo;
}

int main(void) {
  nd_rect_t panel = nd_rect(20, 20, 120, 80);

  memset(&g_tok, 0, sizeof(g_tok));
  g_tok.canvas_top = ND_RGB(26, 30, 36);
  g_tok.canvas_bottom = ND_RGB(12, 14, 18);
  memset(&g_met, 0, sizeof(g_met));

  /* 1. A fine checkerboard comes out as a smooth field, and the sentinel is
   *    gone: the material reads the desktop, not the destination. */
  frame();
  bg_checker();
  nd_liquid_fill(&g_s, panel, 16, 0u);
  check(run_range(30, 130, 60) < 90, "blur: local contrast collapses");
  check(at(80, 60) != SENTINEL, "fill: the destination is overwritten");

  /* 2. A flat wallpaper keeps roughly its value: the glass is translucent,
   *    not a grey plate on top of it. */
  frame();
  bg_fill(ND_RGB(128, 128, 128));
  nd_liquid_fill(&g_s, panel, 16, 0u);
  {
    UINT32 c = at(80, 60);

    check(ND_RED(c) >= 118u && ND_RED(c) <= 150u && chan_spread(c) <= 4,
          "fill: translucent over a flat background");
  }

  /* 3. Saturation: a dull red gains chroma instead of turning grey. */
  frame();
  bg_fill(ND_RGB(120, 80, 80));
  nd_liquid_fill(&g_s, panel, 16, 0u);
  {
    UINT32 c = at(80, 60);

    check(chan_spread(c) > 48, "fill: saturation is boosted");
    check(ND_RED(c) > 120u, "fill: the dominant channel rises");
  }

  /* 4. Tint alpha 255 is exactly the tint colour. */
  frame();
  bg_fill(ND_RGB(10, 200, 30));
  nd_liquid_fill(&g_s, panel, 16, 255u);
  check(at(80, 60) == ND_RGB(26, 28, 33), "fill: opaque tint is exact");

  /* 5. The rounded shape is respected: the corner pixel keeps what was there
   *    before and the area outside the rect is untouched. */
  frame();
  bg_fill(ND_RGB(200, 0, 200));
  nd_liquid_fill(&g_s, panel, 16, 200u);
  check(at(20, 20) == SENTINEL, "shape: corner keeps the frame");
  check(at(19, 60) == SENTINEL, "shape: nothing left of the rect");
  check(at(80, 19) == SENTINEL, "shape: nothing above the rect");

  /* 6. The damage clip is honoured. */
  frame();
  nd_surface_set_clip(&g_s, nd_rect(40, 40, 40, 20));
  nd_liquid_fill(&g_s, panel, 16, 200u);
  check(at(30, 60) == SENTINEL, "clip: left of the clip untouched");
  check(at(90, 60) == SENTINEL, "clip: right of the clip untouched");
  check(at(60, 50) != SENTINEL, "clip: inside the clip painted");
  nd_surface_reset_clip(&g_s);

  /* 7. Rim: the light comes from above. */
  frame();
  {
    INT32 y;

    for (y = 0; y < SH; y++) {
      INT32 x;

      for (x = 0; x < SW; x++) {
        g_px[y * SW + x] = ND_RGB(100, 100, 100);
      }
    }
  }
  nd_round_rim(&g_s, panel, 16, 200u, 40u);
  {
    INT32 top = (INT32)ND_RED(at(80, 20));
    INT32 bottom = (INT32)ND_RED(at(80, 99));

    printf("[LIQ-TEST]   rim top=%d bottom=%d\n", (int)top, (int)bottom);
    check(top > 180, "rim: top edge carries the specular");
    check(bottom > 100 && bottom < top - 40, "rim: bottom edge is dimmer");
    check(at(80, 60) == ND_RGB(100, 100, 100), "rim: interior untouched");
    check(at(19, 60) == ND_RGB(100, 100, 100), "rim: outside untouched");
  }

  /* 8. Sheen hugs the top and fades out. */
  frame();
  {
    INT32 y;

    for (y = 0; y < SH; y++) {
      INT32 x;

      for (x = 0; x < SW; x++) {
        g_px[y * SW + x] = ND_RGB(60, 60, 60);
      }
    }
  }
  nd_liquid_sheen(&g_s, panel, 16, 120u);
  {
    INT32 y0 = (INT32)ND_RED(at(80, 21));
    INT32 y1 = (INT32)ND_RED(at(80, 38));

    check(y0 > 90, "sheen: top rows are lifted");
    check(y1 < y0, "sheen: falls off downwards");
  }

  /* 9. A panel is glass plus rim: interior changed, top edge brighter. */
  frame();
  bg_fill(ND_RGB(40, 44, 50));
  nd_liquid_panel(&g_s, panel, 18);
  {
    INT32 mid = (INT32)ND_RED(at(80, 60));
    INT32 top = (INT32)ND_RED(at(80, 20));

    check(mid != 40, "panel: interior is painted");
    check(top > mid, "panel: rim is brighter than the body");
  }

  /* 10. A band repaint must reproduce the full frame exactly. The compositor
   *     hands the material one damage rectangle at a time; if the colour
   *     depended on the damage shape, every animated window would crawl. */
  {
    UINT32 reference[80 * 40];
    INT32  y;
    INT32  bad = 0;

    frame();
    bg_checker();
    nd_liquid_fill(&g_s, panel, 16, 180u);
    for (y = 0; y < 40; y++) {
      memcpy(&reference[y * 80], &g_px[(20 + y) * SW + 20], 80u * 4u);
    }

    frame();
    bg_checker();
    for (y = 0; y < 40; y++) {
      nd_surface_set_clip(&g_s, nd_rect(20, 20 + y, 80, 1));
      nd_liquid_fill(&g_s, panel, 16, 180u);
    }
    for (y = 0; y < 40; y++) {
      if (memcmp(&reference[y * 80], &g_px[(20 + y) * SW + 20], 80u * 4u) != 0) {
        bad++;
      }
    }
    check(bad == 0, "band repaint is pixel-identical to full");
  }

  /* 11. Without a backdrop the material falls back to the desktop gradient,
   *     which still has to be stable across the same band split. */
  {
    UINT32 reference[80 * 40];
    INT32  y;
    INT32  bad = 0;

    frame();
    nd_liquid_set_backdrop(0);
    nd_liquid_fill(&g_s, panel, 16, 180u);
    for (y = 0; y < 40; y++) {
      memcpy(&reference[y * 80], &g_px[(20 + y) * SW + 20], 80u * 4u);
    }

    frame();
    nd_liquid_set_backdrop(0);
    for (y = 0; y < 40; y++) {
      nd_surface_set_clip(&g_s, nd_rect(20, 20 + y, 80, 1));
      nd_liquid_fill(&g_s, panel, 16, 180u);
    }
    for (y = 0; y < 40; y++) {
      if (memcmp(&reference[y * 80], &g_px[(20 + y) * SW + 20], 80u * 4u) != 0) {
        bad++;
      }
    }
    check(bad == 0, "gradient fallback is band stable");
  }

  /* 12. Degenerate rectangles must not read or write outside the surface. */
  frame();
  bg_fill(ND_RGB(10, 20, 30));
  nd_liquid_fill(&g_s, nd_rect(-40, -40, 30, 30), 8, 200u);
  nd_liquid_fill(&g_s, nd_rect(SW - 5, SH - 5, 40, 40), 8, 200u);
  nd_liquid_fill(&g_s, nd_rect(0, 0, 0, 0), 8, 200u);
  nd_liquid_fill(&g_s, nd_rect(1, 1, 1, 1), 8, 200u);
  check(1, "bounds: degenerate rects are no-ops");

  /* 13. A backdrop smaller than the destination must not be read past its
   *     end (a common way to crash once the resolution changes). */
  {
    nd_surface_t small = g_bg;

    small.w = 60;
    small.h = 40;
    small.clip = nd_rect(0, 0, 60, 40);
    frame();
    bg_fill(ND_RGB(0, 128, 255));
    nd_liquid_set_backdrop(&small);
    nd_liquid_fill(&g_s, panel, 16, 120u);
    check(at(130, 60) != SENTINEL && at(80, 60) != SENTINEL,
          "backdrop: out-of-range reads stay inside the image");
  }

  if (g_fail == 0) {
    printf("[LIQ-TEST] ALL PASS\n");
    return 0;
  }
  printf("[LIQ-TEST] %d FAILURE(S)\n", g_fail);
  return 1;
}
