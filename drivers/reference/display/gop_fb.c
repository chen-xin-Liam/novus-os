/**
 * Novus OS - UEFI GOP framebuffer adapter (clean-room implementation).
 *
 * Direct linear framebuffer access only: validates the mode's pixel format,
 * derives the real scanline stride from PixelsPerScanLine, and hands a
 * ref_surface_t to the Novus console/GUI layer.
 */

#include "gop_fb.h"

ref_status_t ref_gop_pick_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                               UINT32 want_w, UINT32 want_h, UINT32 *out_mode) {
  UINT32 i, best = 0xFFFFFFFFu;
  UINT64 best_score = ~0ULL;

  if (!gop || !gop->Mode || !gop->QueryMode || !out_mode) {
    return REF_ERR_INVAL;
  }
  for (i = 0; i < gop->Mode->MaxMode; ++i) {
    UINTN                                 size = 0;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
    UINT64                                score;
    UINT32                                dw, dh;
    if (gop->QueryMode(gop, i, &size, &info) != 0 || !info)
      continue;
    if (info->PixelFormat == PixelBltOnly ||
        info->PixelFormat >= PixelFormatMax ||
        info->HorizontalResolution == 0u || info->VerticalResolution == 0u) {
      continue;
    }
    dw = (info->HorizontalResolution > want_w)
           ? (info->HorizontalResolution - want_w)
           : (want_w - info->HorizontalResolution);
    dh = (info->VerticalResolution > want_h)
           ? (info->VerticalResolution - want_h)
           : (want_h - info->VerticalResolution);
    /* Prefer exact matches, then small area and small geometry delta. */
    score = ((UINT64)dw + (UINT64)dh) * 1000000ULL +
            (UINT64)info->HorizontalResolution *
              (UINT64)info->VerticalResolution;
    if (score < best_score) {
      best_score = score;
      best       = i;
    }
  }
  if (best == 0xFFFFFFFFu)
    return REF_ERR_NODEV;
  *out_mode = best;
  return REF_OK;
}

ref_status_t ref_gop_attach(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, UINT32 mode,
                            UINT8 *fb_base, ref_surface_t *out) {
  UINTN                                 size = 0;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
  UINT8                                 format, bpp;
  UINT32                                stride;
  UINT64                                needed;

  if (!gop || !gop->Mode || !gop->QueryMode || !gop->SetMode || !out) {
    return REF_ERR_INVAL;
  }
  if (mode >= gop->Mode->MaxMode)
    return REF_ERR_INVAL;
  if (gop->QueryMode(gop, mode, &size, &info) != 0 || !info) {
    return REF_ERR_IO;
  }
  switch (info->PixelFormat) {
  case PixelRedGreenBlueReserved8BitPerColor:
    format = REF_FMT_RGBX8;
    bpp    = 32u;
    break;
  case PixelBlueGreenRedReserved8BitPerColor:
    format = REF_FMT_BGRX8;
    bpp    = 32u;
    break;
  default:
    return REF_ERR_NODEV; /* BitMask / BltOnly need a different path */
  }
  if (gop->SetMode(gop, mode) != 0)
    return REF_ERR_IO;
  if (!fb_base)
    fb_base = (UINT8 *)(UINTN)gop->Mode->FrameBufferBase;
  if (!fb_base)
    return REF_ERR_NODEV;

  stride = info->PixelsPerScanLine * (bpp / 8u);
  needed = (UINT64)stride * (UINT64)info->VerticalResolution;
  if (gop->Mode->FrameBufferSize != 0u &&
      needed > (UINT64)gop->Mode->FrameBufferSize) {
    return REF_ERR_NOMEM;
  }
  return ref_surface_init(out, fb_base, info->HorizontalResolution,
                          info->VerticalResolution, stride, bpp, format)
           ? REF_OK
           : REF_ERR_INVAL;
}

VOID ref_gop_present(const ref_surface_t *s, const ref_rect_t *dirty,
                     ref_gop_flush_t flush, VOID *ctx) {
  ref_rect_t box;
  if (!s || !dirty || !flush)
    return;
  box = *dirty;
  if (!ref_surface_clip(s, &box))
    return;
  flush(box.x, box.y, box.w, box.h, ctx);
}
