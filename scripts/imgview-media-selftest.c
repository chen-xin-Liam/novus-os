/*
 * Host regression for the media-player expansion (apps/imgview_*.c):
 * PNG/BMP/PNM/TGA/QOI/ICO still decoding plus GIF frame stepping and the
 * MJPEG/AVI video scanner. Checks exact pixels against independently
 * constructed streams, frame counts/delays and malformed-input rejection.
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
#define FMT_JPEG 1u
#define FMT_GIF 2u
#define FMT_PNG 3u
#define FMT_BMP 4u
#define FMT_PNM 5u
#define FMT_TGA 6u
#define FMT_QOI 7u
#define FMT_AVI 8u
#define FMT_MJPEG 9u
#define FMT_ICO 10u

static UINT8 work[WORK_CAP];
static UINT32 pixels[PIXEL_CAP];
static UINT32 pixels2[PIXEL_CAP];
static UINT8 bigbuf[512u * 1024u];
static UINT32 dims[2], dims2[2];
static int checks, failures;

#define CHECK(cond)                                                       \
  do {                                                                    \
    checks++;                                                             \
    if (!(cond)) {                                                        \
      failures++;                                                         \
      printf("FAIL line %d: %s\n", __LINE__, #cond);                      \
    }                                                                     \
  } while (0)

static void put32le(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}
static void put16le(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8);
}

static UINT32 blend(UINT32 r, UINT32 g, UINT32 b, UINT32 a) {
  if (a != 255u) {
    r = (r * a + 255u * (255u - a) + 127u) / 255u;
    g = (g * a + 255u * (255u - a) + 127u) / 255u;
    b = (b * a + 255u * (255u - a) + 127u) / 255u;
  }
  return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static UINT8 *read_file(const char *path, UINT32 *out_len) {
  FILE *f = fopen(path, "rb");
  long n;
  UINT8 *buf;
  if (f == NULL) { fprintf(stderr, "cannot open %s\n", path); exit(2); }
  fseek(f, 0, SEEK_END);
  n = ftell(f);
  fseek(f, 0, SEEK_SET);
  buf = (UINT8 *)malloc((size_t)n ? (size_t)n : 1u);
  if (buf == NULL) exit(2);
  if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) exit(2);
  fclose(f);
  *out_len = (UINT32)n;
  return buf;
}

static int decode_at(const UINT8 *file, UINT32 len, UINT32 frame,
                     UINT32 *out, UINT32 cap, UINT32 d[2], UINT32 *delay) {
  return imgview_media_decode_at(file, len, frame, work, WORK_CAP, out, cap,
                                 d, delay);
}

/* A 6x4 RGBA PNG (colour type 6, filters + alpha) generated independently. */
static const UINT8 PNG_RGBA[] = {
  0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
  0x00,0x00,0x00,0x06,0x00,0x00,0x00,0x04,0x08,0x06,0x00,0x00,0x00,0xAD,0x04,0x4E,
  0x43,0x00,0x00,0x00,0x3C,0x49,0x44,0x41,0x54,0x78,0x9C,0x65,0xC8,0xA1,0x11,0x80,
  0x30,0x10,0x04,0xC0,0x65,0x26,0x0A,0x85,0xF8,0xB3,0x6F,0xD2,0x01,0x15,0x26,0x95,
  0x87,0x02,0x58,0xB9,0xD7,0xDD,0xEF,0x29,0x51,0xB2,0x4B,0x56,0xC9,0x29,0x31,0xF4,
  0x44,0x36,0x59,0xE4,0x10,0x64,0x0F,0x3D,0x7F,0x49,0xD6,0xD0,0xF3,0x97,0x3C,0xE7,
  0x03,0xE6,0x91,0x0F,0x2E,0x6F,0x5E,0x6E,0xD2,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,
  0x44,0xAE,0x42,0x60,0x82
};

