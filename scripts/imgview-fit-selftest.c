/*
 * Host regression for the JPEG viewer's frame budget (apps/imgview_jpeg.c).
 *
 * The viewer decodes into a fixed 2 MiB scratch bank and draws into a
 * 512x320 pixel buffer, so the decoder has to shrink a photo before the
 * pixels exist. Before this test the only shrinking was the decoder's own
 * 1/8 IDCT and the viewer refused anything still bigger - which is every
 * photo above ~10.4 MP, i.e. every phone camera. The interesting part is
 * not "does it decode", it is the geometry: the result has to fit the
 * window (512x320), keep the aspect ratio, and still sample the right part
 * of the picture (a left/right split photo must come out left/right).
 *
 * The fixture is a real 4032x3024 JPEG (12.2 MP) so the byte stream, the
 * MCU walk and the chroma layout all come from a real encoder; the second
 * fixture is the same picture rotated, because a portrait photo is the
 * case that overflows the window even at 1/8. The fourth is a 5 MB frame
 * with real detail - the size a phone actually writes, and the size the
 * old 512 KiB input bank refused before the decoder saw a byte.
 *
 * The legacy decision is reproduced below verbatim and asserted to reject
 * the same bytes, so "this used to fail" is a checked fact, not a comment.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "heap.h"

/* The three symbols apps/imgview_jpeg.c defines after it has redirected
 * kmalloc/kfree/kputs into them. The app's build lets clang's implicit
 * declaration stand; a -Werror host build needs them up front. */
void *jpeg_scratch_alloc(UINT64 size);
void jpeg_scratch_free(void *ptr);
void jpeg_debug(const char *message);

/* The codec, built exactly as the app builds it: nd_jpeg.c comes in
 * through apps/imgview_jpeg.c with kmalloc redirected to the fixed
 * scratch bank. */
#include "../apps/imgview_jpeg.c"

#define INPUT_CAP (8u * 1024u * 1024u)
#define OLD_INPUT_CAP (512u * 1024u)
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
  UINT8 *buf;
  long n;

  if (f == NULL) {
    fprintf(stderr, "cannot open %s\n", path);
    exit(1);
  }
  if (fseek(f, 0, SEEK_END) != 0) exit(1);
  n = ftell(f);
  if (n <= 0 || (UINT32)n > INPUT_CAP) {
    fprintf(stderr, "%s: %ld bytes does not fit %u\n", path, n, INPUT_CAP);
    exit(1);
  }
  rewind(f);
  buf = (UINT8 *)malloc((size_t)n);
  if (buf == NULL || fread(buf, 1, (size_t)n, f) != (size_t)n) exit(1);
  fclose(f);
  *out_len = (UINT32)n;
  return buf;
}

/* What apps/imgview_jpeg.c did before this round: decode at 1, 1/2, 1/4 or
 * 1/8 and give up when the 1/8 image is still over the pixel budget. */
static int legacy_decode(const UINT8 *file, UINT32 len, UINT8 *work,
                         UINT32 work_size, UINT32 *pixels, UINT32 pixel_cap,
                         UINT32 dims[2]) {
  nd_surface_t image = {0};
  int w, h, scale = 1;

  if (nd_jpeg_size(file, len, &w, &h) != 0 || w <= 0 || h <= 0 || w > 4096 ||
      h > 4096)
    return -1;
  while (scale < 8 && (UINT64)((w + scale - 1) / scale) *
                             ((h + scale - 1) / scale) >
                         pixel_cap) {
    scale *= 2;
  }
  scratch = work;
  capacity = work_size;
  used = 0u;
  if (nd_jpeg_decode(file, len, scale, &image) != 0 ||
      (UINT64)image.w * (UINT64)image.h > pixel_cap)
    return -1;
  memcpy(pixels, image.px, (UINTN)image.w * (UINTN)image.h * sizeof(UINT32));
  dims[0] = (UINT32)image.w;
  dims[1] = (UINT32)image.h;
  return 0;
}

static UINT32 pixel_at(const UINT32 *px, UINT32 w, UINT32 x, UINT32 y) {
  return px[(UINT64)y * w + x];
}

static int channel(UINT32 p, int shift) { return (int)((p >> shift) & 0xFFu); }

/* The fixtures are compressed at quality 5, so a flat grey comes back with
 * the encoder's DC error (±10). The checks therefore pin the contrast (the
 * dark half stays dark, the light half stays light, the split lands where
 * the photo has it) instead of exact sample values, which a quality setting
 * would decide rather than the viewer. */
static void check_grey_pair(UINT32 dark, UINT32 light, int line) {
  int dr = channel(dark, 16), dg = channel(dark, 8), db = channel(dark, 0);
  int lr = channel(light, 16), lg = channel(light, 8), lb = channel(light, 0);

  if ((dark >> 24) != 0xFFu || (light >> 24) != 0xFFu || dr > 110 ||
      dg > 110 || db > 110 || dr < 20 || lr < 150 || lg < 150 || lb < 150 ||
      lr - dr < 80) {
    failures++;
    fprintf(stderr, "FAIL line %d: halves %08X / %08X are not dark/light\n",
            line, dark, light);
  }
  checks++;
}

