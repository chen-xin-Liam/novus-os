/**
 * Novus OS - NovusDisplay 2D renderer (M5).
 *
 * Every primitive is clipped twice: against the surface bounds and against
 * whatever scissor the caller last set. Clipping is the only thing that
 * makes partial redraws safe, which is why it lives in this file and not
 * in the widget library: a button that redraws itself can never paint
 * outside its own rectangle, no matter what its caller asks for.
 *
 * The renderer is deliberately immediate-mode and allocation-free on the
 * drawing path. Off-screen surfaces come from kmalloc (tests, and later a
 * compositor's window buffers); the framebuffer surface is just a view of
 * MMIO, with `fb` set so pixel writes go through the byte-order
 * conversion the firmware's mode needs.
 */

#include "kernel.h"
#include "heap.h"
#include "nd.h"
#include "nd_internal.h"
#include "nd_theme.h"
#include "nd_font_uni.h"
#include "nd_lang.h"
#include "gpu2d.h"

#define ND_ALPHA_CHANNEL 0xFF000000u

/* Bit-pair square root. The start bit is the top of the 30-bit range, so a
 * caller may pass the scaled distances the rounded-corner rasteriser uses
 * (radius^2 << 8) without the result collapsing to the seed. */
static INT32 isqrt_i32(INT32 v) {
  UINT32 x = (UINT32)v;
  UINT32 r = 0;
  UINT32 bit = 1u << 30;

  if (v <= 0) {
    return 0;
  }
  while (bit > x) {
    bit >>= 2;
  }
  while (bit != 0) {
    if (x >= r + bit) {
      x -= r + bit;
      r = (r >> 1) + bit;
    } else {
      r >>= 1;
    }
    bit >>= 2;
  }
  return (INT32)r;
}

/* ---- pixel conversion ------------------------------------------------- */

UINT32 nd_hw_pixel(const nd_surface_t *s, nd_color_t c) {
  if (s->fb != 0 && s->bgr == 0) {
    /* The firmware stores R first; the renderer's canonical word is
     * 0x00RRGGBB, so the red and blue bytes trade places. */
    return (c & 0xFF00FF00u) | ((c & 0x000000FFu) << 16) |
           ((c & 0x00FF0000u) >> 16);
  }
  return c & (ND_ALPHA_CHANNEL | 0x00FFFFFFu);
}

static nd_color_t hw_to_nd(const nd_surface_t *s, UINT32 px) {
  if (s->fb != 0 && s->bgr == 0) {
    return (px & 0xFF00FF00u) | ((px & 0x000000FFu) << 16) |
           ((px & 0x00FF0000u) >> 16);
  }
  return px;
}

void nd_span_raw(nd_surface_t *s, INT32 x, INT32 y, INT32 count,
                 nd_color_t c) {
  UINT32  hw = nd_hw_pixel(s, c);
  UINT32 *row = s->px + (UINT32)y * s->stride + (UINT32)x;

  /* One entry point for every filled pixel in the system: a hardware 2D
   * engine plugs in here (kernel/gpu2d.c), and until one exists this is the
   * CPU path with 64-bit pair stores. */
  gpu2d_fill_span(row, (UINT32)count, hw);
}

void nd_span_blend_raw(nd_surface_t *s, INT32 x, INT32 y, INT32 count,
                       nd_color_t c, UINT8 alpha) {
  UINT32 *row = s->px + (UINT32)y * s->stride + (UINT32)x;
  UINT32  sr = ND_RED(c);
  UINT32  sg = ND_GREEN(c);
  UINT32  sb = ND_BLUE(c);
  UINT32  ia = 255u - alpha;

  while (count-- > 0) {
    nd_color_t d = hw_to_nd(s, *row);
    nd_color_t o = ND_RGB((sr * alpha + ND_RED(d) * ia) / 255u,
                          (sg * alpha + ND_GREEN(d) * ia) / 255u,
                          (sb * alpha + ND_BLUE(d) * ia) / 255u);
    *row++ = nd_hw_pixel(s, o);
  }
}

int nd_visible(const nd_surface_t *s, INT32 x, INT32 y) {
  return s->px != 0 && x >= s->clip.x && y >= s->clip.y &&
         x < s->clip.x + s->clip.w && y < s->clip.y + s->clip.h;
}

/* ---- damage ----------------------------------------------------------- */

void nd_damage_reset(nd_damage_t *d) {
  if (d != 0) {
    d->n = 0u;
  }
}

static INT64 rect_area(nd_rect_t r) {
  return (INT64)r.w * (INT64)r.h;
}

/* a contains b */
static int rect_holds(nd_rect_t a, nd_rect_t b) {
  return b.x >= a.x && b.y >= a.y && b.x + b.w <= a.x + a.w &&
         b.y + b.h <= a.y + a.h;
}

/* Drop any rectangle the one at `keep` has swallowed. Merging two rectangles
 * can leave the union covering a third that was added before them; that
 * third would otherwise be presented twice. */
static void damage_fold(nd_damage_t *d, UINT32 keep) {
  UINT32 i = 0u;

  while (i < d->n) {
    if (i != keep && rect_holds(d->r[keep], d->r[i])) {
      d->r[i] = d->r[d->n - 1u];
      d->n--;
      if (i < keep) {
        keep--;
      }
      continue;
    }
    i++;
  }
}

void nd_damage_add(nd_damage_t *d, nd_rect_t r) {
  UINT32 i;
  UINT32 best = 0u;
  INT64  best_waste = 0;

  if (d == 0 || nd_rect_empty(r)) {
    return;
  }
  if (d->n == 0u) {
    d->r[0] = r;
    d->n = 1u;
    return;
  }
  /* Already covered, or covering someone: the list stays as small as the
   * frame allows. */
  for (i = 0u; i < d->n; i++) {
    if (rect_holds(d->r[i], r)) {
      return;
    }
  }
  for (i = 0u; i < d->n; i++) {
    if (rect_holds(r, d->r[i])) {
      d->r[i] = r;
      damage_fold(d, i);
      return;
    }
  }
  /* Merging costs exactly the pixels the union adds - they are copied once
   * either way - so a union that adds only a narrow bridge is cheaper as one
   * rectangle than as two. 2 048 pixels is roughly a 32x64 patch, well under
   * a tenth of a millisecond of scanout. */
  for (i = 0u; i < d->n; i++) {
    INT64 waste = rect_area(nd_rect_union(d->r[i], r)) - rect_area(d->r[i]) -
                  rect_area(r);

    if (i == 0u || waste < best_waste) {
      best_waste = waste;
      best = i;
    }
  }
  if (best_waste <= 2048 || d->n >= ND_DAMAGE_MAX) {
    d->r[best] = nd_rect_union(d->r[best], r);
    damage_fold(d, best);
    return;
  }
  d->r[d->n] = r;
  d->n++;
}

nd_rect_t nd_damage_bounds(const nd_damage_t *d) {
  nd_rect_t out = nd_rect(0, 0, 0, 0);
  UINT32    i;

  if (d == 0) {
    return out;
  }
  for (i = 0u; i < d->n; i++) {
    out = nd_rect_union(out, d->r[i]);
  }
  return out;
}

