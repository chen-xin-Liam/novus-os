/*
 * Host regression for EXIF orientation in the JPEG viewer (apps/imgview_jpeg.c).
 *
 * Phone cameras store a portrait shot landscape and record how the body was
 * turned in APP1/Exif tag 0x0112. The viewer ignored that tag, so the file
 * manager handed it a portrait JPEG and the window showed the picture lying
 * on its side - while every other platform showed it upright.
 *
 * Three layers are checked here:
 *
 *   1. the parser (imgview_orientation) against hand-built JPEG streams:
 *      little- and big-endian TIFF, the tag behind another entry, wrong
 *      field type, count 0, orientation 0/9, bad magic, bad IFD offset,
 *      entry count past the block, an XMP APP1 in front of the Exif one,
 *      two Exif blocks (the first wins), a truncated segment, garbage
 *      before a marker, fill bytes, and a stream with no Exif at all;
 *   2. the geometry (imgview_display_dims + imgview_emit) against the Exif
 *      table itself - "0th row is the visual <side>, 0th column is the
 *      visual <side>" - expressed as edge comparisons, plus a full-array
 *      comparison with an independently written reference transform, and a
 *      sub-sampled case where every destination pixel averages a 2x2 block;
 *   3. imgview_decode end to end on a real JPEG whose pixels were rotated
 *      counter-clockwise before encoding and tagged orientation 6, so the
 *      correct display is the upright portrait (red band on top). The same
 *      bytes with the tag stripped must keep the stored landscape layout,
 *      which is the negative control for "the tag, not luck, did it".
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "heap.h"

void *jpeg_scratch_alloc(UINT64 size);
void jpeg_scratch_free(void *ptr);
void jpeg_debug(const char *message);

#include "../apps/imgview_jpeg.c"

#define WORK_CAP (2u * 1024u * 1024u)
#define PIXEL_CAP (512u * 320u)

static int checks;
static int failures;

#define CHECK(cond)                                                       \
  do {                                                                    \
    checks++;                                                             \
    if (!(cond)) {                                                        \
      failures++;                                                         \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);             \
    }                                                                     \
  } while (0)

static UINT8 *read_file(const char *path, UINT32 *out_len) {
  FILE *f = fopen(path, "rb");
  long n;
  UINT8 *buf;

  if (f == NULL) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  n = ftell(f);
  if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return NULL;
  }
  buf = (UINT8 *)malloc((size_t)n);
  if (buf == NULL) {
    fclose(f);
    return NULL;
  }
  if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_len = (UINT32)n;
  return buf;
}

/* ---- layer 1: the APP1 parser ---------------------------------------- */

static UINT32 put_be16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
  return 2u;
}

/* Append an APP1 segment holding `tiff` (already encoded) after SOI. */
static UINT32 put_exif(UINT8 *out, UINT32 at, const UINT8 *tiff, UINT32 tlen) {
  UINT32 seg = 2u + 6u + tlen; /* length field + "Exif\0\0" + TIFF block */

  out[at] = 0xFFu;
  out[at + 1u] = 0xE1u;
  put_be16(out + at + 2u, seg);
  memcpy(out + at + 4u, "Exif\0\0", 6u);
  memcpy(out + at + 10u, tiff, (size_t)tlen);
  return at + 2u + seg;
}