/* QOI 4x3 RGB stream exercising RGB, DIFF, LUMA, INDEX and RUN chunks. */
static const UINT8 QOI_8X5[] = {
  0x71, 0x6F, 0x69, 0x66, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x03, 0x03, 0x00, 0xFE, 0x00, 0x00, 0x00, 0xFE, 0x0A, 0x14, 0x1E, 0xC0, 0xFE, 0x14, 0x14, 0x1E, 0xC0, 0xA5, 0xDD, 0xFE, 0x00, 0x00, 0x00, 0x7F, 0x55, 0x35, 0xC0, 0xFE, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
};

static void test_png(void) {
  UINT32 frames = 0, delay = 0, w = 0, h = 0, kind = 9, fmt = 0;
  UINT32 x, y, delay2 = 7;

  CHECK(imgview_media_info(PNG_RGBA, sizeof(PNG_RGBA), &frames, &delay, &w,
                           &h, &kind, &fmt) == 0);
  CHECK(fmt == FMT_PNG && frames == 1u && kind == 0u && w == 6u && h == 4u);
  CHECK(decode_at(PNG_RGBA, sizeof(PNG_RGBA), 0u, pixels, PIXEL_CAP, dims,
                  &delay2) == 0);
  CHECK(dims[0] == 6u && dims[1] == 4u);
  for (y = 0; y < 4u; y++) {
    for (x = 0; x < 6u; x++) {
      UINT32 a = ((x + y) % 4u == 0u) ? 255u :
                 ((x + y) % 4u == 1u) ? 255u :
                 ((x + y) % 4u == 2u) ? 128u : 0u;
      UINT32 r = 10u + x * 20u;
      UINT32 g = 30u + y * 30u;
      UINT32 b = 50u + (x * 3u + y * 5u) * 7u;
      if (b > 255u) b = 255u;
      CHECK(pixels[y * 6u + x] == blend(r, g, b, a));
    }
  }
  /* Truncated PNG: header is sniffed but decode must refuse. */
  CHECK(decode_at(PNG_RGBA, 24u, 0u, pixels, PIXEL_CAP, dims, &delay2) != 0);
}

static void test_bmp(void) {
  UINT8 b[54 + 3 * 12];
  UINT32 x, y, delay = 0;
  memset(b, 0, sizeof(b));
  memcpy(b, "BM", 2);
  put32le(b + 10, 54);
  put32le(b + 14, 40);
  put32le(b + 18, 4);
  put32le(b + 22, 3);
  put16le(b + 26, 1);
  put16le(b + 28, 24);
  for (y = 0; y < 3u; y++) {
    UINT8 *row = b + 54 + (2u - y) * 12u; /* bottom-up */
    for (x = 0; x < 4u; x++) {
      row[x * 3u] = (UINT8)(100u + x * 10u + y);      /* B */
      row[x * 3u + 1u] = (UINT8)(50u + y * 20u);       /* G */
      row[x * 3u + 2u] = (UINT8)(10u + x * 30u + y);   /* R */
    }
  }
  CHECK(decode_at(b, sizeof(b), 0u, pixels, PIXEL_CAP, dims, &delay) == 0);
  CHECK(dims[0] == 4u && dims[1] == 3u);
  for (y = 0; y < 3u; y++) {
    for (x = 0; x < 4u; x++) {
      UINT32 r = 10u + x * 30u + y;
      UINT32 g = 50u + y * 20u;
      UINT32 bb = 100u + x * 10u + y;
      CHECK(pixels[y * 4u + x] == (0xFF000000u | (r << 16) | (g << 8) | bb));
    }
  }
}

static void test_pnm(void) {
  static const UINT8 p6[] = {'P','6','\n','#',' ','c','\n','2',' ','2','\n',
                             '2','5','5','\n',
                             255,0,0, 0,255,0, 0,0,255, 255,255,255};
  static const UINT8 p3[] = "P3\n2 1\n255\n10 20 30 40 50 60\n";
  UINT32 delay = 0;
  CHECK(decode_at(p6, sizeof(p6), 0u, pixels, PIXEL_CAP, dims, &delay) == 0);
  CHECK(dims[0] == 2u && dims[1] == 2u);
  CHECK(pixels[0] == 0xFFFF0000u && pixels[1] == 0xFF00FF00u);
  CHECK(pixels[2] == 0xFF0000FFu && pixels[3] == 0xFFFFFFFFu);
  CHECK(decode_at(p3, (UINT32)sizeof(p3) - 1u, 0u, pixels, PIXEL_CAP, dims,
                  &delay) == 0);
  CHECK(dims[0] == 2u && dims[1] == 1u);
  CHECK(pixels[0] == (0xFF000000u | (10u << 16) | (20u << 8) | 30u));
  CHECK(pixels[1] == (0xFF000000u | (40u << 16) | (50u << 8) | 60u));
}

