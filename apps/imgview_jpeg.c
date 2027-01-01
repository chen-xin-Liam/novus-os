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

/* ---- EXIF orientation -------------------------------------------------
 * A phone stores the frame the sensor read and records how the holder was
 * turned: the bytes of a portrait shot are laid out landscape with an
 * orientation tag, and every viewer on every other platform honours it.
 * Ignoring it shows the photo on its side (the file manager hands us the
 * JPEG, we display its storage order). 1 is "as stored"; 2..8 are mirrors
 * and quarter turns, and 5..8 swap width and height.
 *
 * The parser is deliberately total: any malformed APP1, a tag of the wrong
 * type, an out-of-range IFD offset or an orientation outside 1..8 leaves
 * the picture at 1 instead of failing the decode - a broken EXIF block must
 * not cost the user their photo. */
static UINT32 exif_rd16(const UINT8 *p, int be) {
  if (be) {
    return ((UINT32)p[0] << 8) | (UINT32)p[1];
  }
  return ((UINT32)p[1] << 8) | (UINT32)p[0];
}

static UINT32 exif_rd32(const UINT8 *p, int be) {
  if (be) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
  }
  return ((UINT32)p[3] << 24) | ((UINT32)p[2] << 16) |
         ((UINT32)p[1] << 8) | (UINT32)p[0];
}

/* TIFF block of an Exif APP1 segment, tag 0x0112. Returns 0 when absent or
 * malformed, otherwise the orientation (1..8). */
static int exif_orientation_tiff(const UINT8 *t, UINT32 len) {
  int    be;
  UINT32 ifd, entries, i;

  if (t == NULL || len < 8u) return 0;
  if (t[0] == 'I' && t[1] == 'I') {
    be = 0;
  } else if (t[0] == 'M' && t[1] == 'M') {
    be = 1;
  } else {
    return 0;
  }
  if (exif_rd16(t + 2u, be) != 42u) return 0;
  ifd = exif_rd32(t + 4u, be);
  if (ifd > len - 2u) return 0;
  entries = exif_rd16(t + ifd, be);
  /* Every entry is 12 bytes and they all have to live inside the block. */
  if (entries > (len - ifd - 2u) / 12u) return 0;
  for (i = 0; i < entries; i++) {
    const UINT8 *e = t + ifd + 2u + i * 12u;

    if (exif_rd16(e, be) != 0x0112u) continue;
    /* Exif 2.3 says SHORT, count 1. Anything else is not something this
     * field may be interpreted from. */
    if (exif_rd16(e + 2u, be) != 3u) return 0;
    if (exif_rd32(e + 4u, be) < 1u) return 0;
    {
      UINT32 value = exif_rd16(e + 8u, be);

      return (value >= 1u && value <= 8u) ? (int)value : 0;
    }
  }
  return 0;
}

/* Orientation of `file`, 1 when the stream carries none (or cannot be
 * trusted). Only segments before the first scan are read. */
int imgview_orientation(const UINT8 *file, UINT32 len) {
  UINT32 pos;

  if (file == NULL || len < 4u || file[0] != 0xFFu || file[1] != 0xD8u) {
    return 1;
  }
  pos = 2u;
  while (pos + 4u <= len) {
    UINT32 seglen;
    UINT8  marker;

    if (file[pos] != 0xFFu) return 1;
    marker = file[pos + 1u];
    if (marker == 0xFFu || marker == 0x01u || marker == 0xD8u ||
        (marker >= 0xD0u && marker <= 0xD7u)) {
      pos += 2u; /* fill byte or a marker without a length field */
      continue;
    }
    if (marker == 0xD9u || marker == 0xDAu) return 1; /* EOI / start of scan */
    seglen = exif_rd16(file + pos + 2u, 1);
    if (seglen < 2u || seglen > len - pos - 2u) return 1;
    if (marker == 0xE1u && seglen >= 8u &&
        file[pos + 4u] == 'E' && file[pos + 5u] == 'x' &&
        file[pos + 6u] == 'i' && file[pos + 7u] == 'f' &&
        file[pos + 8u] == 0u && file[pos + 9u] == 0u) {
      int o = exif_orientation_tiff(file + pos + 10u, seglen - 8u);

      /* The first Exif block is the one that counts; an XMP packet in an
       * earlier APP1 does not match the signature and is skipped. */
      return (o != 0) ? o : 1;
    }
    pos += 2u + seglen;
  }
  return 1;
}