/* TIFF header + one IFD with one orientation entry. */
static UINT32 tiff_orientation(UINT8 *t, int be, UINT32 orientation,
                               UINT32 type, UINT32 count) {
  if (be) {
    t[0] = 'M'; t[1] = 'M';
    t[2] = 0x00u; t[3] = 0x2Au;
    t[4] = 0x00u; t[5] = 0x00u; t[6] = 0x00u; t[7] = 0x08u;
    t[8] = 0x00u; t[9] = 0x01u;                 /* one entry */
    t[10] = 0x01u; t[11] = 0x12u;               /* tag 0x0112 */
    t[12] = (UINT8)(type >> 8); t[13] = (UINT8)type;
    t[14] = (UINT8)(count >> 24); t[15] = (UINT8)(count >> 16);
    t[16] = (UINT8)(count >> 8); t[17] = (UINT8)count;
    t[18] = (UINT8)(orientation >> 8); t[19] = (UINT8)orientation;
    t[20] = 0u; t[21] = 0u;
    t[22] = 0u; t[23] = 0u; t[24] = 0u; t[25] = 0u; /* next IFD */
  } else {
    t[0] = 'I'; t[1] = 'I';
    t[2] = 0x2Au; t[3] = 0x00u;
    t[4] = 0x08u; t[5] = 0x00u; t[6] = 0x00u; t[7] = 0x00u;
    t[8] = 0x01u; t[9] = 0x00u;
    t[10] = 0x12u; t[11] = 0x01u;
    t[12] = (UINT8)type; t[13] = (UINT8)(type >> 8);
    t[14] = (UINT8)count; t[15] = (UINT8)(count >> 8);
    t[16] = 0u; t[17] = 0u;
    t[18] = (UINT8)orientation; t[19] = (UINT8)(orientation >> 8);
    t[20] = 0u; t[21] = 0u;
    t[22] = 0u; t[23] = 0u; t[24] = 0u; t[25] = 0u;
  }
  return 26u;
}

static void parser_cases(void) {
  static UINT8 buf[512];
  static UINT8 tiff[512];
  UINT32 at, tlen, len;

  /* little-endian, orientation 6 */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  at += put_be16(buf + at, 0u); /* placeholder for a SOS-less tail */
  len = at;
  buf[len] = 0u;
  CHECK(imgview_orientation(buf, len) == 6);

  /* big-endian, orientation 8 */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 1, 8u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  len = at;
  CHECK(imgview_orientation(buf, len) == 8);

  /* big-endian, orientation 3 */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 1, 3u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 3);

  /* the tag behind another entry (0x010F Make), little-endian, value 5 */
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  {
    UINT32 e = 2u;
    UINT32 seg = 2u + 6u + 8u + 2u + 2u * 12u + 4u;
    UINT8 *t;

    buf[e] = 0xFFu; buf[e + 1u] = 0xE1u;
    put_be16(buf + e + 2u, seg);
    memcpy(buf + e + 4u, "Exif\0\0", 6u);
    t = buf + e + 10u;
    t[0] = 'I'; t[1] = 'I'; t[2] = 0x2Au; t[3] = 0u;
    t[4] = 8u; t[5] = 0u; t[6] = 0u; t[7] = 0u;
    t[8] = 2u; t[9] = 0u;                       /* two entries */
    t[10] = 0x0Fu; t[11] = 0x01u;               /* Make */
    t[12] = 2u; t[13] = 0u;                     /* ASCII */
    t[14] = 2u; t[15] = 0u; t[16] = 0u; t[17] = 0u;
    t[18] = 38u; t[19] = 0u; t[20] = 0u; t[21] = 0u;
    t[22] = 0x12u; t[23] = 0x01u;               /* Orientation */
    t[24] = 3u; t[25] = 0u;
    t[26] = 1u; t[27] = 0u; t[28] = 0u; t[29] = 0u;
    t[30] = 5u; t[31] = 0u; t[32] = 0u; t[33] = 0u;
    t[34] = 0u; t[35] = 0u; t[36] = 0u; t[37] = 0u; /* next IFD */
    at = e + 2u + seg;
  }
  CHECK(imgview_orientation(buf, at) == 5);

  /* wrong field type (LONG) is not an orientation */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 4u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);

  /* count 0, orientation 0 and orientation 9 all fall back to 1 */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 0u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);
  at = 2u;
  tlen = tiff_orientation(tiff, 0, 0u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);
  at = 2u;
  tlen = tiff_orientation(tiff, 0, 9u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);

  /* bad magic */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  tiff[2] = 41u;
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);

  /* unknown byte order */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  tiff[0] = 'X';
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);

  /* IFD offset past the block */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  tiff[4] = 200u;
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);

  /* entry count that does not fit the block */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  tiff[8] = 40u;  /* 40 * 12 bytes in a 26-byte block */
  tiff[9] = 0u;
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 1);

  /* an XMP APP1 in front of the Exif one must be skipped */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  {
    static const char xmp[] = "http://ns.adobe.com/xap/1.0/\0";
    UINT32 seg = (UINT32)(2u + sizeof(xmp));

    buf[at] = 0xFFu; buf[at + 1u] = 0xE1u;
    put_be16(buf + at + 2u, seg);
    memcpy(buf + at + 4u, xmp, sizeof(xmp));
    at += 2u + seg;
  }
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 6);

  /* two Exif blocks: the first one counts */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 3u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 3);

  /* a segment length larger than what is there */
  at = 2u;
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  tlen = tiff_orientation(tiff, 0, 6u, 3u, 1u);
  at = put_exif(buf, at, tiff, tlen);
  buf[4] = 0x7Fu; /* segment claims 32 KiB */
  CHECK(imgview_orientation(buf, at) == 1);

  /* no Exif at all: just SOI then start-of-scan */
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  buf[2] = 0xFFu; buf[3] = 0xDAu;
  buf[4] = 0x00u; buf[5] = 0x08u;
  CHECK(imgview_orientation(buf, 6u) == 1);

  /* garbage where a marker belongs, and a marker with fill bytes */
  buf[0] = 0xFFu; buf[1] = 0xD8u;
  buf[2] = 0x12u; buf[3] = 0x34u;
  CHECK(imgview_orientation(buf, 8u) == 1);

  buf[0] = 0xFFu; buf[1] = 0xD8u;
  buf[2] = 0xFFu; buf[3] = 0xFFu; /* fill byte */
  tlen = tiff_orientation(tiff, 1, 7u, 3u, 1u);
  at = put_exif(buf, 4u, tiff, tlen);
  CHECK(imgview_orientation(buf, at) == 7);

  /* a stream that is not a JPEG at all, and one too short to parse */
  CHECK(imgview_orientation(buf, 1u) == 1);
  buf[0] = 'P'; buf[1] = 'N';
  CHECK(imgview_orientation(buf, 4u) == 1);
}