static void test_tga(void) {
  UINT8 t[18 + 2 * 10];
  UINT32 x, y, delay = 0, p = 0;
  memset(t, 0, sizeof(t));
  t[2] = 10; /* RLE true-colour */
  put16le(t + 12, 3);
  put16le(t + 14, 2);
  t[16] = 24;
  t[17] = 0x20; /* top-left origin */
  for (y = 0; y < 2u; y++) {
    t[18 + p++] = 2; /* raw packet of 3 pixels */
    for (x = 0; x < 3u; x++) {
      t[18 + p++] = (UINT8)(200u + x + y);
      t[18 + p++] = (UINT8)(100u + x * 20u + y);
      t[18 + p++] = (UINT8)(10u + x * 50u + y * 3u);
    }
  }
  CHECK(decode_at(t, sizeof(t), 0u, pixels, PIXEL_CAP, dims, &delay) == 0);
  CHECK(dims[0] == 3u && dims[1] == 2u);
  for (y = 0; y < 2u; y++) {
    for (x = 0; x < 3u; x++) {
      UINT32 r = 10u + x * 50u + y * 3u;
      UINT32 g = 100u + x * 20u + y;
      UINT32 b = 200u + x + y;
      CHECK(pixels[y * 3u + x] == (0xFF000000u | (r << 16) | (g << 8) | b));
    }
  }
}

static void test_qoi(void) {
  static const UINT32 want[12] = {
    0xFF000000u, 0xFF0A141Eu, 0xFF0A141Eu, 0xFF14141Eu,
    0xFF14141Eu, 0xFF1E1928u, 0xFF000000u, 0xFF010101u,
    0xFF000000u, 0xFF000000u, 0xFF000000u, 0xFFFF0000u
  };
  UINT32 i, delay = 0;
  CHECK(imgview_media_info(QOI_8X5, sizeof(QOI_8X5), NULL, NULL, NULL, NULL,
                           NULL, NULL) == 0);
  CHECK(decode_at(QOI_8X5, sizeof(QOI_8X5), 0u, pixels, PIXEL_CAP, dims,
                  &delay) == 0);
  CHECK(dims[0] == 4u && dims[1] == 3u);
  for (i = 0; i < 12u; i++) CHECK(pixels[i] == want[i]);
  CHECK(decode_at(QOI_8X5, 20u, 0u, pixels, PIXEL_CAP, dims, &delay) != 0);
}

