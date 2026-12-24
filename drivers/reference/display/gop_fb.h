/**
 * Novus OS - UEFI GOP framebuffer reference adapter.
 *
 * Uses Novus's own uefi.h GOP declarations and binds a selected mode to the
 * Novus display surface model. It is deliberately independent of the
 * firmware's Blt() service so the kernel can draw directly after
 * ExitBootServices.
 */

#ifndef NOVUS_REF_GOP_FB_H
#define NOVUS_REF_GOP_FB_H

#include "uefi.h"
#include "ref_display.h"

typedef VOID (*ref_gop_flush_t)(UINT32 x, UINT32 y, UINT32 w, UINT32 h,
                                VOID *ctx);

/* Find the mode closest to the requested resolution (exact match wins). */
ref_status_t ref_gop_pick_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                               UINT32 want_w, UINT32 want_h, UINT32 *out_mode);
/* Set the mode and bind the firmware framebuffer to a Novus surface. */
ref_status_t ref_gop_attach(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, UINT32 mode,
                            UINT8 *fb_base, ref_surface_t *out);
/* Flush a dirty rectangle through a caller-provided presentation hook. */
VOID ref_gop_present(const ref_surface_t *s, const ref_rect_t *dirty,
                     ref_gop_flush_t flush, VOID *ctx);

#endif /* NOVUS_REF_GOP_FB_H */