UINT64 nd_damage_area(const nd_damage_t *d) {
  UINT64 sum = 0u;
  UINT32 i;

  if (d == 0) {
    return 0u;
  }
  for (i = 0u; i < d->n; i++) {
    sum += (UINT64)d->r[i].w * (UINT64)d->r[i].h;
  }
  return sum;
}

/* ---- surfaces --------------------------------------------------------- */

/* Off-screen pixels are tightly packed as 32-bit words: stride is measured
 * in pixels, not bytes, and each row begins at y * stride. The owned flag
 * distinguishes these allocations from the framebuffer view, which must
 * never be released by nd_surface_destroy(). */
int nd_surface_create(nd_surface_t *s, INT32 w, INT32 h) {
  memset(s, 0, sizeof(*s));
  if (w <= 0 || h <= 0) {
    return -1;
  }
  s->px = (UINT32 *)kmalloc((UINT64)w * (UINT64)h * 4u);
  if (s->px == 0) {
    return -1;
  }
  s->w = w;
  s->h = h;
  s->stride = (UINT32)w;
  s->owned = 1;
  s->clip = nd_rect(0, 0, w, h);
  memset(s->px, 0, (UINT64)w * (UINT64)h * 4u);
  return 0;
}

void nd_surface_destroy(nd_surface_t *s) {
  if (s->owned != 0 && s->px != 0) {
    kfree(s->px);
  }
  memset(s, 0, sizeof(*s));
}

void nd_surface_set_clip(nd_surface_t *s, nd_rect_t clip) {
  s->clip = nd_rect_intersect(clip, nd_rect(0, 0, s->w, s->h));
}

void nd_surface_reset_clip(nd_surface_t *s) {
  s->clip = nd_rect(0, 0, s->w, s->h);
}

/* ---- primitives ------------------------------------------------------- */

void nd_pixel(nd_surface_t *s, INT32 x, INT32 y, nd_color_t c) {
  if (!nd_visible(s, x, y)) {
    return;
  }
  s->px[(UINT32)y * s->stride + (UINT32)x] = nd_hw_pixel(s, c);
}

/* Read back in the renderer's canonical layout. The compositor uses it to
 * keep the pixels a rounded window corner exposes, so a rectangular client
 * cannot square off the arc. */
nd_color_t nd_get_pixel(const nd_surface_t *s, INT32 x, INT32 y) {
  if (s->px == 0 || x < 0 || y < 0 || x >= s->w || y >= s->h) {
    return 0;
  }
  return hw_to_nd(s, s->px[(UINT32)y * s->stride + (UINT32)x]);
}

void nd_clear(nd_surface_t *s, nd_color_t c) {
  nd_fill_rect(s, nd_rect(0, 0, s->w, s->h), c);
}

void nd_fill_rect(nd_surface_t *s, nd_rect_t r, nd_color_t c) {
  nd_rect_t clip;
  INT32     y;

  if (s->px == 0) {
    return;
  }
  clip = nd_rect_intersect(r, s->clip);
  if (nd_rect_empty(clip)) {
    return;
  }
  for (y = clip.y; y < clip.y + clip.h; y++) {
    nd_span_raw(s, clip.x, y, clip.w, c);
  }
}

void nd_blend_rect(nd_surface_t *s, nd_rect_t r, nd_color_t c, UINT8 alpha) {
  nd_rect_t clip;
  INT32     y;

  if (s->px == 0 || alpha == 0u) {
    return;
  }
  if (alpha == 255u) {
    nd_fill_rect(s, r, c);
    return;
  }
  clip = nd_rect_intersect(r, s->clip);
  if (nd_rect_empty(clip)) {
    return;
  }
  for (y = clip.y; y < clip.y + clip.h; y++) {
    nd_span_blend_raw(s, clip.x, y, clip.w, c, alpha);
  }
}

void nd_hline(nd_surface_t *s, INT32 x0, INT32 x1, INT32 y, nd_color_t c) {
  if (x1 < x0) {
    INT32 t = x0;
    x0 = x1;
    x1 = t;
  }
  nd_fill_rect(s, nd_rect(x0, y, x1 - x0 + 1, 1), c);
}

void nd_vline(nd_surface_t *s, INT32 x, INT32 y0, INT32 y1, nd_color_t c) {
  if (y1 < y0) {
    INT32 t = y0;
    y0 = y1;
    y1 = t;
  }
  nd_fill_rect(s, nd_rect(x, y0, 1, y1 - y0 + 1), c);
}

void nd_frame(nd_surface_t *s, nd_rect_t r, INT32 thickness, nd_color_t c) {
  if (thickness <= 0 || nd_rect_empty(r)) {
    return;
  }
  if (thickness * 2 >= r.w || thickness * 2 >= r.h) {
    nd_fill_rect(s, r, c);
    return;
  }
  nd_fill_rect(s, nd_rect(r.x, r.y, r.w, thickness), c);
  nd_fill_rect(s, nd_rect(r.x, r.y + r.h - thickness, r.w, thickness), c);
  nd_fill_rect(s, nd_rect(r.x, r.y + thickness, thickness,
                          r.h - thickness * 2),
               c);
  nd_fill_rect(s, nd_rect(r.x + r.w - thickness, r.y + thickness, thickness,
                          r.h - thickness * 2),
               c);
}

void nd_line(nd_surface_t *s, INT32 x0, INT32 y0, INT32 x1, INT32 y1,
             nd_color_t c) {
  INT32 dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
  INT32 dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
  INT32 sx = (x0 < x1) ? 1 : -1;
  INT32 sy = (y0 < y1) ? 1 : -1;
  INT32 err = dx - dy;

  for (;;) {
    nd_pixel(s, x0, y0, c);
    if (x0 == x1 && y0 == y1) {
      break;
    }
    {
      INT32 e2 = err * 2;
      if (e2 > -dy) {
        err -= dy;
        x0 += sx;
      }
      if (e2 < dx) {
        err += dx;
        y0 += sy;
      }
    }
  }
}

void nd_fill_circle(nd_surface_t *s, INT32 cx, INT32 cy, INT32 radius,
                    nd_color_t c) {
  INT32 dy;

  if (radius < 0) {
    return;
  }
  for (dy = -radius; dy <= radius; dy++) {
    INT32 half = isqrt_i32(radius * radius - dy * dy);
    nd_fill_rect(s, nd_rect(cx - half, cy + dy, half * 2 + 1, 1), c);
  }
}

void nd_circle(nd_surface_t *s, INT32 cx, INT32 cy, INT32 radius,
               nd_color_t c) {
  INT32 x = radius;
  INT32 y = 0;
  INT32 err = 1 - radius;

  if (radius < 0) {
    return;
  }
  while (x >= y) {
    nd_pixel(s, cx + x, cy + y, c);
    nd_pixel(s, cx + y, cy + x, c);
    nd_pixel(s, cx - y, cy + x, c);
    nd_pixel(s, cx - x, cy + y, c);
    nd_pixel(s, cx - x, cy - y, c);
    nd_pixel(s, cx - y, cy - x, c);
    nd_pixel(s, cx + y, cy - x, c);
    nd_pixel(s, cx + x, cy - y, c);
    y++;
    if (err < 0) {
      err += 2 * y + 1;
    } else {
      x--;
      err += 2 * (y - x) + 1;
    }
  }
}