static void test_ico(void) {
  UINT8 ico[22 + sizeof(PNG_RGBA) + 40 + 3 * 12];
  UINT32 frames = 0, delay = 0, w = 0, h = 0, kind = 9, fmt = 0;
  UINT32 y, x, off;

  /* Embedded PNG icon. */
  memset(ico, 0, sizeof(ico));
  put16le(ico, 0);
  put16le(ico + 2, 1);
  put16le(ico + 4, 1);
  ico[6] = 6;
  ico[7] = 4;
  put16le(ico + 12, 32);
  put32le(ico + 14, (UINT32)sizeof(PNG_RGBA));
  put32le(ico + 18, 22);
  memcpy(ico + 22, PNG_RGBA, sizeof(PNG_RGBA));
  CHECK(imgview_media_info(ico, 22u + (UINT32)sizeof(PNG_RGBA), &frames,
                           &delay, &w, &h, &kind, &fmt) == 0);
  CHECK(fmt == FMT_ICO && frames == 1u && w == 6u && h == 4u);
  CHECK(decode_at(ico, 22u + (UINT32)sizeof(PNG_RGBA), 0u, pixels,
                  PIXEL_CAP, dims, &delay) == 0);
  CHECK(dims[0] == 6u && dims[1] == 4u);
  for (y = 0; y < 4u; y++) {
    for (x = 0; x < 6u; x++) {
      UINT32 a = ((x + y) % 4u == 3u) ? 0u :
                 ((x + y) % 4u == 2u) ? 128u : 255u;
      UINT32 r = 10u + x * 20u, g = 30u + y * 30u;
      UINT32 b = 50u + (x * 3u + y * 5u) * 7u;
      if (b > 255u) b = 255u;
      CHECK(pixels[y * 6u + x] == blend(r, g, b, a));
    }
  }

  /* Classic 24-bit DIB icon: 2x2 bottom-up + 1-bit AND mask. */
  memset(ico, 0, sizeof(ico));
  put16le(ico + 2, 1);
  put16le(ico + 4, 1);
  ico[6] = 2; ico[7] = 2;
  put16le(ico + 12, 24);
  put32le(ico + 14, 40u + 2u * 8u + 2u * 4u);
  put32le(ico + 18, 22);
  off = 22;
  put32le(ico + off, 40);
  put32le(ico + off + 4, 2);
  put32le(ico + off + 8, 4); /* doubled for XOR+AND */
  put16le(ico + off + 12, 1);
  put16le(ico + off + 14, 24);
  off += 40;
  /* bottom row: (0,0,255) then (0,255,0); top row: (255,0,0),(255,255,255) */
  ico[off++] = 255; ico[off++] = 0; ico[off++] = 0;
  ico[off++] = 0; ico[off++] = 255; ico[off++] = 0;
  ico[off++] = 0; ico[off++] = 0;
  ico[off++] = 0; ico[off++] = 0; ico[off++] = 255;
  ico[off++] = 255; ico[off++] = 255; ico[off++] = 255;
  ico[off++] = 0; ico[off++] = 0;
  ico[off++] = 0; ico[off++] = 0; ico[off++] = 0; ico[off++] = 0;
  ico[off++] = 0; ico[off++] = 0; ico[off++] = 0; ico[off++] = 0;
  CHECK(decode_at(ico, 22u + 40u + 16u + 8u, 0u, pixels, PIXEL_CAP, dims,
                  &delay) == 0);
  CHECK(dims[0] == 2u && dims[1] == 2u);
  CHECK(pixels[0] == 0xFFFF0000u && pixels[1] == 0xFFFFFFFFu);
  CHECK(pixels[2] == 0xFF0000FFu && pixels[3] == 0xFF00FF00u);
}

static UINT32 append_chunk(UINT8 *buf, UINT32 pos, const char *id,
                           const UINT8 *data, UINT32 n) {
  UINT32 i;
  for (i = 0; i < 4u; i++) buf[pos + i] = (UINT8)id[i];
  put32le(buf + pos + 4u, n);
  if (n > 0u) memcpy(buf + pos + 8u, data, n);
  pos += 8u + n;
  if (n & 1u) buf[pos++] = 0u;
  return pos;
}

static UINT32 append_list(UINT8 *buf, UINT32 pos, const char *type,
                          const UINT8 *data, UINT32 n) {
  UINT32 i;
  buf[pos + 0u] = 'L'; buf[pos + 1u] = 'I'; buf[pos + 2u] = 'S';
  buf[pos + 3u] = 'T';
  put32le(buf + pos + 4u, 4u + n);
  for (i = 0; i < 4u; i++) buf[pos + 8u + i] = (UINT8)type[i];
  if (n > 0u) memcpy(buf + pos + 12u, data, n);
  pos += 12u + n;
  if (n & 1u) buf[pos++] = 0u;
  return pos;
}

