/**
 * Novus OS - ARM64 framebuffer drawing helpers.
 */
#include "gfx.h"
#include "gfx_font.h"

static UINT32 gfx_isqrt(UINT32 v) {
  UINT32 r = 0, bit = 1u << 30u;
  while (bit > v) {
    bit >>= 2u;
  }
  while (bit != 0u) {
    if (v >= r + bit) {
      v -= r + bit;
      r = (r >> 1u) + bit;
    } else {
      r >>= 1u;
    }
    bit >>= 2u;
  }
  return r;
}

void gfx_clear(ref_surface_t *s, ref_color_t c) {
  if (s != 0) {
    gfx_fill(s, 0, 0, (INT32)s->width, (INT32)s->height, c);
  }
}

void gfx_fill(ref_surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
              ref_color_t c) {
  ref_rect_t r;
  if (s == 0 || w <= 0 || h <= 0) {
    return;
  }
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > (INT32)s->width) {
    w = (INT32)s->width - x;
  }
  if (y + h > (INT32)s->height) {
    h = (INT32)s->height - y;
  }
  if (w <= 0 || h <= 0) {
    return;
  }
  r.x = (UINT32)x;
  r.y = (UINT32)y;
  r.w = (UINT32)w;
  r.h = (UINT32)h;
  ref_surface_fill(s, &r, c);
}

void gfx_frame(ref_surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
               INT32 thickness, ref_color_t c) {
  if (thickness <= 0 || w <= 0 || h <= 0) {
    return;
  }
  gfx_fill(s, x, y, w, thickness, c);
  gfx_fill(s, x, y + h - thickness, w, thickness, c);
  gfx_fill(s, x, y, thickness, h, c);
  gfx_fill(s, x + w - thickness, y, thickness, h, c);
}

void gfx_round_rect(ref_surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
                    INT32 radius, ref_color_t c) {
  INT32 i, inset;

  if (s == 0 || w <= 0 || h <= 0) {
    return;
  }
  if (radius <= 0) {
    gfx_fill(s, x, y, w, h, c);
    return;
  }
  if (radius > w / 2) {
    radius = w / 2;
  }
  if (radius > h / 2) {
    radius = h / 2;
  }
  if (radius <= 0) {
    gfx_fill(s, x, y, w, h, c);
    return;
  }
  for (i = 0; i < radius; i++) {
    UINT32 dy = (UINT32)(radius - 1 - i);
    UINT32 rr = (UINT32)radius;
    UINT32 inside = rr * rr - (dy * dy);
    inset = radius - (INT32)gfx_isqrt(inside);
    if (inset < 0) {
      inset = 0;
    }
    gfx_fill(s, x + inset, y + i, w - inset * 2, 1, c);
    gfx_fill(s, x + inset, y + h - 1 - i, w - inset * 2, 1, c);
  }
  gfx_fill(s, x, y + radius, w, h - radius * 2, c);
}

void gfx_gradient(ref_surface_t *s, INT32 y0, INT32 y1, ref_color_t top,
                  ref_color_t bottom) {
  INT32 y, h = y1 - y0;

  if (s == 0 || h <= 0) {
    return;
  }
  for (y = y0; y < y1; y++) {
    UINT32 t = (UINT32)((y - y0) * 256 / h);
    ref_color_t c;
    c.r = (UINT8)(((UINT32)top.r * (256u - t) + (UINT32)bottom.r * t) >> 8u);
    c.g = (UINT8)(((UINT32)top.g * (256u - t) + (UINT32)bottom.g * t) >> 8u);
    c.b = (UINT8)(((UINT32)top.b * (256u - t) + (UINT32)bottom.b * t) >> 8u);
    c.a = 255u;
    gfx_fill(s, 0, y, (INT32)s->width, 1, c);
  }
}

static void gfx_glyph(ref_surface_t *s, INT32 x, INT32 y, char ch,
                      ref_color_t c, UINT32 scale) {
  const UINT8 *rows;
  UINT32 row, col, sy, sx;
  UINT8 code = (UINT8)ch;

  if (code < 32u || code > 126u) {
    code = (UINT8)'?';
  }
  rows = g_arm64_font[code - 32u];
  if (scale == 0u) {
    scale = 1u;
  }
  for (row = 0u; row < 7u; row++) {
    UINT8 bits = rows[row];
    for (col = 0u; col < 5u; col++) {
      if ((bits & (UINT8)(0x10u >> col)) == 0u) {
        continue;
      }
      for (sy = 0u; sy < scale; sy++) {
        for (sx = 0u; sx < scale; sx++) {
          INT32 px = x + (INT32)(col * scale + sx);
          INT32 py = y + (INT32)(row * scale + sy);
          if (px >= 0 && py >= 0 && px < (INT32)s->width &&
              py < (INT32)s->height) {
            ref_surface_put_pixel(s, (UINT32)px, (UINT32)py, c);
          }
        }
      }
    }
  }
}

void gfx_text(ref_surface_t *s, INT32 x, INT32 y, const char *text,
              ref_color_t c, UINT32 scale) {
  INT32 cx = x;

  if (s == 0 || text == 0) {
    return;
  }
  if (scale == 0u) {
    scale = 1u;
  }
  while (*text != '\0') {
    if (*text == '\n') {
      cx = x;
      y += (INT32)(8u * scale);
    } else {
      gfx_glyph(s, cx, y, *text, c, scale);
      cx += (INT32)(6u * scale);
    }
    text++;
  }
}

UINT32 gfx_text_w(const char *text, UINT32 scale) {
  UINT32 n = 0, best = 0;

  if (text == 0) {
    return 0;
  }
  if (scale == 0u) {
    scale = 1u;
  }
  while (*text != '\0') {
    if (*text == '\n') {
      if (n > best) {
        best = n;
      }
      n = 0;
    } else {
      n += 6u;
    }
    text++;
  }
  if (n > best) {
    best = n;
  }
  return best * scale;
}

UINT32 gfx_text_h(UINT32 scale) {
  if (scale == 0u) {
    scale = 1u;
  }
  return 8u * scale;
}

void gfx_text_center(ref_surface_t *s, INT32 cx, INT32 y, const char *text,
                     ref_color_t c, UINT32 scale) {
  UINT32 w = gfx_text_w(text, scale);
  gfx_text(s, cx - (INT32)(w / 2u), y, text, c, scale);
}