/* Half-width of an ellipse row. The span is sampled from the equation
 * itself - x = rx * sqrt(1 - (y/ry)^2) - with the square root taken on an
 * integer ratio, so a 3-pixel-radius ellipse still closes instead of
 * stepping in whole-pixel jumps the way a table would. */
static INT32 ellipse_half(INT32 rx, INT32 ry, INT32 dy) {
  INT64 ry2 = (INT64)ry * (INT64)ry;
  INT64 rem = ry2 - (INT64)dy * (INT64)dy;
  INT64 num;

  if (rem <= 0) {
    return 0;
  }
  num = (INT64)rx * (INT64)rx * rem / ry2;
  return isqrt_i32((INT32)num);
}

void nd_fill_ellipse(nd_surface_t *s, INT32 cx, INT32 cy, INT32 rx, INT32 ry,
                     nd_color_t c) {
  INT32 dy;

  if (rx < 0 || ry < 0) {
    return;
  }
  if (ry == 0) {
    nd_hline(s, cx - rx, cx + rx, cy, c);
    return;
  }
  for (dy = -ry; dy <= ry; dy++) {
    INT32 half = ellipse_half(rx, ry, dy);

    nd_fill_rect(s, nd_rect(cx - half, cy + dy, half * 2 + 1, 1), c);
  }
}

void nd_ellipse(nd_surface_t *s, INT32 cx, INT32 cy, INT32 rx, INT32 ry,
                nd_color_t c) {
  INT32 dy;

  if (rx < 0 || ry < 0) {
    return;
  }
  if (ry == 0) {
    nd_hline(s, cx - rx, cx + rx, cy, c);
    return;
  }
  for (dy = -ry; dy <= ry; dy++) {
    INT32 half = ellipse_half(rx, ry, dy);

    nd_pixel(s, cx - half, cy + dy, c);
    if (half != 0) {
      nd_pixel(s, cx + half, cy + dy, c);
    }
  }
}

/* A rounded corner is sampled at four heights per pixel row, with the arc
 * inset kept in 1/16 px, and a boundary pixel takes the fraction of those
 * samples that fall inside the arc. The old code moved the edge once per
 * row at the pixel centre, so every row jumped a whole pixel and a 4-6 px
 * radius read as a staircase. */
#define ROUND_AA_SUB 4

/* Inset of the arc from its left edge, in 1/16 px, at height y16 (also 1/16
 * px). The corner arc centre sits at (radius, radius) inside the shape, so
 * the inset is r - sqrt(r^2 - dy^2); a row above the tangent line returns
 * r16, which leaves only the straight middle of the row to paint. */
static INT32 round_inset16(INT32 y16, INT32 h16, INT32 r16) {
  INT32 dy16;
  INT32 sq;

  if (r16 <= 0) {
    return 0;
  }
  if (y16 < r16) {
    dy16 = r16 - y16;
  } else if (y16 > h16 - r16) {
    dy16 = y16 - (h16 - r16);
  } else {
    return 0;
  }
  if (dy16 >= r16) {
    return r16;
  }
  sq = r16 * r16 - dy16 * dy16;
  if (sq < 0) {
    sq = 0;
  }
  return r16 - isqrt_i32(sq);
}

/* Insets of one row at its four sub-heights, plus the pixel range that can
 * carry a partial edge: p0 .. p1-1. From p1 inwards the row is solid. */
static void round_row_insets(INT32 y, INT32 h, INT32 radius, INT32 *ins,
                             INT32 *p0, INT32 *p1) {
  INT32 k;
  INT32 lo;
  INT32 hi;

  for (k = 0; k < ROUND_AA_SUB; k++) {
    ins[k] = round_inset16(y * 16 + (2 * k + 1) * 2, h * 16, radius * 16);
  }
  lo = ins[0];
  hi = ins[0];
  for (k = 1; k < ROUND_AA_SUB; k++) {
    if (ins[k] < lo) {
      lo = ins[k];
    }
    if (ins[k] > hi) {
      hi = ins[k];
    }
  }
  *p0 = (lo > 0) ? lo / 16 : 0;
  *p1 = (hi > 0) ? (hi + 15) / 16 : 0;
}

/* Coverage of pixel `p` of a shape whose left edge is at off16, in 64ths:
 * each of the four sub-heights contributes up to sixteen sixteenths. */
static UINT32 round_cov(const INT32 *ins, INT32 p, INT32 off16) {
  UINT32 cov = 0u;
  INT32  k;

  for (k = 0; k < ROUND_AA_SUB; k++) {
    INT32 v = (p + 1) * 16 - off16 - ins[k];

    if (v < 0) {
      v = 0;
    } else if (v > 16) {
      v = 16;
    }
    cov += (UINT32)v;
  }
  return cov;
}

static void round_blend_px(nd_surface_t *s, INT32 x, INT32 y, nd_color_t c,
                           UINT32 cov) {
  if (cov == 0u) {
    return;
  }
  if (cov >= 64u) {
    nd_fill_rect(s, nd_rect(x, y, 1, 1), c);
    return;
  }
  nd_blend_rect(s, nd_rect(x, y, 1, 1), c, (UINT8)((cov * 255u) / 64u));
}

void nd_round_rect(nd_surface_t *s, nd_rect_t r, INT32 radius, nd_color_t c) {
  INT32 y;
  INT32 max_r;

  if (nd_rect_empty(r)) {
    return;
  }
  max_r = (r.w < r.h) ? r.w : r.h;
  if (radius > max_r / 2) {
    radius = max_r / 2;
  }
  if (radius <= 0) {
    nd_fill_rect(s, r, c);
    return;
  }
  for (y = 0; y < r.h; y++) {
    INT32 ins[ROUND_AA_SUB];
    INT32 p0;
    INT32 p1;
    INT32 p;

    round_row_insets(y, r.h, radius, ins, &p0, &p1);
    if (p1 * 2 >= r.w) {
      continue;
    }
    nd_fill_rect(s, nd_rect(r.x + p1, r.y + y, r.w - p1 * 2, 1), c);
    for (p = p0; p < p1; p++) {
      UINT32 cov = round_cov(ins, p, 0);

      round_blend_px(s, r.x + p, r.y + y, c, cov);
      round_blend_px(s, r.x + r.w - 1 - p, r.y + y, c, cov);
    }
  }
}

static nd_color_t glass_tint_pixel(nd_color_t p, nd_color_t tint, UINT8 alpha,
                                   INT32 x, INT32 y) {
  UINT32 rr = (ND_RED(p) * (255u - alpha) + ND_RED(tint) * alpha) / 255u;
  UINT32 gg = (ND_GREEN(p) * (255u - alpha) + ND_GREEN(tint) * alpha) / 255u;
  UINT32 bb = (ND_BLUE(p) * (255u - alpha) + ND_BLUE(tint) * alpha) / 255u;
  UINT32 noise = ((UINT32)(x * 13 + y * 7) & 7u);
  INT32  nr = (INT32)rr + (INT32)noise - 3;
  INT32  ng = (INT32)gg + (INT32)noise - 3;
  INT32  nb = (INT32)bb + (INT32)noise - 3;

  rr = (UINT32)((nr < 0) ? 0 : (nr > 255 ? 255 : nr));
  gg = (UINT32)((ng < 0) ? 0 : (ng > 255 ? 255 : ng));
  bb = (UINT32)((nb < 0) ? 0 : (nb > 255 ? 255 : nb));
  return ND_RGB(rr, gg, bb);
}