static UINT32 build_avi(UINT8 *out, const UINT8 *jpg, UINT32 jpgn) {
  UINT8 avih[56], strh[56], strf[40];
  static UINT8 strl[256];
  static UINT8 hdrl[512];
  static UINT8 movi[512u * 1024u];
  UINT32 p, q, pos, r;

  memset(avih, 0, sizeof(avih));
  put32le(avih + 0u, 50000u);   /* 50 ms/frame */
  put32le(avih + 16u, 2u);      /* frames */
  put32le(avih + 32u, 320u);
  put32le(avih + 36u, 200u);
  memset(strh, 0, sizeof(strh));
  memcpy(strh, "vids", 4);
  memcpy(strh + 4u, "MJPG", 4);
  put32le(strh + 20u, 1u);      /* scale */
  put32le(strh + 24u, 25u);     /* rate */
  put32le(strh + 32u, 2u);      /* length */
  put16le(strh + 48u, 0);
  put16le(strh + 50u, 0);
  put16le(strh + 52u, 320u);
  put16le(strh + 54u, 200u);
  memset(strf, 0, sizeof(strf));
  put32le(strf + 0u, 40u);
  put32le(strf + 4u, 320u);
  put32le(strf + 8u, 200u);
  put16le(strf + 12u, 1u);
  put16le(strf + 14u, 24u);
  memcpy(strf + 16u, "MJPG", 4);
  q = 0u;
  q = append_chunk(strl, q, "strh", strh, 56u);
  q = append_chunk(strl, q, "strf", strf, 40u);
  p = 0u;
  p = append_chunk(hdrl, p, "avih", avih, 56u);
  p = append_list(hdrl, p, "strl", strl, q);
  r = 0u;
  r = append_chunk(movi, r, "00dc", jpg, jpgn);
  r = append_chunk(movi, r, "00dc", jpg, jpgn);
  out[0] = 'R'; out[1] = 'I'; out[2] = 'F'; out[3] = 'F';
  out[8] = 'A'; out[9] = 'V'; out[10] = 'I'; out[11] = ' ';
  pos = 12u;
  pos = append_list(out, pos, "hdrl", hdrl, p);
  pos = append_list(out, pos, "movi", movi, r);
  put32le(out + 4u, pos - 8u);
  return pos;
}

