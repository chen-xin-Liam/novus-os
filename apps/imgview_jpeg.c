/* Build the shared codec into imgview, with a fixed ring-3 work buffer. */
#include <stddef.h>
#define kmalloc jpeg_scratch_alloc
#define kfree jpeg_scratch_free
#define kputs jpeg_debug
#include "../graphics/nd_jpeg.c"

/* The surface the window can actually show. apps/src/bin/imgview.rs creates
 * a 512x348 client area and puts the picture at y=28, so 512x320 is the
 * largest image that lands inside the window instead of running under the
 * taskbar. */
#define IMGVIEW_BOX_W 512
#define IMGVIEW_BOX_H 320

/* Pixels one decode may produce inside the 2 MiB scratch bank. A surface
 * costs 4 bytes per pixel, and in the worst sampling (4:4:4) the three
 * component planes add one byte each, so 5 bytes per decoded pixel:
 * 512x512 = 262,144 pixels = 1.75 MiB, which still fits. This is exactly
 * where a 4096x4096 photo lands at the decoder's 1/8 scale. */
#define IMGVIEW_DECODE_PX (512u * 512u)

static UINT8 *scratch;
static UINT32 capacity;
static UINT32 used;

void *jpeg_scratch_alloc(UINT64 size) {
  UINT32 at = (used + 15u) & ~15u;
  UINT8 *p;
  if (at > capacity || size > capacity - at) return NULL;
  p = scratch + at;
  used = at + (UINT32)size;
  memset(p, 0, (UINTN)size);
  return p;
}

void jpeg_scratch_free(void *ptr) { (void)ptr; }
void jpeg_debug(const char *message) { (void)message; }

int nd_surface_create(nd_surface_t *out, INT32 w, INT32 h) {
  if (w <= 0 || h <= 0) return -1;
  out->px = jpeg_scratch_alloc((UINT64)w * (UINT64)h * sizeof(UINT32));
  if (out->px == NULL) return -1;
  out->w = w;
  out->h = h;
  out->stride = (UINT32)w;
  return 0;
}

/* Largest size inside `bw` x `bh` with the aspect ratio of `sw` x `sh`,
 * rounding down so the result never pokes out of the window. Returns -1 for
 * a degenerate input rather than dividing by zero. */
int imgview_fit_dims(int sw, int sh, UINT32 *dw, UINT32 *dh) {
  UINT64 by_height;

  if (sw <= 0 || sh <= 0 || dw == NULL || dh == NULL) return -1;
  if (sw <= IMGVIEW_BOX_W && sh <= IMGVIEW_BOX_H) {
    *dw = (UINT32)sw;
    *dh = (UINT32)sh;
    return 0;
  }
  /* Which side binds: sw/bw > sh/bh  <=>  sw*bh > sh*bw, in integers. */
  by_height = (UINT64)sh * IMGVIEW_BOX_W;
  if ((UINT64)sw * IMGVIEW_BOX_H <= by_height) {
    *dh = IMGVIEW_BOX_H;
    *dw = (UINT32)((UINT64)sw * IMGVIEW_BOX_H / sh);
  } else {
    *dw = IMGVIEW_BOX_W;
    *dh = (UINT32)((UINT64)sh * IMGVIEW_BOX_W / sw);
  }
  if (*dw == 0u) *dw = 1u;
  if (*dh == 0u) *dh = 1u;
  if (*dw > IMGVIEW_BOX_W) *dw = IMGVIEW_BOX_W;
  if (*dh > IMGVIEW_BOX_H) *dh = IMGVIEW_BOX_H;
  return 0;
}

/* Area-average `src` down to `dw` x `dh`. Every destination pixel averages
 * the source rectangle it covers, so a photo that is only slightly bigger
 * than the window keeps its colours instead of dropping every other row;
 * only ever called with a destination smaller than the source. */
static void imgview_resample(const nd_surface_t *src, UINT32 *dst, UINT32 dw,
                             UINT32 dh) {
  UINT32 dx, dy;

  for (dy = 0; dy < dh; dy++) {
    UINT32 sy0 = (UINT32)((UINT64)dy * (UINT64)src->h / dh);
    UINT32 sy1 = (UINT32)((UINT64)(dy + 1u) * (UINT64)src->h / dh);
    UINT32 sy;

    if (sy1 <= sy0) sy1 = sy0 + 1u;
    if (sy1 > (UINT32)src->h) sy1 = (UINT32)src->h;
    for (dx = 0; dx < dw; dx++) {
      UINT32 sx0 = (UINT32)((UINT64)dx * (UINT64)src->w / dw);
      UINT32 sx1 = (UINT32)((UINT64)(dx + 1u) * (UINT64)src->w / dw);
      UINT32 sx, n = 0u;
      UINT32 r = 0u, g = 0u, b = 0u;

      if (sx1 <= sx0) sx1 = sx0 + 1u;
      if (sx1 > (UINT32)src->w) sx1 = (UINT32)src->w;
      for (sy = sy0; sy < sy1; sy++) {
        const UINT32 *row = src->px + (UINT64)sy * (UINT32)src->stride;

        for (sx = sx0; sx < sx1; sx++) {
          UINT32 p = row[sx];

          r += (p >> 16) & 0xFFu;
          g += (p >> 8) & 0xFFu;
          b += p & 0xFFu;
          n++;
        }
      }
      r = (r + n / 2u) / n;
      g = (g + n / 2u) / n;
      b = (b + n / 2u) / n;
      dst[(UINT64)dy * dw + dx] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
  }
}

int imgview_decode(const UINT8 *file, UINT32 len, UINT8 *work, UINT32 work_size,
                   UINT32 *pixels, UINT32 pixel_cap, UINT32 dims[2]) {
  nd_surface_t image = {0};
  int w, h, scale = 1;
  if (nd_jpeg_size(file, len, &w, &h) != 0 || w <= 0 || h <= 0 ||
      w > 4096 || h > 4096) return -1;
  /* Shrink with the decoder's own IDCT while that is enough to fit the
   * scratch bank, then resample the rest of the way: refusing a 12 MP photo
   * because 1/8 of it is still above the window budget left every phone
   * camera unusable. */
  while (scale < 8 && (UINT64)((w + scale - 1) / scale) *
                       ((h + scale - 1) / scale) > IMGVIEW_DECODE_PX) {
    scale *= 2;
  }
  scratch = work;
  capacity = work_size;
  used = 0u;
  if (nd_jpeg_decode(file, len, scale, &image) != 0) return -1;
  if ((UINT64)image.w * (UINT64)image.h <= pixel_cap) {
    memcpy(pixels, image.px, (UINTN)image.w * (UINTN)image.h * sizeof(UINT32));
    dims[0] = (UINT32)image.w;
    dims[1] = (UINT32)image.h;
    return 0;
  }
  {
    UINT32 dw = 0u, dh = 0u;

    if (imgview_fit_dims(image.w, image.h, &dw, &dh) != 0) return -1;
    if ((UINT64)dw * (UINT64)dh > pixel_cap) return -1;
    imgview_resample(&image, pixels, dw, dh);
    dims[0] = dw;
    dims[1] = dh;
  }
  return 0;
}