/* Frosted-glass fill. The background is sampled in small blocks, averaged,
 * tinted and written back as an opaque mosaic. That is deliberately cheaper
 * than a full-resolution separable blur: the shell repaints many panels per
 * frame on a software rasteriser, and a 4 px frost reads as acrylic at
 * normal viewing distance. The corners reuse the same analytic row insets
 * as nd_round_rect, so the panel keeps its anti-aliased silhouette. */
void nd_glass_rect(nd_surface_t *s, nd_rect_t r, INT32 radius, nd_color_t tint,
                   UINT8 alpha, UINT8 blur) {
  INT32 max_r;
  INT32 bs;
  INT32 y;

  if (s == 0 || nd_rect_empty(r)) {
    return;
  }
  /* Reading back a write-combined framebuffer one pixel at a time is far
   * more expensive than the glass is worth. On the no-heap fallback path
   * paint a normal translucent-looking card instead. */
  if (s == nd_canvas() && !nd_canvas_buffered()) {
    nd_round_rect(s, r, radius, tint);
    return;
  }
  max_r = (r.w < r.h) ? r.w : r.h;
  if (radius > max_r / 2) {
    radius = max_r / 2;
  }
  bs = (blur < 2u) ? 2 : (INT32)blur;
  if (bs > 8) {
    bs = 8;
  }
  for (y = 0; y < r.h; y++) {
    INT32 ins[ROUND_AA_SUB];
    INT32 p0;
    INT32 p1;
    INT32 p;
    INT32 x;
    INT32 xlo;
    INT32 xhi;

    if (r.y + y < s->clip.y || r.y + y >= s->clip.y + s->clip.h) {
      continue; /* the damage clip makes most rows irrelevant */
    }
    round_row_insets(y, r.h, radius, ins, &p0, &p1);
    if (p1 * 2 >= r.w) {
      continue;
    }
    /* The rounded edge has to use the same anti-aliased silhouette as
     * nd_round_rect; otherwise glass panels get a hard corner notch. */
    for (p = p0; p < p1; p++) {
      UINT32 cov = round_cov(ins, p, 0);
      INT32  rx = r.w - 1 - p;

      round_blend_px(s, r.x + p, r.y + y,
                     glass_tint_pixel(nd_get_pixel(s, r.x + p, r.y + y),
                                      tint, alpha, p, y),
                     cov);
      round_blend_px(s, r.x + rx, r.y + y,
                     glass_tint_pixel(nd_get_pixel(s, r.x + rx, r.y + y),
                                      tint, alpha, rx, y),
                     cov);
    }
    xlo = p1;
    xhi = r.w - p1;
    if (s->clip.x > r.x + xlo) {
      xlo = s->clip.x - r.x;
    }
    if (s->clip.x + s->clip.w < r.x + xhi) {
      xhi = s->clip.x + s->clip.w - r.x;
    }
    if (xlo >= xhi) {
      continue;
    }
    for (x = xlo; x < xhi; x += bs) {
      INT32      bw = (x + bs <= xhi) ? bs : (xhi - x);
      INT32      sy_lim = bs;
      UINT32     ar = 0u;
      UINT32     ag = 0u;
      UINT32     ab = 0u;
      UINT32     n = 0u;
      INT32      sx;
      INT32      sy;
      nd_color_t out;

      /* Sample only inside this rectangle and the damage clip, and only the
       * row being written. Reading a block that spilled below r used to tint
       * neighbouring controls; reading rows the damage rect has not repainted
       * yet is worse, because the frost then depends on how the frame was
       * split into work. A one-row band makes a pixel a function of its own
       * row alone, so a full frame and the same frame repainted in scanlines
       * agree pixel for pixel - which is what the WM relies on. */
      sy_lim = 1;
      if (y + sy_lim > r.h) {
        sy_lim = r.h - y;
      }
      for (sy = 0; sy < sy_lim; sy += 2) {
        for (sx = 0; sx < bw; sx += 2) {
          nd_color_t sp = nd_get_pixel(s, r.x + x + sx, r.y + y + sy);

          ar += ND_RED(sp);
          ag += ND_GREEN(sp);
          ab += ND_BLUE(sp);
          n++;
        }
      }
      if (n == 0u) {
        continue;
      }
      out = glass_tint_pixel(ND_RGB(ar / n, ag / n, ab / n), tint, alpha, x, y);
      nd_fill_rect(s, nd_rect(r.x + x, r.y + y, bw, 1), out);
    }
  }
}

void nd_round_frame(nd_surface_t *s, nd_rect_t r, INT32 radius, INT32 thick,
                    nd_color_t c) {
  INT32 y;
  INT32 max_r;
  INT32 inner_r;
  INT32 inner_h;

  if (nd_rect_empty(r) || thick <= 0) {
    return;
  }
  max_r = (r.w < r.h) ? r.w : r.h;
  if (radius > max_r / 2) {
    radius = max_r / 2;
  }
  if (radius <= 0 || thick * 2 >= r.h || thick * 2 >= r.w) {
    nd_frame(s, r, thick, c);
    return;
  }
  inner_r = radius - thick;
  if (inner_r < 0) {
    inner_r = 0;
  }
  inner_h = r.h - thick * 2;

  /* Row by row: the outer boundary moves in at the corners, the inner
   * boundary moves in behind it, and what is left between them is the
   * frame. Top and bottom rows have no inner span at all, so the horizontal
   * bands fall out of the same loop. */
  for (y = 0; y < r.h; y++) {
    INT32 ins[ROUND_AA_SUB];
    INT32 p0;
    INT32 p1;
    INT32 mid;
    INT32 iins[ROUND_AA_SUB];
    INT32 ip1 = 0;
    INT32 start;
    INT32 p;

    round_row_insets(y, r.h, radius, ins, &p0, &p1);
    mid = (y >= thick && y < r.h - thick) ? 1 : 0;
    if (mid != 0) {
      INT32 ip0;

      round_row_insets(y - thick, inner_h, inner_r, iins, &ip0, &ip1);
    }
    start = p1;
    if (mid != 0 && thick + ip1 > start) {
      start = thick + ip1;
    }
    /* The frame is the band between the two boundaries, not the whole row:
     * top and bottom bands reach the middle of the row, middle rows stop at
     * the inner shape's straight edge and leave the hole empty. */
    {
      INT32 in_start = (mid != 0) ? (thick + ip1) : (r.w / 2);

      if (in_start < start) {
        in_start = start;
      }
      if (mid != 0) {
        if (in_start - start > 0) {
          nd_fill_rect(s, nd_rect(r.x + start, r.y + y, in_start - start, 1), c);
          nd_fill_rect(s, nd_rect(r.x + r.w - in_start, r.y + y,
                                  in_start - start, 1),
                       c);
        }
      } else if (r.w - start > start) {
        /* A top or bottom band is one straight run across the whole row.
         * Painting it as two halves split at r.w / 2 and resuming the
         * right half at r.w - r.w / 2 leaves the centre pixel - two on an
         * odd width - unpainted, which reads as a notch in the middle of
         * every card's border. */
        nd_fill_rect(s, nd_rect(r.x + start, r.y + y, r.w - start * 2, 1), c);
      }
    }
    for (p = p0; p < start && p * 2 < r.w; p++) {
      UINT32 cov = round_cov(ins, p, 0);
      UINT32 hole = 0u;

      if (mid != 0) {
        hole = round_cov(iins, p, thick * 16);
      }
      if (cov > hole) {
        round_blend_px(s, r.x + p, r.y + y, c, cov - hole);
        round_blend_px(s, r.x + r.w - 1 - p, r.y + y, c, cov - hole);
      }
    }
  }
}