/* ---- layer 2: geometry ----------------------------------------------- */

static void pattern(nd_surface_t *s, UINT32 *px, int w, int h) {
  int x, y;

  for (y = 0; y < h; y++) {
    for (x = 0; x < w; x++) {
      px[y * w + x] = 0xFF000000u | ((UINT32)(10 + x * 7) << 16) |
                      ((UINT32)(10 + y * 11) << 8) |
                      (UINT32)((x * 13 + y * 17) & 0xFF);
    }
  }
  s->px = px;
  s->w = w;
  s->h = h;
  s->stride = (UINT32)w;
}

/* Where the four corners of the stored grid end up, straight from the Exif
 * table: "0th row is the visual <side>, 0th column is the visual <side>".
 * 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right, for stored
 * (0,0), (W-1,0), (0,H-1), (W-1,H-1). */
static const UINT8 corner_map[9][4] = {
    {0, 0, 0, 0}, /* unused */
    {0, 1, 2, 3}, /* 1: as stored */
    {1, 0, 3, 2}, /* 2: mirror horizontal */
    {3, 2, 1, 0}, /* 3: rotate 180 */
    {2, 3, 0, 1}, /* 4: mirror vertical */
    {0, 2, 1, 3}, /* 5: transpose */
    {1, 3, 0, 2}, /* 6: rotate 90 clockwise */
    {3, 1, 2, 0}, /* 7: transverse */
    {2, 0, 3, 1}, /* 8: rotate 90 counter-clockwise */
};

static UINT32 corner_at(const UINT32 *dst, int dw, int dh, int which) {
  switch (which) {
  case 0: return dst[0];
  case 1: return dst[dw - 1];
  case 2: return dst[(dh - 1) * dw];
  default: return dst[(dh - 1) * dw + dw - 1];
  }
}

static int corner_ok(const UINT32 *src, int W, int H, const UINT32 *dst,
                     int o) {
  int dw = (o >= 5) ? H : W;
  int dh = (o >= 5) ? W : H;
  int k, ok = 1;

  for (k = 0; k < 4; k++) {
    int sx = (k == 1 || k == 3) ? W - 1 : 0;
    int sy = (k >= 2) ? H - 1 : 0;

    if (corner_at(dst, dw, dh, corner_map[o][k]) != src[sy * W + sx]) ok = 0;
  }
  return ok;
}

/* Independent reference: destination loops written straight from
 * "display(x,y) = src(...)" for each case of the Exif table. */
