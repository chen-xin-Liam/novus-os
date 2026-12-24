/**
 * Novus OS - software framebuffer primitives (clean-room implementation).
 *
 * All drawing is bounded by the surface geometry; clipping happens before
 * any pixel write so bogus rectangles cannot corrupt adjacent scanlines.
 */

#include "ref_display.h"

static UINT32 pack_color(const ref_surface_t *s, ref_color_t c) {
  switch (s->format) {
  case REF_FMT_BGRX8:
    return ((UINT32)c.b) | ((UINT32)c.g << 8) | ((UINT32)c.r << 16);
  case REF_FMT_RGB8:
  case REF_FMT_INDEX8:
    return ((UINT32)c.r << 16) | ((UINT32)c.g << 8) | ((UINT32)c.b);
  case REF_FMT_RGBX8:
  default:
    return ((UINT32)c.r) | ((UINT32)c.g << 8) | ((UINT32)c.b << 16);
  }
}

BOOLEAN ref_surface_init(ref_surface_t *s, UINT8 *pixels, UINT32 width,
                         UINT32 height, UINT32 stride, UINT8 bpp,
                         UINT8 format) {
  if (!s || !pixels || width == 0u || height == 0u || stride == 0u) {
    return FALSE;
  }
  if (bpp != 24u && bpp != 32u)
    return FALSE;
  if (format > REF_FMT_INDEX8)
    return FALSE;
  if (stride < (width * bpp) / 8u)
    return FALSE;
  *s        = (ref_surface_t){0};
  s->pixels = pixels;
  s->width  = width;
  s->height = height;
  s->stride = stride;
  s->bpp    = bpp;
  s->format = format;
  return TRUE;
}

BOOLEAN ref_surface_clip(const ref_surface_t *s, ref_rect_t *r) {
  UINT32 x2, y2;
  if (!s || !r || r->w == 0u || r->h == 0u)
    return FALSE;
  if (r->x >= s->width || r->y >= s->height)
    return FALSE;
  x2   = (r->x + r->w < s->width) ? (r->x + r->w) : s->width;
  y2   = (r->y + r->h < s->height) ? (r->y + r->h) : s->height;
  r->w = x2 - r->x;
  r->h = y2 - r->y;
  return r->w > 0u && r->h > 0u;
}

VOID ref_surface_put_pixel(ref_surface_t *s, UINT32 x, UINT32 y,
                           ref_color_t c) {
  UINT32 packed;
  UINT8 *p;
  if (!s || !s->pixels || x >= s->width || y >= s->height)
    return;
  packed = pack_color(s, c);
  p      = s->pixels + (UINT64)y * s->stride + (UINT64)x * (s->bpp / 8u);
  p[0]   = (UINT8)(packed & 0xFFu);
  p[1]   = (UINT8)((packed >> 8) & 0xFFu);
  p[2]   = (UINT8)((packed >> 16) & 0xFFu);
  if (s->bpp == 32u)
    p[3] = c.a;
}

VOID ref_surface_fill(ref_surface_t *s, const ref_rect_t *r, ref_color_t c) {
  ref_rect_t box;
  UINT32     packed, y, x;
  UINT8     *row;
  if (!s || !r)
    return;
  box = *r;
  if (!ref_surface_clip(s, &box))
    return;
  packed = pack_color(s, c);
  for (y = 0; y < box.h; ++y) {
    row = s->pixels + (UINT64)(box.y + y) * s->stride +
          (UINT64)box.x * (s->bpp / 8u);
    for (x = 0; x < box.w; ++x) {
      UINT8 *p = row + (UINT64)x * (s->bpp / 8u);
      p[0]     = (UINT8)(packed & 0xFFu);
      p[1]     = (UINT8)((packed >> 8) & 0xFFu);
      p[2]     = (UINT8)((packed >> 16) & 0xFFu);
      if (s->bpp == 32u)
        p[3] = c.a;
    }
  }
}

VOID ref_surface_rect(ref_surface_t *s, const ref_rect_t *r, ref_color_t c) {
  ref_rect_t box;
  if (!s || !r)
    return;
  box = *r;
  if (!ref_surface_clip(s, &box))
    return;
  {
    ref_rect_t top    = {box.x, box.y, box.w, 1u};
    ref_rect_t bottom = {box.x, box.y + box.h - 1u, box.w, 1u};
    ref_rect_t left   = {box.x, box.y, 1u, box.h};
    ref_rect_t right  = {box.x + box.w - 1u, box.y, 1u, box.h};
    ref_surface_fill(s, &top, c);
    ref_surface_fill(s, &bottom, c);
    ref_surface_fill(s, &left, c);
    ref_surface_fill(s, &right, c);
  }
}

VOID ref_surface_blit(ref_surface_t *dst, const ref_rect_t *r,
                      const UINT8 *src_rgb, UINT32 src_stride) {
  ref_rect_t box;
  UINT32     y, x;
  if (!dst || !r || !src_rgb)
    return;
  box = *r;
  if (!ref_surface_clip(dst, &box))
    return;
  for (y = 0; y < box.h; ++y) {
    const UINT8 *src = src_rgb + (UINT64)(box.y + y) * src_stride +
                       (UINT64)box.x * 3u;
    for (x = 0; x < box.w; ++x) {
      ref_color_t c = {src[x * 3u], src[x * 3u + 1u], src[x * 3u + 2u], 0xFFu};
      ref_surface_put_pixel(dst, box.x + x, box.y + y, c);
    }
  }
}

VOID ref_surface_scroll(ref_surface_t *s, UINT32 rows, ref_color_t bg) {
  ref_rect_t all;
  UINT32     y, b;
  if (!s || rows == 0u || rows >= s->height)
    return;
  for (y = rows; y < s->height; ++y) {
    UINT8       *dst = s->pixels + (UINT64)(y - rows) * s->stride;
    const UINT8 *src = s->pixels + (UINT64)y * s->stride;
    for (b = 0; b < s->stride; ++b)
      dst[b] = src[b];
  }
  all.x = 0;
  all.y = s->height - rows;
  all.w = s->width;
  all.h = rows;
  ref_surface_fill(s, &all, bg);
}

VOID ref_surface_draw_glyph(ref_surface_t *s, UINT32 x, UINT32 y,
                            const UINT8 glyph[16], ref_color_t fg,
                            ref_color_t bg) {
  UINT32 row, col;
  if (!s || !glyph)
    return;
  for (row = 0; row < 16u; ++row) {
    for (col = 0; col < 8u; ++col) {
      BOOLEAN lit = (glyph[row] & (0x80u >> col)) != 0u;
      ref_surface_put_pixel(s, x + col, y + row, lit ? fg : bg);
    }
  }
}