/* Row geometry, exposed once so the glass material and the rim can walk the
 * same silhouette the fill rasterises instead of inventing a second one. */
static INT32 round_clamp_radius(nd_rect_t r, INT32 radius) {
  INT32 max_r = (r.w < r.h) ? r.w : r.h;

  if (radius > max_r / 2) {
    radius = max_r / 2;
  }
  return (radius > 0) ? radius : 0;
}

INT32 nd_round_row_inset(nd_rect_t r, INT32 radius, INT32 y) {
  INT32 ins[ROUND_AA_SUB];
  INT32 p0;
  INT32 p1;

  if (y < 0 || y >= r.h) {
    return 0;
  }
  radius = round_clamp_radius(r, radius);
  if (radius <= 0) {
    return 0;
  }
  round_row_insets(y, r.h, radius, ins, &p0, &p1);
  return p1;
}

UINT32 nd_round_pixel_cov(nd_rect_t r, INT32 radius, INT32 x, INT32 y) {
  INT32 ins[ROUND_AA_SUB];
  INT32 p0;
  INT32 p1;
  INT32 p;

  if (x < r.x || x >= r.x + r.w || y < r.y || y >= r.y + r.h) {
    return 0u;
  }
  radius = round_clamp_radius(r, radius);
  if (radius <= 0) {
    return 64u;
  }
  round_row_insets(y - r.y, r.h, radius, ins, &p0, &p1);
  p = x - r.x;
  if (p >= p1 && p < r.w - p1) {
    return 64u;
  }
  if (p >= p1 || p >= r.w - 1 - p) {
    /* The right half mirrors the left one: reflect the column back so the
     * same sub-row insets answer for both arcs. */
    p = r.w - 1 - p;
    if (p < 0) {
      return 0u;
    }
  }
  return (p < p1) ? round_cov(ins, p, 0) : 0u;
}

void nd_round_blend_rect(nd_surface_t *s, nd_rect_t r, INT32 radius,
                         nd_color_t c, UINT8 alpha) {
  INT32 y;

  if (s == 0 || nd_rect_empty(r) || alpha == 0u) {
    return;
  }
  radius = round_clamp_radius(r, radius);
  for (y = 0; y < r.h; y++) {
    INT32 ins = nd_round_row_inset(r, radius, y);
    INT32 w = r.w - ins * 2;
    INT32 i;

    if (w <= 0) {
      continue;
    }
    nd_blend_rect(s, nd_rect(r.x + ins, r.y + y, w, 1), c, alpha);
    /* The arc pixels carry the blend scaled by their coverage. Without this
     * a translucent pill ends in a one-pixel staircase of raw background. */
    for (i = 0; i < ins; i++) {
      UINT32 cov = nd_round_pixel_cov(r, radius, r.x + i, r.y + y);
      UINT32 a = ((UINT32)alpha * cov) / 64u;

      if (a != 0u) {
        nd_blend_rect(s, nd_rect(r.x + i, r.y + y, 1, 1), c, (UINT8)a);
        nd_blend_rect(s, nd_rect(r.x + r.w - 1 - i, r.y + y, 1, 1), c,
                      (UINT8)a);
      }
    }
  }
}

void nd_round_rim(nd_surface_t *s, nd_rect_t r, INT32 radius, UINT8 alpha_top,
                  UINT8 alpha_bottom) {
  const nd_color_t c = ND_RGB(0xFF, 0xFF, 0xFF);
  INT32            y;

  if (s == 0 || nd_rect_empty(r)) {
    return;
  }
  radius = round_clamp_radius(r, radius);
  for (y = 0; y < r.h; y++) {
    INT32  ins[ROUND_AA_SUB];
    INT32  p0;
    INT32  p1;
    INT32  p;
    UINT32 a;

    /* Light from above: the top edge carries the specular, the bottom edge
     * keeps a dimmer bounce so the silhouette still reads over a dark
     * wallpaper. Interpolating down the height also lights the upper halves
     * of both side arcs, which is where a real bevel is brightest. */
    if (r.h > 1) {
      /* Signed ramp: the difference is negative on purpose (light from
       * above), and mixing it with a UINT32 row index would wrap the
       * subtraction and paint the bottom edge almost white. */
      INT32 ramp = ((INT32)alpha_bottom - (INT32)alpha_top) * y /
                   (r.h - 1);

      a = (UINT32)((INT32)alpha_top + ramp);
    } else {
      a = alpha_top;
    }
    if (a == 0u) {
      continue;
    }
    if (radius <= 0) {
      nd_blend_rect(s, nd_rect(r.x, r.y + y, r.w, 1), c, (UINT8)a);
      continue;
    }
    round_row_insets(y, r.h, radius, ins, &p0, &p1);
    if (p1 * 2 >= r.w) {
      continue;
    }
    if (y == 0 || y == r.h - 1) {
      nd_blend_rect(s, nd_rect(r.x + p1, r.y + y, r.w - p1 * 2, 1), c,
                    (UINT8)a);
    } else {
      nd_blend_rect(s, nd_rect(r.x + p1, r.y + y, 1, 1), c, (UINT8)a);
      nd_blend_rect(s, nd_rect(r.x + r.w - 1 - p1, r.y + y, 1, 1), c,
                    (UINT8)a);
    }
    for (p = p0; p < p1 && p * 2 < r.w; p++) {
      UINT32 cov = round_cov(ins, p, 0);
      UINT32 ca = ((UINT32)a * cov) / 64u;

      if (ca == 0u) {
        continue;
      }
      nd_blend_rect(s, nd_rect(r.x + p, r.y + y, 1, 1), c, (UINT8)ca);
      nd_blend_rect(s, nd_rect(r.x + r.w - 1 - p, r.y + y, 1, 1), c,
                    (UINT8)ca);
    }
  }
}

void nd_gradient_v(nd_surface_t *s, nd_rect_t r, nd_color_t top,
                   nd_color_t bottom) {  INT32 y;

  if (nd_rect_empty(r)) {
    return;
  }
  for (y = 0; y < r.h; y++) {
    UINT32 t = (r.h > 1) ? ((UINT32)y * 255u) / (UINT32)(r.h - 1) : 0u;
    UINT32 inv = 255u - t;
    nd_color_t c = ND_RGB(
        (ND_RED(top) * inv + ND_RED(bottom) * t) / 255u,
        (ND_GREEN(top) * inv + ND_GREEN(bottom) * t) / 255u,
        (ND_BLUE(top) * inv + ND_BLUE(bottom) * t) / 255u);
    nd_fill_rect(s, nd_rect(r.x, r.y + y, r.w, 1), c);
  }
}

