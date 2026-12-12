/**
 * Novus OS - Liquid Glass material (M8).
 *
 * The iOS 26 look, rebuilt for a software rasteriser with no shaders and no
 * floating point: a panel is a piece of glass over whatever is already on
 * screen, so the background has to be read back, defocused, saturated and
 * tinted before it is written down again.
 *
 * Defocus is the interesting part. A true separable blur needs a copy of the
 * region (megabytes for a full window) and three passes over it; instead the
 * region is averaged onto a coarse cell grid and interpolated back
 * bilinearly. That is a downsample/upsample blur: cheap, allocation-free,
 * and - unlike the acrylic mosaic in nd_glass_rect - it leaves no block
 * boundaries, which is exactly what separates glass from frosted plastic at
 * a glance.
 *
 * The material is deliberately not opaque. Apple's glass keeps the colour
 * behind it and *increases* its saturation (light refracting through the
 * slab concentrates colour instead of greying it out), so the pipeline is
 * blur -> saturation -> tint by a low alpha, and the specular ring is drawn
 * by the caller (nd_round_rim) or by nd_liquid_panel().
 *
 * The cell grid is a static buffer: the compositor may run from a timer
 * interrupt and may not allocate, and one frame is composed at a time, so a
 * single shared grid is safe and costs no heap.
 */

#include "kernel.h"
#include "nd.h"
#include "nd_theme.h"

/* Largest grid a panel can need: 128 x 96 cells is a 1408 x 1056 region at
 * 11 px cells, i.e. more than any single shell surface at 1080p. */
#define LIQ_GW 128
#define LIQ_GH 96

/* Cell size, in pixels. Small surfaces (a pill button) need a finer grid to
 * keep their own curvature; large ones read the same at 11 px and cost a
 * quarter of the samples. */
#define LIQ_CELL_SMALL 6
#define LIQ_CELL_LARGE 11

/* Saturation gain in 1/256: 346 is about 1.35x, the point where a glass slab
 * over a coloured wallpaper starts to look "juicy" without turning neon. */
#define LIQ_SAT 346

static UINT32 g_liq_grid[LIQ_GW * LIQ_GH];

/* The layer the material reads: the decoded wallpaper, registered by the
 * compositor. Glass must NOT sample the destination surface. On a partial
 * repaint the pixels around the damage rectangle are last frame's result -
 * the window's own old chrome - so reading them back would tint the same
 * pixels again on every band and the colour would drift line by line. With a
 * fixed source the same scene always produces the same pixels, which is what
 * makes incremental redraw safe. */
static nd_surface_t *g_liq_backdrop;

void nd_liquid_set_backdrop(nd_surface_t *s) { g_liq_backdrop = s; }

static UINT32 liq_ramp(UINT32 a, UINT32 b, INT32 num, INT32 den) {
  if (den <= 0) {
    return a;
  }
  return (a * (UINT32)(den - num) + b * (UINT32)num) / (UINT32)den;
}

/* Desktop colour at (x, y): the wallpaper when one is decoded, otherwise the
 * theme's canvas gradient - the same two things nd_wallpaper_paint() puts on
 * screen, evaluated instead of read. */
static UINT32 liq_desktop_px(const nd_surface_t *dst, INT32 x, INT32 y) {
  const nd_tokens_t *t;

  if (g_liq_backdrop != 0 && g_liq_backdrop->px != 0 && x >= 0 && y >= 0 &&
      x < g_liq_backdrop->w && y < g_liq_backdrop->h) {
    return nd_get_pixel(g_liq_backdrop, x, y);
  }
  t = nd_tokens();
  if (t == 0) {
    return ND_RGB(20, 24, 30);
  }
  return ND_RGB(liq_ramp(ND_RED(t->canvas_top), ND_RED(t->canvas_bottom), y,
                         (dst != 0) ? dst->h - 1 : 0),
                liq_ramp(ND_GREEN(t->canvas_top), ND_GREEN(t->canvas_bottom), y,
                         (dst != 0) ? dst->h - 1 : 0),
                liq_ramp(ND_BLUE(t->canvas_top), ND_BLUE(t->canvas_bottom), y,
                         (dst != 0) ? dst->h - 1 : 0));
}

static UINT32 liq_clamp8(INT32 v) {
  if (v < 0) {
    return 0u;
  }
  return (v > 255) ? 255u : (UINT32)v;
}

