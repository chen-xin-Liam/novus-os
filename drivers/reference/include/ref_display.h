/**
 * Novus OS - display surface abstraction shared by the reference drivers.
 *
 * A surface is a linear framebuffer in one of the pixel encodings UEFI GOP
 * commonly exposes. Upper layers (console, GUI) draw on the surface without
 * knowing which controller or firmware mode produced it.
 */

#ifndef NOVUS_REF_DISPLAY_H
#define NOVUS_REF_DISPLAY_H

#include "ref_io.h"

typedef enum {
  REF_FMT_RGBX8  = 0,
  REF_FMT_BGRX8  = 1,
  REF_FMT_RGB8   = 2,
  REF_FMT_INDEX8 = 3
} ref_pixel_fmt_t;

typedef struct {
  UINT8 r;
  UINT8 g;
  UINT8 b;
  UINT8 a;
} ref_color_t;

typedef struct {
  UINT8 *pixels;
  UINT32 width;
  UINT32 height;
  UINT32 stride; /* bytes per scanline */
  UINT8  bpp;    /* bits per pixel */
  UINT8  format; /* ref_pixel_fmt_t */
  UINT8  palette[256u * 3u];
} ref_surface_t;

typedef struct {
  UINT32 x;
  UINT32 y;
  UINT32 w;
  UINT32 h;
} ref_rect_t;

BOOLEAN ref_surface_init(ref_surface_t *s, UINT8 *pixels, UINT32 width,
                         UINT32 height, UINT32 stride, UINT8 bpp,
                         UINT8 format);
BOOLEAN ref_surface_clip(const ref_surface_t *s, ref_rect_t *r);
VOID    ref_surface_put_pixel(ref_surface_t *s, UINT32 x, UINT32 y,
                              ref_color_t c);
VOID    ref_surface_fill(ref_surface_t *s, const ref_rect_t *r, ref_color_t c);
VOID    ref_surface_rect(ref_surface_t *s, const ref_rect_t *r, ref_color_t c);
VOID    ref_surface_blit(ref_surface_t *dst, const ref_rect_t *r,
                         const UINT8 *src_rgb, UINT32 src_stride);
VOID    ref_surface_scroll(ref_surface_t *s, UINT32 rows, ref_color_t bg);
VOID    ref_surface_draw_glyph(ref_surface_t *s, UINT32 x, UINT32 y,
                               const UINT8 glyph[16], ref_color_t fg,
                               ref_color_t bg);

#endif /* NOVUS_REF_DISPLAY_H */