/* Dimensions the user should see for a stored `sw` x `sh` image. 5..8 are
 * quarter turns, so the axes swap. */
int imgview_display_dims(int sw, int sh, int orientation, UINT32 *dw,
                         UINT32 *dh) {
  if (sw <= 0 || sh <= 0 || dw == NULL || dh == NULL) return -1;
  if (orientation >= 5 && orientation <= 8) {
    *dw = (UINT32)sh;
    *dh = (UINT32)sw;
  } else {
    *dw = (UINT32)sw;
    *dh = (UINT32)sh;
  }
  return 0;
}

/* Area-average `src` into `dw` x `dh`, placing the stored pixels the way
 * `orientation` says they were seen. Every destination pixel averages the
 * source rectangle it covers, so a photo that is only slightly bigger than
 * the window keeps its colours instead of dropping every other row. Each
 * orientation maps an axis-aligned destination rectangle onto an
 * axis-aligned source rectangle, so the rotation costs no temporary buffer
 * (the 2 MiB scratch bank is already holding the decoded image). */
void imgview_emit(const nd_surface_t *src, UINT32 *dst, UINT32 dw, UINT32 dh,
                  int orientation) {
  UINT32 W, H, DW, DH, dx, dy;

  if (src == NULL || dst == NULL || src->px == NULL) return;
  if (dw == 0u || dh == 0u || src->w <= 0 || src->h <= 0) return;
  W = (UINT32)src->w;
  H = (UINT32)src->h;
  if (orientation < 1 || orientation > 8) orientation = 1;
  if (orientation >= 5) {
    DW = H;
    DH = W;
  } else {
    DW = W;
    DH = H;
  }

  for (dy = 0; dy < dh; dy++) {
    UINT32 ay0 = (UINT32)((UINT64)dy * (UINT64)DH / dh);
    UINT32 ay1 = (UINT32)((UINT64)(dy + 1u) * (UINT64)DH / dh);

    if (ay0 >= DH) ay0 = DH - 1u;
    if (ay1 <= ay0) ay1 = ay0 + 1u;
    if (ay1 > DH) ay1 = DH;
    for (dx = 0; dx < dw; dx++) {
      UINT32 ax0 = (UINT32)((UINT64)dx * (UINT64)DW / dw);
      UINT32 ax1 = (UINT32)((UINT64)(dx + 1u) * (UINT64)DW / dw);
      UINT32 sx0 = 0u, sx1 = W, sy0 = 0u, sy1 = H;
      UINT32 sx, sy, n = 0u;
      UINT32 r = 0u, g = 0u, b = 0u;

      if (ax0 >= DW) ax0 = DW - 1u;
      if (ax1 <= ax0) ax1 = ax0 + 1u;
      if (ax1 > DW) ax1 = DW;
      switch (orientation) {
      case 2: /* mirror horizontal */
        sx0 = W - ax1; sx1 = W - ax0; sy0 = ay0; sy1 = ay1;
        break;
      case 3: /* rotate 180 */
        sx0 = W - ax1; sx1 = W - ax0; sy0 = H - ay1; sy1 = H - ay0;
        break;
      case 4: /* mirror vertical */
        sx0 = ax0; sx1 = ax1; sy0 = H - ay1; sy1 = H - ay0;
        break;
      case 5: /* transpose: display(x,y) = src(y,x) */
        sx0 = ay0; sx1 = ay1; sy0 = ax0; sy1 = ax1;
        break;
      case 6: /* rotate 90 clockwise: src(y, H-1-x) */
        sx0 = ay0; sx1 = ay1; sy0 = H - ax1; sy1 = H - ax0;
        break;
      case 7: /* transverse: src(W-1-y, H-1-x) */
        sx0 = W - ay1; sx1 = W - ay0; sy0 = H - ax1; sy1 = H - ax0;
        break;
      case 8: /* rotate 90 counter-clockwise: src(W-1-y, x) */
        sx0 = W - ay1; sx1 = W - ay0; sy0 = ax0; sy1 = ax1;
        break;
      default: /* 1: as stored */
        sx0 = ax0; sx1 = ax1; sy0 = ay0; sy1 = ay1;
        break;
      }
      if (sx1 > W) sx1 = W;
      if (sy1 > H) sy1 = H;
      if (sx0 >= sx1) sx0 = (sx1 > 0u) ? sx1 - 1u : 0u;
      if (sy0 >= sy1) sy0 = (sy1 > 0u) ? sy1 - 1u : 0u;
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

/* Image decoders: GIF, PNG, BMP, PNM, TGA, QOI and the MJPEG/AVI scanner.
 * They share the fit geometry (imgview_fit_dims) and the scratch bank, so
 * they are included into this single translation unit. */
#include "imgview_gif.c"
#include "imgview_png.c"
#include "imgview_bmp.c"
#include "imgview_pnm.c"
#include "imgview_tga.c"
#include "imgview_qoi.c"
#include "imgview_ico.c"
#include "imgview_avi.c"

#define IMGVIEW_FMT_UNKNOWN 0u
#define IMGVIEW_FMT_JPEG 1u
#define IMGVIEW_FMT_GIF 2u
#define IMGVIEW_FMT_PNG 3u
#define IMGVIEW_FMT_BMP 4u
#define IMGVIEW_FMT_PNM 5u
#define IMGVIEW_FMT_TGA 6u
#define IMGVIEW_FMT_QOI 7u
#define IMGVIEW_FMT_AVI 8u
#define IMGVIEW_FMT_MJPEG 9u
#define IMGVIEW_FMT_ICO 10u

#define IMGVIEW_KIND_STATIC 0u
#define IMGVIEW_KIND_ANIM 1u
#define IMGVIEW_KIND_VIDEO 2u

static int imgview_decode_jpeg_data(const UINT8 *file, UINT32 len, UINT8 *work,
                                    UINT32 work_size, UINT32 *pixels,
                                    UINT32 pixel_cap, UINT32 dims[2]) {
  nd_surface_t image = {0};
  int w, h, scale = 1, orientation;

  if (file == NULL || work == NULL || pixels == NULL || dims == NULL) return -1;
  scratch = work;
  capacity = work_size;
  used = 0u;
  if (nd_jpeg_size(file, len, &w, &h) != 0 || w <= 0 || h <= 0 ||
      w > 4096 || h > 4096) return -1;
  while (scale < 8 && (UINT64)((w + scale - 1) / scale) *
                      ((h + scale - 1) / scale) > IMGVIEW_DECODE_PX) {
    scale *= 2;
  }
  if (nd_jpeg_decode(file, len, scale, &image) != 0) return -1;
  orientation = imgview_orientation(file, len);
  if (orientation == 1 && (UINT64)image.w * (UINT64)image.h <= pixel_cap) {
    memcpy(pixels, image.px, (UINTN)image.w * (UINTN)image.h * sizeof(UINT32));
    dims[0] = (UINT32)image.w;
    dims[1] = (UINT32)image.h;
    return 0;
  }
  {
    UINT32 sw = 0u, sh = 0u, dw = 0u, dh = 0u;

    if (imgview_display_dims(image.w, image.h, orientation, &sw, &sh) != 0)
      return -1;
    if (imgview_fit_dims((int)sw, (int)sh, &dw, &dh) != 0) return -1;
    if ((UINT64)dw * (UINT64)dh > pixel_cap) return -1;
    imgview_emit(&image, pixels, dw, dh, orientation);
    dims[0] = dw;
    dims[1] = dh;
  }
  return 0;
}

static int imgview_sniff_static(const UINT8 *file, UINT32 len, UINT32 *fmt,
                                UINT32 *w, UINT32 *h) {
  if (imgview_is_png(file, len)) {
    *fmt = IMGVIEW_FMT_PNG; *w = 0u; *h = 0u;
    if (len >= 24u) {
      *w = ((UINT32)file[16] << 24) | ((UINT32)file[17] << 16) |
           ((UINT32)file[18] << 8) | file[19];
      *h = ((UINT32)file[20] << 24) | ((UINT32)file[21] << 16) |
           ((UINT32)file[22] << 8) | file[23];
    }
    return 0;
  }
  if (imgview_is_bmp(file, len)) {
    *fmt = IMGVIEW_FMT_BMP; *w = 0u; *h = 0u;
    if (len >= 26u) {
      *w = (UINT32)file[18] | ((UINT32)file[19] << 8) |
           ((UINT32)file[20] << 16) | ((UINT32)file[21] << 24);
      *h = (UINT32)file[22] | ((UINT32)file[23] << 8) |
           ((UINT32)file[24] << 16) | ((UINT32)file[25] << 24);
      if (*h & 0x80000000u) *h = (UINT32)(-(INT32)*h);
    }
    return 0;
  }
  if (imgview_is_pnm(file, len)) {
    *fmt = IMGVIEW_FMT_PNM; *w = 0u; *h = 0u;
    (void)imgview_pnm_info(file, len, w, h);
    return 0;
  }
  if (imgview_is_tga(file, len)) {
    *fmt = IMGVIEW_FMT_TGA; *w = 0u; *h = 0u;
    if (len >= 16u) {
      *w = (UINT32)file[12] | ((UINT32)file[13] << 8);
      *h = (UINT32)file[14] | ((UINT32)file[15] << 8);
    }
    return 0;
  }
  if (imgview_is_qoi(file, len)) {
    *fmt = IMGVIEW_FMT_QOI; *w = 0u; *h = 0u;
    if (len >= 12u) {
      *w = ((UINT32)file[4] << 24) | ((UINT32)file[5] << 16) |
           ((UINT32)file[6] << 8) | file[7];
      *h = ((UINT32)file[8] << 24) | ((UINT32)file[9] << 16) |
           ((UINT32)file[10] << 8) | file[11];
    }
    return 0;
  }
  if (imgview_is_ico(file, len)) {
    UINT32 off = 0u, bytes = 0u, n = ico_le16(file + 4u), i;
    *fmt = IMGVIEW_FMT_ICO; *w = 0u; *h = 0u;
    for (i = 0; i < n; i++) {
      UINT32 ew = file[6u + i * 16u] ? file[6u + i * 16u] : 256u;
      UINT32 eh = file[7u + i * 16u] ? file[7u + i * 16u] : 256u;
      if (ew * eh > *w * *h) { *w = ew; *h = eh; }
    }
    (void)off; (void)bytes;
    return 0;
  }
  {
    int jw, jh;
    if (file != NULL && len >= 4u && file[0] == 0xFFu && file[1] == 0xD8u &&
        nd_jpeg_size(file, len, &jw, &jh) == 0 && jw > 0 && jh > 0) {
      *fmt = IMGVIEW_FMT_JPEG;
      *w = (UINT32)jw;
      *h = (UINT32)jh;
      return 0;
    }
  }
  return -1;
}

/* Public media information for the viewer UI: number of frames, default
 * frame interval, source geometry and whether this is a still, an animated
 * image or a video stream. */
int imgview_media_info(const UINT8 *file, UINT32 len, UINT32 *frames,
                       UINT32 *delay_ms, UINT32 *width, UINT32 *height,
                       UINT32 *kind, UINT32 *fmt) {
  UINT32 f = 1u, d = 0u, w = 0u, h = 0u, k = IMGVIEW_KIND_STATIC;
  UINT32 id = IMGVIEW_FMT_UNKNOWN;

  if (file == NULL || len == 0u) return -1;
  if (imgview_is_gif(file, len)) {
    if (imgview_gif_info(file, len, &f, &d, &w, &h) != 0) return -1;
    id = IMGVIEW_FMT_GIF;
    k = (f > 1u) ? IMGVIEW_KIND_ANIM : IMGVIEW_KIND_STATIC;
  } else if (imgview_is_avi(file, len)) {
    avi_info_t info;
    if (imgview_avi_parse(file, len, &info) != 0) return -1;
    f = info.frames; d = info.delay_ms; w = info.width; h = info.height;
    id = IMGVIEW_FMT_AVI; k = IMGVIEW_KIND_VIDEO;
  } else if (file[0] == 0xFFu && len >= 4u && file[1] == 0xD8u) {
    UINT32 count = 0u, off = 0u, flen = 0u;
    if (imgview_mjpeg_scan(file, len, &count, &off, &flen) == 0 && count > 1u) {
      int jw = 0, jh = 0;
      if (nd_jpeg_size(file + off, flen, &jw, &jh) != 0 || jw <= 0 || jh <= 0)
        return -1;
      f = count; d = 40u; w = (UINT32)jw; h = (UINT32)jh;
      id = IMGVIEW_FMT_MJPEG; k = IMGVIEW_KIND_VIDEO;
    } else {
      UINT32 sf = 0u;
      if (imgview_sniff_static(file, len, &sf, &w, &h) != 0) return -1;
      id = sf;
    }
  } else {
    if (imgview_sniff_static(file, len, &id, &w, &h) != 0) return -1;
  }
  if (frames) *frames = f;
  if (delay_ms) *delay_ms = d;
  if (width) *width = w;
  if (height) *height = h;
  if (kind) *kind = k;
  if (fmt) *fmt = id;
  return 0;
}

int imgview_media_decode_at(const UINT8 *file, UINT32 len, UINT32 frame,
                            UINT8 *work, UINT32 work_size, UINT32 *pixels,
                            UINT32 pixel_cap, UINT32 dims[2],
                            UINT32 *delay_ms) {
  if (file == NULL || work == NULL || pixels == NULL || dims == NULL) return -1;
  if (delay_ms != NULL) *delay_ms = 0u;
  scratch = work;
  capacity = work_size;
  used = 0u;
  if (imgview_is_gif(file, len)) {
    return imgview_gif_decode_at(file, len, frame, pixels, pixel_cap, dims,
                                 delay_ms);
  }
  if (imgview_is_avi(file, len)) {
    avi_info_t info;
    UINT32 off = 0u, flen = 0u;
    if (imgview_avi_parse(file, len, &info) != 0) return -1;
    if (frame >= info.frames) return -1;
    if (imgview_avi_frame(file, len, frame, &off, &flen) != 0) return -1;
    if (imgview_decode_jpeg_data(file + off, flen, work, work_size, pixels,
                                 pixel_cap, dims) != 0) return -1;
    if (delay_ms != NULL) *delay_ms = info.delay_ms;
    return 0;
  }
  if (file[0] == 0xFFu && len >= 4u && file[1] == 0xD8u) {
    UINT32 count = 0u, off = 0u, flen = 0u;
    if (imgview_mjpeg_scan(file, len, &count, &off, &flen) == 0 && count > 1u) {
      if (frame >= count) return -1;
      if (imgview_mjpeg_raw_frame(file, len, frame, &off, &flen) != 0)
        return -1;
      if (imgview_decode_jpeg_data(file + off, flen, work, work_size, pixels,
                                   pixel_cap, dims) != 0) return -1;
      if (delay_ms != NULL) *delay_ms = 40u;
      return 0;
    }
  }
  if (frame != 0u) return -1;
  if (imgview_is_png(file, len)) {
    return imgview_png_decode(file, len, pixels, pixel_cap, dims);
  }
  if (imgview_is_bmp(file, len)) {
    return imgview_bmp_decode(file, len, pixels, pixel_cap, dims);
  }
  if (imgview_is_pnm(file, len)) {
    return imgview_pnm_decode(file, len, pixels, pixel_cap, dims);
  }
  if (imgview_is_tga(file, len)) {
    return imgview_tga_decode(file, len, pixels, pixel_cap, dims);
  }
  if (imgview_is_qoi(file, len)) {
    return imgview_qoi_decode(file, len, pixels, pixel_cap, dims);
  }
  if (imgview_is_ico(file, len)) {
    return imgview_ico_decode(file, len, pixels, pixel_cap, dims);
  }
  return imgview_decode_jpeg_data(file, len, work, work_size, pixels,
                                  pixel_cap, dims);
}

int imgview_decode(const UINT8 *file, UINT32 len, UINT8 *work, UINT32 work_size,
                   UINT32 *pixels, UINT32 pixel_cap, UINT32 dims[2]) {
  if (file != NULL && work != NULL && pixels != NULL && dims != NULL &&
      imgview_is_gif(file, len)) {
    scratch = work;
    capacity = work_size;
    used = 0u;
    return imgview_gif_decode(file, len, pixels, pixel_cap, dims);
  }
  return imgview_media_decode_at(file, len, 0u, work, work_size, pixels,
                                 pixel_cap, dims, NULL);
}