static UINT32 liq_mix8(UINT32 dst, UINT32 src, UINT32 a) {
  return (dst * (255u - a) + src * a) / 255u;
}

static UINT32 liq_lerp(UINT32 a, UINT32 b, UINT32 t) {
  return (a * (256u - t) + b * t) >> 8;
}

/* Blend one row of a rounded shape: the straight middle at full `a`, the
 * two arcs at `a` scaled by their coverage. */
static void liq_blend_row(nd_surface_t *s, nd_rect_t r, INT32 radius, INT32 y,
                          nd_color_t c, UINT32 a) {
  INT32 ins = nd_round_row_inset(r, radius, y);
  INT32 w = r.w - ins * 2;
  INT32 i;

  if (w > 0) {
    nd_blend_rect(s, nd_rect(r.x + ins, r.y + y, w, 1), c, (UINT8)a);
  }
  for (i = 0; i < ins; i++) {
    UINT32 cov = nd_round_pixel_cov(r, radius, r.x + i, r.y + y);
    UINT32 ca = (a * cov) / 64u;

    if (ca == 0u) {
      continue;
    }
    nd_blend_rect(s, nd_rect(r.x + i, r.y + y, 1, 1), c, (UINT8)ca);
    nd_blend_rect(s, nd_rect(r.x + r.w - 1 - i, r.y + y, 1, 1), c, (UINT8)ca);
  }
}

/* Average the desktop behind `r` onto the cell grid. The area is the whole
 * rect, not the damage clip: the source does not change while the frame is
 * composed, so a band repaint builds the same grid a full repaint would. */
static void liq_build_grid(const nd_surface_t *s, nd_rect_t r, INT32 cell,
                           INT32 gw, INT32 gh) {
  INT32 j;

  for (j = 0; j < gh; j++) {
    INT32 i;

    for (i = 0; i < gw; i++) {
      INT32    sx = r.x + i * cell - cell / 2;
      INT32    sy = r.y + j * cell - cell / 2;
      UINT32   sr = 0u;
      UINT32   sg = 0u;
      UINT32   sb = 0u;
      UINT32   n = 0u;
      INT32    yy;

      for (yy = 0; yy < cell; yy += 2) {
        INT32 py = sy + yy;
        INT32 xx;

        for (xx = 0; xx < cell; xx += 2) {
          INT32      px = sx + xx;
          nd_color_t p = liq_desktop_px(s, px, py);

          sr += ND_RED(p);
          sg += ND_GREEN(p);
          sb += ND_BLUE(p);
          n++;
        }
      }
      if (n == 0u) {
        n = 1u;
      }
      g_liq_grid[j * gw + i] = ND_RGB(sr / n, sg / n, sb / n);
    }
  }
}