void nd_shadow(nd_surface_t *s, nd_rect_t r, INT32 spread, UINT8 alpha) {
  INT32 i;

  if (spread <= 0) {
    return;
  }
  /* Outermost first: each ring is thinner in alpha than the one below it,
   * which is enough to read as a soft edge without a blur pass.
   *
   * Only the one-pixel band of each ring is blended. Blending the whole
   * rectangle per ring - which is what this did in M5 - costs `spread`
   * times the window area on every repaint, and since the interior is
   * covered by the window itself the work was invisible: a compositor
   * pass over two windows spent ~20 ms there and the screen showed the
   * scene half-painted while it did. */
  for (i = spread; i > 0; i--) {
    UINT32     a = ((UINT32)alpha * (UINT32)(spread - i + 1)) /
                   ((UINT32)spread * 2u);
    nd_rect_t  o = nd_rect(r.x - i, r.y - i + 2, r.w + i * 2, r.h + i * 2);

    if (a == 0u) {
      continue;
    }
    nd_blend_rect(s, nd_rect(o.x, o.y, o.w, 1), ND_RGB(0, 0, 0), (UINT8)a);
    nd_blend_rect(s, nd_rect(o.x, o.y + o.h - 1, o.w, 1), ND_RGB(0, 0, 0),
                  (UINT8)a);
    nd_blend_rect(s, nd_rect(o.x, o.y + 1, 1, o.h - 2), ND_RGB(0, 0, 0),
                  (UINT8)a);
    nd_blend_rect(s, nd_rect(o.x + o.w - 1, o.y + 1, 1, o.h - 2),
                  ND_RGB(0, 0, 0), (UINT8)a);
  }
}

/* Fluent Design System layered shadow. A window uses elevation 4 which is
 * the deepest; menus and context panes use 3, cards in lists use 2,
 * hover states and tooltips use 1. The two-pass structure keeps the
 * expensive outer pass thick and short-lived while the cheap inner pass
 * still paints a hard edge that makes the window feel grounded. */
void nd_shadow_fluent(nd_surface_t *s, nd_rect_t r, INT32 elevation) {
  const nd_metrics_t *m;
  INT32               spread;
  UINT8               alpha;
  INT32               second_spread;
  UINT8               second_alpha;

  if (elevation <= 0) {
    return;
  }
  m = nd_metrics();
  spread = 0;
  alpha = 0;
  second_spread = 0;
  second_alpha = 0;
  switch (elevation) {
    case 1:
      spread = m->shadow_elevation_1;
      alpha = 48;
      second_spread = 0;
      break;
    case 2:
      spread = m->shadow_elevation_2;
      alpha = 64;
      second_spread = m->shadow_elevation_1;
      second_alpha = 32;
      break;
    case 3:
      spread = m->shadow_elevation_3;
      alpha = 72;
      second_spread = m->shadow_elevation_2;
      second_alpha = 40;
      break;
    case 4:
    default:
      spread = m->shadow_elevation_4;
      alpha = 42;
      second_spread = m->shadow_elevation_2;
      second_alpha = 48;
      break;
  }
  if (second_spread > 0) {
    nd_shadow(s, r, second_spread, second_alpha);
  }
  nd_shadow(s, r, spread, alpha);
}

/* Windows Fluent Acrylic fill: frosted-glass panel with a tint that comes
 * from the current theme tokens. Default is the standard surface Acrylic
 * (opacity from `acrylic_opacity_std`), used for floating panels, menus and
 * context drawers. */
void nd_acrylic_rect(nd_surface_t *s, nd_rect_t r, INT32 radius) {
  const nd_metrics_t *m = nd_metrics();
  const nd_tokens_t *t = nd_tokens();
  nd_glass_rect(s, r, radius, t->surface, (UINT8)m->acrylic_opacity_std, 4);
}

/* Title-bar Acrylic: more translucent than the surface version so that the
 * window chrome reads as glassy without making the title text hard to read. */
void nd_acrylic_title(nd_surface_t *s, nd_rect_t r, INT32 radius) {
  const nd_metrics_t *m = nd_metrics();
  const nd_tokens_t *t = nd_tokens();
  nd_glass_rect(s, r, radius, t->surface, (UINT8)m->acrylic_opacity_title, 4);
}

/* Overlay Acrylic: for start menu and quick-settings. Nearly opaque so that
 * the content inside stays crisp while the border still feels glassy. */
void nd_acrylic_overlay(nd_surface_t *s, nd_rect_t r, INT32 radius) {
  const nd_metrics_t *m = nd_metrics();
  const nd_tokens_t *t = nd_tokens();
  nd_glass_rect(s, r, radius, t->surface, (UINT8)m->acrylic_opacity_overlay, 4);
}

/* Fluent Mica desktop gradient. A three-layer paint: base vertical gradient
 * from the current theme's canvas_top to canvas_bottom, then a 1-2% tint
 * of the accent colour, then a very low-power per-pixel noise grain.
 * This is deliberately cheaper than a sampled Acrylic - it has to run
 * over the whole desktop every frame. */
void nd_mica_rect(nd_surface_t *s, nd_rect_t r) {
  const nd_metrics_t *m = nd_metrics();
  const nd_tokens_t *t = nd_tokens();
  INT32               y;
  INT32               noise_bits;
  INT32               tint_pct;
  UINT32              seed;

  if (s == 0 || nd_rect_empty(r)) {
    return;
  }
  noise_bits = (m->mica_noise_strength > 8) ? 8 : m->mica_noise_strength;
  if (noise_bits < 2) {
    noise_bits = 2; /* at least 2 bits so the LFSR shift is defined */
  }
  tint_pct = m->mica_tint_strength;
  if (tint_pct > 25) {
    tint_pct = 25; /* more than 25% accent tint looks muddy */
  }
  if (tint_pct < 0) {
    tint_pct = 0;
  }
  if (r.h <= 1) {
    nd_gradient_v(s, r, t->canvas_top, t->canvas_bottom);
    return;
  }
  seed = 0xA5A5A5A5u ^ (UINT32)(r.w * 2654435761u) ^ (UINT32)(r.h);
  for (y = 0; y < r.h; y++) {
    INT32            x;
    INT32            xlo = 0;
    INT32            xhi = r.w;
    nd_color_t       top = t->canvas_top;
    nd_color_t       bot = t->canvas_bottom;
    nd_color_t       tint_c = t->accent;
    INT32            ty = y;
    INT32            frac = (ty << 16) / (r.h - 1);

    /* Base gradient: canvas_top -> canvas_bottom linearly. */
    {
      UINT32 rR = ((UINT32)ND_RED(top) * (65536u - (UINT32)frac) +
                   (UINT32)ND_RED(bot) * (UINT32)frac) >> 16;
      UINT32 rG = ((UINT32)ND_GREEN(top) * (65536u - (UINT32)frac) +
                   (UINT32)ND_GREEN(bot) * (UINT32)frac) >> 16;
      UINT32 rB = ((UINT32)ND_BLUE(top) * (65536u - (UINT32)frac) +
                   (UINT32)ND_BLUE(bot) * (UINT32)frac) >> 16;
      INT32 iR = ((rR * (100u - (UINT32)tint_pct)) +
                  ((UINT32)ND_RED(tint_c) * (UINT32)tint_pct)) /
                 100u;
      INT32 iG = ((rG * (100u - (UINT32)tint_pct)) +
                  ((UINT32)ND_GREEN(tint_c) * (UINT32)tint_pct)) /
                 100u;
      INT32 iB = ((rB * (100u - (UINT32)tint_pct)) +
                  ((UINT32)ND_BLUE(tint_c) * (UINT32)tint_pct)) /
                 100u;
      nd_color_t row = ND_RGB(iR, iG, iB);

      if (r.y + y < s->clip.y || r.y + y >= s->clip.y + s->clip.h) {
        continue;
      }
      if (s->clip.x > r.x) {
        xlo = s->clip.x - r.x;
      }
      if (s->clip.x + s->clip.w < r.x + r.w) {
        xhi = s->clip.x + s->clip.w - r.x;
      }
      for (x = xlo; x < xhi; x++) {
        /* Per-pixel noise: 0..noise_bits-1 centered at noise_bits/2 so the
         * grain shifts brightness by at most half its LSB depth. */
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        {
          INT32 nb = (INT32)((seed >> 27) & ((1u << noise_bits) - 1u)) -
                     (1 << (noise_bits - 1));
          INT32 pr = ND_RED(row) + nb;
          INT32 pg = ND_GREEN(row) + nb;
          INT32 pb = ND_BLUE(row) + nb;
          if (pr < 0) pr = 0;
          if (pr > 255) pr = 255;
          if (pg < 0) pg = 0;
          if (pg > 255) pg = 255;
          if (pb < 0) pb = 0;
          if (pb > 255) pb = 255;
          nd_fill_rect(s, nd_rect(r.x + x, r.y + y, 1, 1), ND_RGB(pr, pg, pb));
        }
      }
    }
  }
}