static void test_media_files(const char *gif_path, const char *jpg_path,
                             const char *static_gif_path) {
  UINT8 *gif, *jpg, *sgif;
  UINT32 gifn, jpgn, sgn;
  UINT32 frames = 0, delay = 0, w = 0, h = 0, kind = 9, fmt = 0;
  UINT32 delay_at = 0;
  UINT32 sum0 = 0u, sum2 = 0u, i;

  gif = read_file(gif_path, &gifn);
  CHECK(imgview_media_info(gif, gifn, &frames, &delay, &w, &h, &kind, &fmt) == 0);
  CHECK(fmt == FMT_GIF && frames == 3u && kind == 1u && w == 64u && h == 40u);
  CHECK(delay > 0u);
  CHECK(decode_at(gif, gifn, 0u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
  CHECK(dims[0] == 64u && dims[1] == 40u && delay_at > 0u);
  for (i = 0; i < 64u * 40u; i++) sum0 += pixels[i];
  CHECK(decode_at(gif, gifn, 1u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
  CHECK(dims[0] == 64u && dims[1] == 40u);
  CHECK(decode_at(gif, gifn, 2u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
  CHECK(dims[0] == 64u && dims[1] == 40u && delay_at > 0u);
  for (i = 0; i < 64u * 40u; i++) sum2 += pixels[i];
  CHECK(sum0 != sum2); /* first and last frame differ */
  /* Legacy imgview_decode still composites to the last frame. */
  CHECK(imgview_decode(gif, gifn, work, WORK_CAP, pixels2, PIXEL_CAP, dims2) == 0);
  CHECK(dims2[0] == 64u && dims2[1] == 40u);
  CHECK(memcmp(pixels, pixels2, 64u * 40u * sizeof(UINT32)) == 0);
  free(gif);

  sgif = read_file(static_gif_path, &sgn);
  CHECK(imgview_media_info(sgif, sgn, &frames, &delay, &w, &h, &kind, &fmt) == 0);
  CHECK(fmt == FMT_GIF && frames == 1u && kind == 0u && w == 32u && h == 24u);
  CHECK(decode_at(sgif, sgn, 0u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
  CHECK(dims[0] == 32u && dims[1] == 24u);
  free(sgif);

  jpg = read_file(jpg_path, &jpgn);
  CHECK(imgview_media_info(jpg, jpgn, &frames, &delay, &w, &h, &kind, &fmt) == 0);
  CHECK(fmt == FMT_JPEG && frames == 1u && kind == 0u && w == 320u && h == 200u);
  CHECK(decode_at(jpg, jpgn, 0u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
  CHECK(dims[0] == 320u && dims[1] == 200u);
  CHECK(imgview_decode(jpg, jpgn, work, WORK_CAP, pixels2, PIXEL_CAP, dims2) == 0);
  CHECK(dims2[0] == 320u && dims2[1] == 200u);
  CHECK(memcmp(pixels, pixels2, 320u * 200u * sizeof(UINT32)) == 0);

  /* AVI with two MJPEG frames. */
  {
    UINT32 avin = build_avi(bigbuf, jpg, jpgn);
    CHECK(imgview_media_info(bigbuf, avin, &frames, &delay, &w, &h, &kind,
                             &fmt) == 0);
    CHECK(fmt == FMT_AVI && frames == 2u && delay == 50u && kind == 2u &&
          w == 320u && h == 200u);
    CHECK(decode_at(bigbuf, avin, 0u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
    CHECK(dims[0] == 320u && dims[1] == 200u && delay_at == 50u);
    CHECK(memcmp(pixels, pixels2, 320u * 200u * sizeof(UINT32)) == 0);
    CHECK(decode_at(bigbuf, avin, 1u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
    CHECK(dims[0] == 320u && dims[1] == 200u &&
          memcmp(pixels, pixels2, 320u * 200u * sizeof(UINT32)) == 0);
  }
  /* Raw concatenated MJPEG. */
  {
    UINT32 mp = 0u;
    if (jpgn * 2u <= sizeof(bigbuf)) {
      memcpy(bigbuf, jpg, jpgn);
      memcpy(bigbuf + jpgn, jpg, jpgn);
      mp = jpgn * 2u;
    }
    CHECK(mp > 0u);
    CHECK(imgview_media_info(bigbuf, mp, &frames, &delay, &w, &h, &kind,
                             &fmt) == 0);
    CHECK(fmt == FMT_MJPEG && frames == 2u && delay == 40u && kind == 2u &&
          w == 320u && h == 200u);
    CHECK(decode_at(bigbuf, mp, 1u, pixels, PIXEL_CAP, dims, &delay_at) == 0);
    CHECK(dims[0] == 320u && dims[1] == 200u && delay_at == 40u);
    CHECK(memcmp(pixels, pixels2, 320u * 200u * sizeof(UINT32)) == 0);
  }
  free(jpg);
}

static void test_negative(void) {
  static const UINT8 junk[] = "definitely not a media file";
  static const UINT8 badqoi[22] = {'q','o','i','f',0,0,0,0,0,0,0,2,3,0,
                                   0xff,0,0};
  UINT32 frames = 0, delay = 0, w = 0, h = 0, kind = 0, fmt = 0, d = 0;

  CHECK(imgview_media_info(junk, (UINT32)sizeof(junk), &frames, &delay, &w,
                           &h, &kind, &fmt) != 0);
  CHECK(decode_at(junk, (UINT32)sizeof(junk), 0u, pixels, PIXEL_CAP, dims,
                  &d) != 0);
  CHECK(decode_at(badqoi, sizeof(badqoi), 0u, pixels, PIXEL_CAP, dims, &d) != 0);
  CHECK(decode_at(PNG_RGBA, sizeof(PNG_RGBA), 9u, pixels, PIXEL_CAP, dims,
                  &d) != 0);
}

int main(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s ANIM.GIF SMALL.JPG STATIC.GIF\n", argv[0]);
    return 2;
  }
  test_png();
  test_bmp();
  test_pnm();
  test_tga();
  test_qoi();
  test_ico();
  test_media_files(argv[1], argv[2], argv[3]);
  test_negative();
  printf("%d checks / %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
