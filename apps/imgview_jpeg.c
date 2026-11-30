/* Build the shared codec into imgview, with a fixed ring-3 work buffer. */
#include <stddef.h>
#define kmalloc jpeg_scratch_alloc
#define kfree jpeg_scratch_free
#define kputs jpeg_debug
#include "../graphics/nd_jpeg.c"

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

int imgview_decode(const UINT8 *file, UINT32 len, UINT8 *work, UINT32 work_size,
                   UINT32 *pixels, UINT32 pixel_cap, UINT32 dims[2]) {
  nd_surface_t image = {0};
  int w, h, scale = 1;
  if (nd_jpeg_size(file, len, &w, &h) != 0 || w <= 0 || h <= 0 ||
      w > 4096 || h > 4096) return -1;
  while (scale < 8 && (UINT64)((w + scale - 1) / scale) *
                       ((h + scale - 1) / scale) > pixel_cap) {
    scale *= 2;
  }
  scratch = work;
  capacity = work_size;
  used = 0u;
  if (nd_jpeg_decode(file, len, scale, &image) != 0 ||
      (UINT64)image.w * (UINT64)image.h > pixel_cap) return -1;
  memcpy(pixels, image.px, (UINTN)image.w * (UINTN)image.h * sizeof(UINT32));
  dims[0] = (UINT32)image.w;
  dims[1] = (UINT32)image.h;
  return 0;
}