/* Does this surface keep red and blue swapped relative to 0xAARRGGBB?
 * Only a framebuffer can, and only when the firmware names RGB order. */
static int surface_swapped(const nd_surface_t *s) {
  return s->fb != 0 && s->bgr == 0;
}

void nd_blit(nd_surface_t *dst, INT32 x, INT32 y, const nd_surface_t *src,
             nd_rect_t area) {
  nd_rect_t clip;
  INT32     row;
  int       swap;

  if (dst->px == 0 || src->px == 0) {
    return;
  }
  area = nd_rect_intersect(area, nd_rect(0, 0, src->w, src->h));
  if (nd_rect_empty(area)) {
    return;
  }
  clip = nd_rect_intersect(nd_rect(x, y, area.w, area.h), dst->clip);
  if (nd_rect_empty(clip)) {
    return;
  }
  /* Two off-screen surfaces (a wallpaper onto the compositor buffer, a
   * window buffer onto the frame) hold the same word order, so a row is a
   * memcpy. This is the hot path of every repaint. */
  swap = (surface_swapped(dst) != surface_swapped(src));
  if (!swap) {
    const UINT32 *start = src->px + (UINT32)(area.y + (clip.y - y)) * src->stride +
                          (UINT32)(area.x + (clip.x - x));
    UINT32 *target = dst->px + (UINT32)clip.y * dst->stride + (UINT32)clip.x;

    gpu2d_blit(target, dst->stride, start, src->stride,
               (UINT32)clip.w, (UINT32)clip.h);
    return;
  }
  for (row = 0; row < clip.h; row++) {
    INT32     sy = area.y + (clip.y - y) + row;
    const UINT32 *srow = src->px + (UINT32)sy * src->stride +
                         (UINT32)(area.x + (clip.x - x));
    UINT32   *drow = dst->px + (UINT32)(clip.y + row) * dst->stride +
                     (UINT32)clip.x;
    INT32 i;

    for (i = 0; i < clip.w; i++) {
      drow[i] = nd_hw_pixel(dst, srow[i]);
    }
  }
}

/* `alpha` is uniform opacity for the copied region, not per-pixel source
 * alpha. The source rectangle is first restricted to its surface, then its
 * offset is translated through destination clipping so cropped edges still
 * read the matching source pixels. */
void nd_blit_alpha(nd_surface_t *dst, INT32 x, INT32 y,
                   const nd_surface_t *src, nd_rect_t area, UINT8 alpha) {
  nd_rect_t clip;
  INT32     row;

  if (dst->px == 0 || src->px == 0 || alpha == 0u) {
    return;
  }
  if (alpha == 255u) {
    nd_blit(dst, x, y, src, area);
    return;
  }
  area = nd_rect_intersect(area, nd_rect(0, 0, src->w, src->h));
  clip = nd_rect_intersect(nd_rect(x, y, area.w, area.h), dst->clip);
  if (nd_rect_empty(clip)) {
    return;
  }
  for (row = 0; row < clip.h; row++) {
    INT32     sy = area.y + (clip.y - y) + row;
    const UINT32 *srow = src->px + (UINT32)sy * src->stride +
                         (UINT32)(area.x + (clip.x - x));
    INT32     i;

    for (i = 0; i < clip.w; i++) {
      nd_span_blend_raw(dst, clip.x + i, clip.y + row, 1, srow[i], alpha);
    }
  }
}

/* ---- text ------------------------------------------------------------- */

/* Oblique text, the only slant this face can offer: the coverage bitmaps are
 * upright, and there is no second face to load. Every glyph is drawn one row
 * at a time, so leaning the text is a per-row x offset - the top row moves
 * right and the baseline stays put. One pixel every ND_TEXT_SLANT_ROWS rows
 * is a ~18 degree lean at 12 px: enough that a run of lower-case text reads
 * as italic in a screenshot at 1x (the first lean tried, one pixel in four
 * rows, came out as a single pixel and looked upright), and still narrow
 * enough that thin strokes stay apart. The offset is taken from the *bottom*
 * row so ascenders travel furthest and the baseline of a run stays aligned
 * with the upright text beside it.
 *
 * It is a drawing attribute only: advances and wrap widths stay upright, so
 * a slanted word occupies exactly the cell it did before and lines never
 * re-wrap when a page marks text italic. */
static UINT32 g_text_slant;

static INT32 slant_dx(UINT32 rows, UINT32 gy) {
  if (g_text_slant == 0u || rows == 0u || gy >= rows) {
    return 0;
  }
  return (INT32)((rows - 1u - gy) / ND_TEXT_SLANT_ROWS) * (INT32)g_text_slant;
}

/* Draw one ASCII glyph from the 5x7 table at (x,y), scaled. */
static void draw_ascii(nd_surface_t *s, INT32 x, INT32 y, UINT8 ch,
                       nd_color_t c, UINT32 scale) {
  const UINT8 *rows = nd_font_rows(ch);
  UINT32       gy;

  for (gy = 0; gy < ND_GLYPH_H; gy++) {
    UINT8  bits = rows[gy];
    UINT32 gx = 0;
    INT32  sx = x + slant_dx(ND_GLYPH_H, gy);

    /* One fill per run of set bits, not one per pixel: a glyph row is
     * usually a single run, so a line of text costs tens of fills. */
    while (gx < ND_GLYPH_W) {
      UINT32 start;

      while (gx < ND_GLYPH_W && (bits & (1u << (4u - gx))) == 0u) {
        gx++;
      }
      start = gx;
      while (gx < ND_GLYPH_W && (bits & (1u << (4u - gx))) != 0u) {
        gx++;
      }
      if (gx > start) {
        nd_fill_rect(s, nd_rect(sx + (INT32)start * (INT32)scale,
                                y + (INT32)gy * (INT32)scale,
                                (INT32)(gx - start) * (INT32)scale,
                                (INT32)scale),
                     c);
      }
    }
  }
}