static void reference(const UINT32 *src, int W, int H, int o, UINT32 *dst) {
  int dw = (o >= 5) ? H : W;
  int dh = (o >= 5) ? W : H;
  int x, y;

  for (y = 0; y < dh; y++) {
    for (x = 0; x < dw; x++) {
      int sx = 0, sy = 0;
      switch (o) {
      case 2: sx = W - 1 - x; sy = y; break;
      case 3: sx = W - 1 - x; sy = H - 1 - y; break;
      case 4: sx = x; sy = H - 1 - y; break;
      case 5: sx = y; sy = x; break;
      case 6: sx = y; sy = H - 1 - x; break;
      case 7: sx = W - 1 - y; sy = H - 1 - x; break;
      case 8: sx = W - 1 - y; sy = x; break;
      default: sx = x; sy = y; break;
      }
      dst[y * dw + x] = src[sy * W + sx];
    }
  }
}

static int same_px(const UINT32 *a, const UINT32 *b, int n) {
  int i;

  for (i = 0; i < n; i++) {
    if (a[i] != b[i]) return 0;
  }
  return 1;
}

static void geometry_cases(void) {
  enum { W = 5, H = 3 };
  static UINT32 src_px[W * H];
  static UINT32 got[(W > H ? W : H) * (W > H ? W : H)];
  static UINT32 want[(W > H ? W : H) * (W > H ? W : H)];
  nd_surface_t s;
  int o;

  pattern(&s, src_px, W, H);
  for (o = 1; o <= 8; o++) {
    UINT32 dw = 0u, dh = 0u;

    CHECK(imgview_display_dims(W, H, o, &dw, &dh) == 0);
    CHECK(dw == (UINT32)((o >= 5) ? H : W));
    CHECK(dh == (UINT32)((o >= 5) ? W : H));
    memset(got, 0, sizeof(got));
    memset(want, 0, sizeof(want));
    imgview_emit(&s, got, dw, dh, o);
    reference(src_px, W, H, o, want);
    CHECK(same_px(got, want, (int)(dw * dh)));
    CHECK(corner_ok(src_px, W, H, got, o));
  }

  /* an unrotated draw must miss the quarter-turn corners, otherwise the
   * corner map proves nothing */
  imgview_emit(&s, got, W, H, 1);
  CHECK(!corner_ok(src_px, W, H, got, 6));
  CHECK(!corner_ok(src_px, W, H, got, 8));

  /* an invalid orientation is treated as "as stored" */
  imgview_emit(&s, got, W, H, 0);
  CHECK(same_px(got, src_px, W * H));
  imgview_emit(&s, got, W, H, 9);
  CHECK(same_px(got, src_px, W * H));

  /* a portrait frame fitted into the 512x320 box keeps its aspect */
  {
    UINT32 dw = 0u, dh = 0u;

    CHECK(imgview_display_dims(3024, 4032, 6, &dw, &dh) == 0);
    CHECK(dw == 4032u && dh == 3024u); /* 6 turns the storage order */
    CHECK(imgview_display_dims(4032, 3024, 6, &dw, &dh) == 0);
    CHECK(dw == 3024u && dh == 4032u);
    CHECK(imgview_fit_dims((int)dw, (int)dh, &dw, &dh) == 0);
    CHECK(dw == 240u && dh == 320u);
  }

  /* sub-sampled quarter turn: each destination pixel must average the 2x2
   * block it covers after the rotation, not before it */
  {
    enum { SW = 6, SH = 4 };
    static UINT32 s6[SW * SH];
    static UINT32 big[SH * SW];
    static UINT32 small[(SH / 2) * (SW / 2)];
    static UINT32 expect[(SH / 2) * (SW / 2)];
    nd_surface_t s2;
    int x, y;

    pattern(&s2, s6, SW, SH);
    reference(s6, SW, SH, 6, big); /* 4 x 6 */
    imgview_emit(&s2, small, SH / 2, SW / 2, 6);
    for (y = 0; y < SW / 2; y++) {
      for (x = 0; x < SH / 2; x++) {
        UINT32 r = 0u, g = 0u, b = 0u;
        int k;

        for (k = 0; k < 4; k++) {
          UINT32 p = big[(y * 2 + k / 2) * SH + (x * 2 + k % 2)];
          r += (p >> 16) & 0xFFu;
          g += (p >> 8) & 0xFFu;
          b += p & 0xFFu;
        }
        /* the emitter rounds halves up, like the area average it replaces */
        expect[y * (SH / 2) + x] = 0xFF000000u | (((r + 2u) / 4u) << 16) |
                                   (((g + 2u) / 4u) << 8) | ((b + 2u) / 4u);
      }
    }
    CHECK(same_px(small, expect, (SH / 2) * (SW / 2)));
  }
}