void nd_liquid_fill(nd_surface_t *s, nd_rect_t r, INT32 radius,
                    UINT8 tint_alpha) {
  nd_rect_t  area;
  nd_color_t tint;
  INT32      cell;
  INT32      gw;
  INT32      gh;
  INT32      y;
  UINT32     tr;
  UINT32     tg;
  UINT32     tb;
  INT32      lift;

  if (s == 0 || s->px == 0 || nd_rect_empty(r)) {
    return;
  }
  area = nd_rect_intersect(r, s->clip);
  if (nd_rect_empty(area)) {
    return;
  }
  if (nd_theme_is_dark()) {
    tint = ND_RGB(26, 28, 33);
    lift = 10;
  } else {
    tint = ND_RGB(250, 250, 252);
    lift = 0;
  }

  cell = (r.w < 96 || r.h < 48) ? LIQ_CELL_SMALL : LIQ_CELL_LARGE;
  for (;;) {
    gw = r.w / cell + 2;
    gh = r.h / cell + 2;
    if ((gw <= LIQ_GW && gh <= LIQ_GH) || cell >= 48) {
      break;
    }
    cell++;
  }
  if (gw > LIQ_GW || gh > LIQ_GH) {
    nd_round_rect(s, r, radius, tint);
    return;
  }
  liq_build_grid(s, r, cell, gw, gh);

  tr = ND_RED(tint);
  tg = ND_GREEN(tint);
  tb = ND_BLUE(tint);
  for (y = area.y; y < area.y + area.h; y++) {
    INT32  rel = y - r.y;
    INT32  ins = nd_round_row_inset(r, radius, rel);
    INT32  x0 = r.x + ins;
    INT32  x1 = r.x + r.w - ins;
    INT32  fy = (rel * 256) / cell;
    INT32  j = fy >> 8;
    UINT32 ty = (UINT32)(fy & 255);
    INT32  x;

    if (j > gh - 2) {
      j = gh - 2;
      ty = 255u;
    }
    if (j < 0) {
      j = 0;
      ty = 0u;
    }
    if (x0 < area.x) {
      x0 = area.x;
    }
    if (x1 > area.x + area.w) {
      x1 = area.x + area.w;
    }
    for (x = x0; x < x1; x++) {
      INT32  fx = ((x - r.x) * 256) / cell;
      INT32  i = fx >> 8;
      UINT32 tx = (UINT32)(fx & 255);
      UINT32 p00;
      UINT32 p10;
      UINT32 p01;
      UINT32 p11;
      UINT32 cr;
      UINT32 cg;
      UINT32 cb;
      INT32  luma;

      if (i > gw - 2) {
        i = gw - 2;
        tx = 255u;
      }
      if (i < 0) {
        i = 0;
        tx = 0u;
      }
      p00 = g_liq_grid[j * gw + i];
      p10 = g_liq_grid[j * gw + i + 1];
      p01 = g_liq_grid[(j + 1) * gw + i];
      p11 = g_liq_grid[(j + 1) * gw + i + 1];
      cr = liq_lerp(liq_lerp(ND_RED(p00), ND_RED(p10), tx),
                    liq_lerp(ND_RED(p01), ND_RED(p11), tx), ty);
      cg = liq_lerp(liq_lerp(ND_GREEN(p00), ND_GREEN(p10), tx),
                    liq_lerp(ND_GREEN(p01), ND_GREEN(p11), tx), ty);
      cb = liq_lerp(liq_lerp(ND_BLUE(p00), ND_BLUE(p10), tx),
                    liq_lerp(ND_BLUE(p01), ND_BLUE(p11), tx), ty);

      /* Saturation: push each channel away from the luma. Glass does not
       * merely blur what is behind it, it concentrates the colour; without
       * this the panel reads as grey smoke on any wallpaper. */
      luma = (INT32)((cr * 77u + cg * 150u + cb * 29u) >> 8);
      cr = liq_clamp8(luma + (INT32)((INT32)((INT32)cr - luma) * LIQ_SAT) / 256 + lift);
      cg = liq_clamp8(luma + (INT32)((INT32)((INT32)cg - luma) * LIQ_SAT) / 256 + lift);
      cb = liq_clamp8(luma + (INT32)((INT32)((INT32)cb - luma) * LIQ_SAT) / 256 + lift);

      nd_pixel(s, x, y,
               ND_RGB(liq_mix8(cr, tr, tint_alpha),
                      liq_mix8(cg, tg, tint_alpha),
                      liq_mix8(cb, tb, tint_alpha)));
    }
  }
}

void nd_liquid_sheen(nd_surface_t *s, nd_rect_t r, INT32 radius, UINT8 alpha) {
  const nd_color_t c = ND_RGB(0xFF, 0xFF, 0xFF);
  INT32            h;
  INT32            y;

  if (s == 0 || nd_rect_empty(r) || alpha == 0u) {
    return;
  }
  h = r.h / 3;
  if (h > 30) {
    h = 30;
  }
  if (h < 2) {
    h = 2;
  }
  for (y = 0; y < h; y++) {
    UINT32 dy = (UINT32)(h - y);
    UINT32 a = ((UINT32)alpha * dy * dy) / ((UINT32)h * (UINT32)h);

    if (a != 0u) {
      liq_blend_row(s, r, radius, y, c, a);
    }
  }
}

void nd_liquid_panel(nd_surface_t *s, nd_rect_t r, INT32 radius) {
  int dark = nd_theme_is_dark();

  /* The tint is a wash, not paint: at two thirds alpha the panel read as a
   * milky plate and the wallpaper's colours disappeared behind it, which is
   * the opposite of what glass does. Under half and the defocused photo
   * still shows through. */
  nd_liquid_fill(s, r, radius, (UINT8)(dark ? 128 : 118));
  nd_liquid_sheen(s, r, radius, (UINT8)(dark ? 46 : 34));
  nd_round_rim(s, r, radius, (UINT8)(dark ? 132 : 150),
               (UINT8)(dark ? 34 : 54));
}