/* Draw one Unicode glyph from the packed table: 16 rows of two bytes,
 * MSB leftmost, one fill per run. `wide` is 8 or 16 and only limits how
 * many columns are painted; the rows are always stored left-aligned. */
static void draw_uni_bits(nd_surface_t *s, INT32 x, INT32 y,
                          const UINT8 *rows, UINT32 wide, nd_color_t c,
                          UINT32 scale) {
  UINT32 gy;

  if (scale == 0u) {
    scale = 1u;
  }
  if (wide > ND_CJK_W) {
    wide = ND_CJK_W;
  }
  for (gy = 0; gy < ND_CJK_H; gy++) {
    UINT16 bits = (UINT16)(((UINT16)rows[gy * 2u] << 8) | rows[gy * 2u + 1u]);
    UINT32 gx = 0;
    INT32  sx = x + slant_dx(ND_CJK_H, gy);

    while (gx < wide) {
      UINT32 start;

      while (gx < wide && (bits & (UINT16)(1u << (15u - gx))) == 0u) {
        gx++;
      }
      start = gx;
      while (gx < wide && (bits & (UINT16)(1u << (15u - gx))) != 0u) {
        gx++;
      }
      if (gx > start) {
        nd_fill_rect(s, nd_rect(sx + (INT32)start * (INT32)scale,
                                y + (INT32)gy * (INT32)scale,
                                (INT32)(gx - start) * (INT32)scale,
                                (INT32)scale),
                     c);
      }
    }
  }
}

/* Draw one Unicode glyph from the 4-bit coverage map: the antialiased
 * sibling of draw_uni_bits. Each covered cell is blended at its coverage
 * level, so thin strokes and diagonal edges keep a soft edge instead of
 * snapping to a black-and-white staircase. */
/* `gray` holds px rows of px nibbles, already rasterised for the size the
 * text is drawn at; `blk` is how many screen pixels each coverage cell
 * covers (1 whenever the raster was produced at the final size). */
static void draw_uni_gray(nd_surface_t *s, INT32 x, INT32 y,
                          const UINT8 *gray, UINT32 px, UINT32 blk,
                          nd_color_t c) {
  UINT32 gy;
  UINT32 stride;

  if (px == 0u) {
    return;
  }
  if (blk == 0u) {
    blk = 1u;
  }
  stride = px;
  for (gy = 0; gy < px; gy++) {
    const UINT8 *row = &gray[gy * stride];
    UINT32       gx;
    INT32        sx = x + slant_dx(px, gy);

    for (gx = 0; gx < px; gx++) {
      UINT8 a = row[gx];

      if (a == 0u) {
        continue;
      }
      if (blk == 1u) {
        if (nd_visible(s, sx + (INT32)gx, y + (INT32)gy)) {
          nd_span_blend_raw(s, sx + (INT32)gx, y + (INT32)gy, 1, c, a);
        }
      } else {
        nd_blend_rect(s, nd_rect(sx + (INT32)gx * (INT32)blk,
                                 y + (INT32)gy * (INT32)blk, (INT32)blk,
                                 (INT32)blk),
                      c, a);
      }
    }
  }
}

void nd_text_limit(nd_surface_t *s, INT32 x, INT32 y, const char *text,
                   UINT32 max_px, nd_color_t c, UINT32 scale) {
  const char *p;
  INT32       cx = x;
  UINT32      cell;
  UINT32      prev_adv = 0;

  text = nd_lang_tr(text);
  if (text == 0 || s->px == 0) {
    return;
  }
  if (scale == 0u) {
    scale = 1u;
  }
  /* One cell height for the whole line, so ASCII glyphs and Unicode glyphs
   * share a bottom edge even though their ink boxes differ. */
  cell = nd_text_height(text, scale);

  p = text;
  while (*p != '\0') {
    UINT32 cp = nd_utf8_next(&p);
    UINT32 adv = nd_char_adv(cp, scale);
    INT32  gx = cx;

    if (max_px != 0u && (UINT32)(cx - x) + adv > max_px) {
      break; /* clip at a character boundary, never mid-glyph */
    }
    if (cp < 0x20u) {
      continue; /* control codes carry no shape and no advance */
    }
    /* Combining marks advance by zero and stack on the previous glyph,
     * which is how Unifont's 8x16/16x16 combining cells are designed. */
    if (adv == 0u && prev_adv != 0u) {
      gx = cx - (INT32)prev_adv;
    }
    /* Any glyph the loaded face covers is painted from its 4-bit coverage
     * map, ASCII included. The 5x7 cell below is only a fallback now: it
     * made digits and letters roughly half the height of the hanzi beside
     * them and left every edge a black-and-white staircase. */
    {
      UINT32       gpx = ND_CJK_W;
      UINT32       gblk = 1u;
      const UINT8 *gray = nd_glyph_gray(cp, scale, &gpx, &gblk);

      if (gray != 0) {
        draw_uni_gray(s, gx, y + (INT32)(cell - ND_CJK_H * scale), gray, gpx,
                      gblk, c);
        if (adv != 0u) {
          prev_adv = adv;
        }
        cx += (INT32)adv;
        continue;
      }
    }
    if (cp < 0x80u) {
      draw_ascii(s, gx, y + (INT32)(ND_BITMAP_ASCII_TOP * scale), (UINT8)cp, c,
                 scale);
    } else {
      UINT32       wide = 8u;
      const UINT8 *rows;

      rows = nd_glyph_find(cp, &wide);
      if (rows == 0) {
        UINT32 w = (adv != 0u) ? adv : wide * scale;

        /* Missing glyph: a hollow box keeps the layout honest and makes
         * the gap in the glyph set obvious instead of invisible. */
        nd_frame(s, nd_rect(gx + (INT32)scale,
                            y + (INT32)(cell - ND_CJK_H * scale) + (INT32)scale,
                            w - 2u * scale,
                            ND_CJK_H * scale - 2u * scale),
                 1, c);
      } else {
        draw_uni_bits(s, gx, y + (INT32)(cell - ND_CJK_H * scale), rows, wide,
                      c, scale);
      }
    }
    if (adv != 0u) {
      prev_adv = adv;
    }
    cx += (INT32)adv;
  }
}

void nd_text(nd_surface_t *s, INT32 x, INT32 y, const char *text, nd_color_t c,
             UINT32 scale) {
  nd_text_limit(s, x, y, text, 0, c, scale);
}

/* Oblique run: same metrics, same advances, leaning glyphs. `slant` is a
 * flag (0 upright, 1 oblique) rather than a free slope because the faces
 * this renderer can load have a single upright design; anything stronger
 * than one pixel per four rows breaks the 1-pixel strokes of the 12 px
 * face into a staircase. */
void nd_text_slant(nd_surface_t *s, INT32 x, INT32 y, const char *text,
                   nd_color_t c, UINT32 scale, UINT32 slant) {
  g_text_slant = (slant != 0u) ? 1u : 0u;
  nd_text_limit(s, x, y, text, 0, c, scale);
  g_text_slant = 0u;
}
