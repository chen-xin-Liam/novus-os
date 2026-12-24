/**
 * Novus OS - host shim for the display regression suite.
 *
 * The suite draws into surfaces it creates itself and checks the pixels.
 * What it cannot have on a desktop is the pieces of the real display stack
 * that assume hardware or a mounted volume:
 *
 *   - nd_screen()/nd_canvas() come from graphics/nd_hal.c, which programs the
 *     framebuffer and walks PCI. There is no glass attached here, so both
 *     report "none" and the UI scale falls back to its reference width, which
 *     is what the pixel assertions were written against.
 *   - gpu2d_*() come from drivers/gpu/drm/gpu2d.c, which pulls in the Intel command
 *     streamer. The software backend below is the same algorithm (one word
 *     per pixel, 64-bit pair stores when the row is aligned), so the pixels
 *     the suite compares are the pixels the kernel would produce with no GPU.
 *   - novusfs_dir_readdir() comes from fs/novusfs/dir.c. This volume has no
 *     font directory, so the TTF loader finds no candidate and the built-in
 *     bitmap font stays in use; the suite checks both paths.
 */

#include "kernel.h"
#include "nd.h"
#include "gpu2d.h"
#include "novusfs.h"

/* ---- no glass attached ------------------------------------------------ */

nd_surface_t *nd_screen(void) { return 0; }

nd_surface_t *nd_canvas(void) { return 0; }

int nd_canvas_buffered(void) { return 0; }

/* ---- the 2D seam with the software backend ---------------------------- */

void gpu2d_fill_span(UINT32 *row, UINT32 count, UINT32 hw) {
  UINT64 pair = ((UINT64)hw << 32) | (UINT64)hw;
  UINT32 n;

  if (row == 0 || count == 0u) {
    return;
  }
  if (((UINTN)row & 7u) == 0u && count >= 2u) {
    UINT64 *p = (UINT64 *)row;
    UINT32 pairs = count >> 1;

    n = pairs;
    while (n-- > 0u) {
      *p++ = pair;
    }
    if ((count & 1u) != 0u) {
      row[count - 1u] = hw;
    }
    return;
  }
  n = count;
  while (n-- > 0u) {
    *row++ = hw;
  }
}

void gpu2d_copy_row(UINT32 *dst, const UINT32 *src, UINT32 count) {
  if (dst == 0 || src == 0) {
    return;
  }
  while (count-- > 0u) {
    *dst++ = *src++;
  }
}

void gpu2d_blit(UINT32 *dst, UINT32 dstride, const UINT32 *src, UINT32 sstride,
                UINT32 w, UINT32 h) {
  UINT32 y;

  if (dst == 0 || src == 0) {
    return;
  }
  for (y = 0u; y < h; y++) {
    gpu2d_copy_row(dst + (UINTN)y * dstride, src + (UINTN)y * sstride, w);
  }
}

UINT64 gpu2d_span_count(void) { return 0; }

UINT64 gpu2d_blit_count(void) { return 0; }

/* ---- a volume with no font directory ---------------------------------- */

int novusfs_dir_readdir(novusfs_fs_t *fs, UINT32 dir_ino,
                        novusfs_readdir_cb cb, void *ctx) {
  (void)fs;
  (void)dir_ino;
  (void)cb;
  (void)ctx;
  return 0;
}