int main(int argc, char **argv) {
  UINT8 *work;
  UINT32 *pixels;
  UINT8 *big;
  UINT32 big_len;
  UINT8 *port;
  UINT32 port_len;
  UINT8 *small;
  UINT32 small_len;
  UINT8 *photo;
  UINT32 photo_len;
  UINT32 dims[2];
  int rc;

  if (argc < 5) {
    fprintf(stderr, "usage: %s <12mp.jpg> <portrait.jpg> <small.jpg> <photo.jpg>\n",
            argv[0]);
    return 2;
  }
  big = read_file(argv[1], &big_len);
  port = read_file(argv[2], &port_len);
  small = read_file(argv[3], &small_len);
  photo = read_file(argv[4], &photo_len);
  work = (UINT8 *)calloc(1, WORK_CAP);
  pixels = (UINT32 *)calloc(PIXEL_CAP, sizeof(UINT32));
  if (work == NULL || pixels == NULL) return 1;

  /* --- the fit rule itself ------------------------------------------- */
  CHECK(imgview_fit_dims(504, 378, &dims[0], &dims[1]) == 0);
  CHECK(dims[0] == 426 && dims[1] == 320);
  CHECK(imgview_fit_dims(378, 504, &dims[0], &dims[1]) == 0);
  CHECK(dims[0] == 240 && dims[1] == 320);
  CHECK(imgview_fit_dims(320, 200, &dims[0], &dims[1]) == 0);
  CHECK(dims[0] == 320 && dims[1] == 200);
  CHECK(imgview_fit_dims(512, 512, &dims[0], &dims[1]) == 0);
  CHECK(dims[0] == 320 && dims[1] == 320);

  /* --- the old decision, on the same bytes ---------------------------- */
  CHECK(legacy_decode(big, big_len, work, WORK_CAP, pixels, PIXEL_CAP, dims) !=
        0);

  /* --- a 12.2 MP landscape photo now opens ---------------------------- */
  memset(pixels, 0, PIXEL_CAP * sizeof(UINT32));
  rc = imgview_decode(big, big_len, work, WORK_CAP, pixels, PIXEL_CAP, dims);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(dims[0] <= 512u && dims[1] <= 320u);
    CHECK((UINT64)dims[0] * dims[1] <= PIXEL_CAP);
    /* 4:3 kept: 504x378 decodes, 426x320 fits the window. */
    CHECK(dims[1] == 320u);
    CHECK(dims[0] >= 424u && dims[0] <= 428u);
    check_grey_pair(pixel_at(pixels, dims[0], dims[0] / 4, dims[1] / 2),
                    pixel_at(pixels, dims[0], dims[0] * 3 / 4, dims[1] / 2),
                    __LINE__);
  }

  /* --- a portrait photo is the case the old code could not fit -------- */
  memset(pixels, 0, PIXEL_CAP * sizeof(UINT32));
  rc = imgview_decode(port, port_len, work, WORK_CAP, pixels, PIXEL_CAP, dims);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(dims[0] <= 512u && dims[1] <= 320u);
    CHECK(dims[1] == 320u);
    CHECK(dims[0] >= 238u && dims[0] <= 242u);
    /* Rotated counter-clockwise: the light half is on top. */
    check_grey_pair(pixel_at(pixels, dims[0], dims[0] / 2, dims[1] * 3 / 4),
                    pixel_at(pixels, dims[0], dims[0] / 2, dims[1] / 4),
                    __LINE__);
  }

  /* --- an image that already fits is handed through untouched --------- */
  memset(pixels, 0, PIXEL_CAP * sizeof(UINT32));
  rc = imgview_decode(small, small_len, work, WORK_CAP, pixels, PIXEL_CAP,
                      dims);
  CHECK(rc == 0);
  if (rc == 0) {
    UINT32 top, bottom;

    CHECK(dims[0] == 320u && dims[1] == 200u);
    /* The small fixture is a white card with a green band across the top. */
    top = pixel_at(pixels, 320, 160, 50);
    bottom = pixel_at(pixels, 320, 160, 150);
    CHECK(channel(top, 16) <= 6 && channel(top, 8) >= 120 &&
          channel(top, 8) <= 138 && channel(top, 0) <= 6);
    CHECK(channel(bottom, 16) >= 232 && channel(bottom, 8) >= 232 &&
          channel(bottom, 0) >= 232);
    checks++;
  }

  /* --- a 5 MB phone-sized frame: the input bank was the wall ---------- */
  /* 4032x3024 at quality 92 with real detail is 5,025,270 bytes, which is
   * what a phone actually writes. The old 512 KiB input bank refused it
   * before a single byte reached the decoder, so the shrunken-decode work
   * never applied to a real photo. */
  CHECK(photo_len > OLD_INPUT_CAP);
  CHECK(photo_len <= INPUT_CAP);
  memset(pixels, 0, PIXEL_CAP * sizeof(UINT32));
  rc = imgview_decode(photo, photo_len, work, WORK_CAP, pixels, PIXEL_CAP,
                      dims);
  CHECK(rc == 0);
  if (rc == 0) {
    CHECK(dims[0] <= 512u && dims[1] <= 320u);
    CHECK(dims[1] == 320u);
    CHECK(dims[0] >= 424u && dims[0] <= 428u);
    check_grey_pair(pixel_at(pixels, dims[0], dims[0] / 4, dims[1] / 2),
                    pixel_at(pixels, dims[0], dims[0] * 3 / 4, dims[1] / 2),
                    __LINE__);
  }

  printf("imgview-fit: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
