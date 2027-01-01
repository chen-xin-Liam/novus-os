/**
 * Novus OS - ARM64 framebuffer primitives and 5x7 text renderer.
 *
 * Draws on the reference display surface (drivers/reference/include/
 * ref_display.h), which is already compiled for AArch64 and wraps the GOP
 * linear framebuffer with pixel-format conversion and clipping.
 */
#ifndef NOVUS_ARM64_PORT_GFX_H
#define NOVUS_ARM64_PORT_GFX_H

#include "uefi.h"
#include "ref_display.h"

static inline ref_color_t gfx_rgb(UINT8 r, UINT8 g, UINT8 b) {
  ref_color_t c;
  c.r = r;
  c.g = g;
  c.b = b;
  c.a = 255u;
  return c;
}

void gfx_clear(ref_surface_t *s, ref_color_t c);
void gfx_fill(ref_surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
              ref_color_t c);
void gfx_frame(ref_surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
               INT32 thickness, ref_color_t c);
void gfx_round_rect(ref_surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
                    INT32 radius, ref_color_t c);
void gfx_gradient(ref_surface_t *s, INT32 y0, INT32 y1, ref_color_t top,
                  ref_color_t bottom);
void gfx_text(ref_surface_t *s, INT32 x, INT32 y, const char *text,
              ref_color_t c, UINT32 scale);
UINT32 gfx_text_w(const char *text, UINT32 scale);
UINT32 gfx_text_h(UINT32 scale);
void gfx_text_center(ref_surface_t *s, INT32 cx, INT32 y, const char *text,
                     ref_color_t c, UINT32 scale);

#endif /* NOVUS_ARM64_PORT_GFX_H */