/* ---- layer 3: end to end on a real tagged JPEG ------------------------ */

static void decode_case(const char *path) {
  static UINT8 work[WORK_CAP];
  static UINT32 pixels[PIXEL_CAP];
  UINT32 len = 0u, dims[2] = {0u, 0u};
  UINT8 *file = read_file(path, &len);
  UINT32 top, bottom;

  if (file == NULL) {
    fprintf(stderr, "cannot read %s\n", path);
    failures++;
    return;
  }
  CHECK(imgview_orientation(file, len) == 6);
  CHECK(imgview_decode(file, len, work, WORK_CAP, pixels, PIXEL_CAP, dims) == 0);
  /* the stored frame is 900x600 landscape; the tag says to turn it, so the
   * window must get a portrait surface with the 2:3 aspect of the scene */
  CHECK(dims[0] < dims[1]);
  {
    int skew = (int)dims[0] * 3 - (int)dims[1] * 2; /* 2:3 in integers */

    CHECK(skew >= -3 && skew <= 3);
  }
  top = pixels[0];
  bottom = pixels[(dims[1] - 1u) * dims[0]];
  /* the fixture's top band is red and its bottom band is blue; the tag is
   * what puts red on top - storage order has red on the left */
  CHECK(((top >> 16) & 0xFFu) > 150u);
  CHECK(((top >> 8) & 0xFFu) < 90u);
  CHECK((top & 0xFFu) < 90u);
  CHECK((bottom & 0xFFu) > 150u);
  CHECK(((bottom >> 16) & 0xFFu) < 90u);
  /* left edge of the upright view is the middle band, not the red one */
  {
    UINT32 left = pixels[(dims[1] / 2u) * dims[0]];

    CHECK(((left >> 16) & 0xFFu) < 90u);
    CHECK((left & 0xFFu) < 90u);
  }

  /* negative control: the same bytes with the Exif APP1 stripped keep the
   * stored landscape layout, so the tag really is what turned the photo */
  {
    static UINT8 plain[1u << 20];
    UINT32 in = 2u, out = 2u;

    CHECK(len > 4u && len < sizeof(plain));
    plain[0] = 0xFFu;
    plain[1] = 0xD8u;
    while (in + 4u <= len) {
      UINT32 seg;

      if (file[in] != 0xFFu) break;
      seg = ((UINT32)file[in + 2u] << 8) | file[in + 3u];
      if (file[in + 1u] == 0xDAu || seg < 2u || seg > len - in - 2u) break;
      if (!(file[in + 1u] == 0xE1u && seg >= 8u &&
            memcmp(file + in + 4u, "Exif\0\0", 6u) == 0)) {
        memcpy(plain + out, file + in, (size_t)(2u + seg));
        out += 2u + seg;
      }
      in += 2u + seg;
    }
    CHECK(in > 2u); /* something was copied before the scan started */
    if (in < len) {
      memcpy(plain + out, file + in, (size_t)(len - in));
      out += len - in;
    }
    CHECK(out < len); /* the APP1 really was dropped */
    CHECK(imgview_orientation(plain, out) == 1);
    CHECK(imgview_decode(plain, out, work, WORK_CAP, pixels, PIXEL_CAP, dims) == 0);
    CHECK(dims[0] > dims[1]); /* still landscape */
    {
      UINT32 left = pixels[0];

      CHECK(((left >> 16) & 0xFFu) > 150u); /* red band still on the left */
      CHECK(((left >> 8) & 0xFFu) < 90u);
    }
  }
  free(file);
}

int main(int argc, char **argv) {
  parser_cases();
  geometry_cases();
  if (argc > 1) decode_case(argv[1]);
  printf("[IMGVIEW-ORIENT] %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
