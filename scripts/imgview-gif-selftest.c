/*
 * Host regression for GIF support in the image viewer (apps/imgview_gif.c,
 * reached through apps/imgview_jpeg.c's imgview_decode).
 *
 * The file manager used to open only .jpg/.jpeg; a .gif was answered with
 * "no application for this file". The viewer now sniffs GIF87a/GIF89a and
 * composites frames into the window-sized canvas. What this suite checks:
 *
 *   1. a plain static GIF (four-colour table, every pixel exact);
 *   2. a GIF89a with a transparent index over an earlier frame - the
 *      transparent cells must keep what was underneath, not paint black;
 *   3. disposal 2 (restore to background) and disposal 3 (restore to
 *      previous) - the two ways a frame can be undone before the next one;
 *   4. an interlaced frame, whose rows are stored 0,8..,4,12..,2,6..,1,3..
 *      (here 0,2,1,3 for a four-row image) instead of top to bottom;
 *   5. a local colour table overriding the global one;
 *   6. a GIF larger than the window: the canvas is the fitted size and the
 *      pixels are mapped through the same factor the JPEG path uses;
 *   7. malformed input (truncated header/blocks, unknown block, bad LZW
 *      minimum, no frames, absurd dimensions) fails with -1 instead of
 *      reading past the buffer;
 *   8. the committed fixtures scripts/data/imgview-anim.gif (three frames,
 *      last one wins) and imgview-static.gif, plus a JPEG through the same
 *      entry point as the negative control for "the sniffer did not break
 *      the path that already worked".
 *
 * The GIF streams for 1-7 are built here byte by byte, including a small
 * LZW encoder, so the expectations come from the format rather than from
 * whatever an encoder happened to emit.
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

static UINT8 work[WORK_CAP];
static UINT32 pixels[PIXEL_CAP];
static UINT8 gif[1u << 20];
static UINT32 gn;
static UINT32 dims[2];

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

static UINT32 pix_at(int x, int y) {
  return pixels[(UINT32)y * dims[0] + (UINT32)x] & 0xFFFFFFu;
}

static void expect_px(const char *what, int x, int y, UINT32 rgb) {
  UINT32 got = pix_at(x, y);

  checks++;
  if (got != rgb) {
    failures++;
    fprintf(stderr, "FAIL %s: (%d,%d) = %06X, want %06X\n", what, x, y, got,
            rgb);
  }
}

/* ---- a minimal GIF writer ------------------------------------------------ */

static void put8(int v) { gif[gn++] = (UINT8)v; }
static void put16(int v) {
  gif[gn++] = (UINT8)(v & 0xFF);
  gif[gn++] = (UINT8)((v >> 8) & 0xFF);
}

typedef struct {
  UINT8 out[1u << 16];
  UINT32 n;
  UINT32 acc;
  int bits;
} bitwriter;

static void bw_code(bitwriter *w, int code, int size) {
  w->acc |= (UINT32)code << w->bits;
  w->bits += size;
  while (w->bits >= 8) {
    w->out[w->n++] = (UINT8)(w->acc & 0xFFu);
    w->acc >>= 8;
    w->bits -= 8;
  }
}

/* Standard GIF LZW: codes packed LSB-first, dictionary grown the way the
 * decoder grows it. The sequences here are short, so the dictionary is a
 * linear scan - no hash table needed to keep the test readable. */
static UINT32 lzw_encode(const UINT8 *src, UINT32 n, int min, UINT8 *out) {
  static UINT16 pf[4096];
  static UINT8 sf[4096];
  bitwriter w;
  int clear = 1 << min;
  int end = clear + 1;
  int next = end + 1;
  int size = min + 1;
  int prev = -1;
  UINT32 i;

  w.n = 0u;
  w.acc = 0u;
  w.bits = 0;
  bw_code(&w, clear, size);
  for (i = 0; i < n; i++) {
    int c = (int)src[i];
    int found = -1;
    int k;

    if (prev < 0) {
      prev = c;
      continue;
    }
    for (k = end + 1; k < next; k++) {
      if (pf[k] == (UINT16)prev && sf[k] == (UINT8)c) {
        found = k;
        break;
      }
    }
    if (found >= 0) {
      prev = found;
      continue;
    }
    bw_code(&w, prev, size);
    if (next < 4096) {
      pf[next] = (UINT16)prev;
      sf[next] = (UINT8)c;
      next++;
      /* The decoder builds its table one code behind the encoder, so the
       * width used for the next emitted code grows once the dictionary is
       * one entry past the 2^size boundary. Real encoders emit that way. */
      if (next == (1 << size) + 1 && size < 12) size++;
    }
    prev = c;
  }
  if (prev >= 0) bw_code(&w, prev, size);
  /* The decoder learns one more table entry from that tail code, so its
   * width can grow once more before it reads the end code. */
  if (next == (1 << size) && size < 12) size++;
  bw_code(&w, end, size);
  if (w.bits > 0) {
    w.out[w.n++] = (UINT8)(w.acc & 0xFFu);
    w.acc = 0u;
    w.bits = 0;
  }
  memcpy(out, w.out, w.n);
  return w.n;
}

static void put_blocks(const UINT8 *data, UINT32 n) {
  UINT32 i = 0u;

  while (i < n) {
    UINT32 chunk = (n - i > 255u) ? 255u : (n - i);

    put8((int)chunk);
    memcpy(gif + gn, data + i, chunk);
    gn += chunk;
    i += chunk;
  }
  put8(0);
}

static int ct_bits(int n) {
  int bits = 0;

  while ((1 << (bits + 1)) < n) bits++;
  return bits;
}

static void gif_start(const char *version, int w, int h, const UINT8 *ct,
                      int ct_n, int bg) {
  gn = 0u;
  memcpy(gif, version, 6u);
  gn = 6u;
  put16(w);
  put16(h);
  if (ct_n > 0) {
    put8(0x80 | (7 << 4) | ct_bits(ct_n));
    put8(bg);
    put8(0);
    memcpy(gif + gn, ct, (UINT32)ct_n * 3u);
    gn += (UINT32)ct_n * 3u;
  } else {
    put8(0);
    put8(0);
    put8(0);
  }
}

static void gif_gce(int disposal, int transparent, int delay) {
  put8(0x21);
  put8(0xF9);
  put8(4);
  put8(((disposal & 7) << 2) | (transparent >= 0 ? 1 : 0));
  put16(delay);
  put8(transparent >= 0 ? transparent : 0);
  put8(0);
}

static void gif_image(int left, int top, int w, int h, const UINT8 *lct,
                      int lct_n, int interlace, int min, const UINT8 *idx,
                      UINT32 n) {
  static UINT8 packed_out[1u << 16];
  UINT32 outn;
  int flags = 0;

  put8(0x2C);
  put16(left);
  put16(top);
  put16(w);
  put16(h);
  if (lct_n > 0) flags |= 0x80 | ct_bits(lct_n);
  if (interlace) flags |= 0x40;
  put8(flags);
  if (lct_n > 0) {
    memcpy(gif + gn, lct, (UINT32)lct_n * 3u);
    gn += (UINT32)lct_n * 3u;
  }
  put8(min);
  outn = lzw_encode(idx, n, min, packed_out);
  put_blocks(packed_out, outn);
}

static void gif_end(void) { put8(0x3B); }

static int decode_gif(UINT32 n) {
  dims[0] = 0u;
  dims[1] = 0u;
  return imgview_decode(gif, n, work, WORK_CAP, pixels, PIXEL_CAP, dims);
}

/* Four-colour table used by most cases: black, red, green, blue. */
static const UINT8 CT4[12] = {0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255};

#define RED 0xFF0000u
#define GREEN 0x00FF00u
#define BLUE 0x0000FFu
#define BLACK 0x000000u

static UINT8 *read_file(const char *path, UINT32 *out_len) {
  FILE *f = fopen(path, "rb");
  long n;
  UINT8 *buf;

  if (f == NULL) {
    fprintf(stderr, "cannot open %s\n", path);
    exit(2);
  }
  fseek(f, 0, SEEK_END);
  n = ftell(f);
  fseek(f, 0, SEEK_SET);
  buf = (UINT8 *)malloc((size_t)n);
  if (buf == NULL || fread(buf, 1, (size_t)n, f) != (size_t)n) {
    fprintf(stderr, "cannot read %s\n", path);
    exit(2);
  }
  fclose(f);
  *out_len = (UINT32)n;
  return buf;
}

int main(int argc, char **argv) {
  static UINT8 idx[1u << 18];
  UINT32 n;

  if (argc < 4) {
    fprintf(stderr, "usage: %s anim.gif static.gif photo.jpg\n", argv[0]);
    return 2;
  }

  /* ---- 1. plain static GIF --------------------------------------------- */
  {
    static const UINT8 rows[12] = {1, 2, 3, 0, 3, 2, 1, 0, 0, 0, 1, 1};

    gif_start("GIF87a", 4, 3, CT4, 4, 0);
    gif_image(0, 0, 4, 3, NULL, 0, 0, 2, rows, 12u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    CHECK(dims[0] == 4u && dims[1] == 3u);
    expect_px("static r0c0", 0, 0, RED);
    expect_px("static r0c1", 1, 0, GREEN);
    expect_px("static r0c2", 2, 0, BLUE);
    expect_px("static r0c3", 3, 0, BLACK);
    expect_px("static r1c0", 0, 1, BLUE);
    expect_px("static r2c2", 2, 2, RED);
  }

  /* ---- 1b. LZW width growth crosses 9 -> 10 bits (PIL-style GIFs) ------- */
  {
    UINT32 x, y, i, bad = 0u;

    for (y = 0; y < 32u; y++) {
      for (x = 0; x < 64u; x++) {
        UINT32 v = (x * 73u + y * 151u + (x ^ y) * 29u) & 3u;
        idx[y * 64u + x] = (UINT8)v;
      }
    }
    gif_start("GIF89a", 64, 32, CT4, 4, 0);
    gif_image(0, 0, 64, 32, NULL, 0, 0, 8, idx, 64u * 32u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    CHECK(dims[0] == 64u && dims[1] == 32u);
    for (i = 0; i < 64u * 32u; i++) {
      UINT32 want = ((i % 64u) * 73u + (i / 64u) * 151u +
                     ((i % 64u) ^ (i / 64u)) * 29u) & 3u;
      UINT32 got = pixels[i] & 0xFFFFFFu;
      UINT32 want_rgb = want == 0u ? BLACK : want == 1u ? RED :
                        want == 2u ? GREEN : BLUE;
      if (got != want_rgb) bad++;
    }
    CHECK(bad == 0u);
  }

  /* ---- 2. transparent index keeps the frame below ----------------------- */
  {
    static const UINT8 full[9] = {1, 1, 1, 1, 1, 1, 1, 1, 1};
    static const UINT8 small[4] = {2, 0, 0, 2};

    gif_start("GIF89a", 3, 3, CT4, 4, 0);
    gif_image(0, 0, 3, 3, NULL, 0, 0, 2, full, 9u);
    gif_gce(1, 0, 0);
    gif_image(1, 1, 2, 2, NULL, 0, 0, 2, small, 4u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    CHECK(dims[0] == 3u && dims[1] == 3u);
    expect_px("transparent red stays", 1, 1, GREEN);
    expect_px("transparent hole", 1, 2, RED);
    expect_px("transparent hole 2", 2, 1, RED);
    expect_px("transparent green", 2, 2, GREEN);
  }

  /* ---- 3. disposal 2 restores the background under the frame ----------- */
  {
    static const UINT8 full[9] = {3, 3, 3, 3, 3, 3, 3, 3, 3};
    static const UINT8 dot[1] = {1};
    static const UINT8 mark[1] = {2};

    gif_start("GIF89a", 3, 3, CT4, 4, 0);
    gif_image(0, 0, 3, 3, NULL, 0, 0, 2, full, 9u);
    gif_gce(2, -1, 0);
    gif_image(1, 1, 1, 1, NULL, 0, 0, 2, dot, 1u);
    gif_gce(1, -1, 0);
    gif_image(0, 0, 1, 1, NULL, 0, 0, 2, mark, 1u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    expect_px("disposal2 cleared", 1, 1, BLACK); /* background index 0 */
    expect_px("disposal2 elsewhere", 2, 2, BLUE);
    expect_px("disposal2 new frame", 0, 0, GREEN);
  }

  /* ---- 4. disposal 3 restores the previous picture --------------------- */
  {
    static const UINT8 full[9] = {3, 3, 3, 3, 3, 3, 3, 3, 3};
    static const UINT8 box[4] = {1, 1, 1, 1};
    static const UINT8 mark[1] = {2};

    gif_start("GIF89a", 3, 3, CT4, 4, 0);
    gif_image(0, 0, 3, 3, NULL, 0, 0, 2, full, 9u);
    gif_gce(3, -1, 0);
    gif_image(1, 1, 2, 2, NULL, 0, 0, 2, box, 4u);
    gif_gce(1, -1, 0);
    gif_image(0, 0, 1, 1, NULL, 0, 0, 2, mark, 1u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    expect_px("disposal3 restored", 1, 1, BLUE);
    expect_px("disposal3 restored corner", 2, 2, BLUE);
    expect_px("disposal3 new frame", 0, 0, GREEN);
  }

  /* ---- 5. interlaced rows are stored in four passes -------------------- */
  {
    static const UINT8 rows[16] = {1, 1, 1, 1, /* row 0 */
                                   3, 3, 3, 3, /* row 2 */
                                   2, 2, 2, 2, /* row 1 */
                                   0, 0, 0, 0}; /* row 3 */

    gif_start("GIF87a", 4, 4, CT4, 4, 0);
    gif_image(0, 0, 4, 4, NULL, 0, 1, 2, rows, 16u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    CHECK(dims[0] == 4u && dims[1] == 4u);
    expect_px("interlace row0", 2, 0, RED);
    expect_px("interlace row1", 2, 1, GREEN);
    expect_px("interlace row2", 2, 2, BLUE);
    expect_px("interlace row3", 2, 3, BLACK);
  }

  /* ---- 6. a local table wins over the global one ----------------------- */
  {
    static const UINT8 lct[6] = {255, 255, 0, 0, 255, 255}; /* yellow, cyan */
    static const UINT8 px[2] = {0, 1};

    gif_start("GIF89a", 2, 1, CT4, 4, 0);
    gif_image(0, 0, 2, 1, lct, 2, 0, 2, px, 2u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    expect_px("lct yellow", 0, 0, 0xFFFF00u);
    expect_px("lct cyan", 1, 0, 0x00FFFFu);
  }

  /* ---- 7. bigger than the window: fitted canvas, mapped pixels --------- */
  {
    UINT32 x, y;

    /* 600x400 -> 480x320 (height binds), left half red, right half green. */
    for (y = 0; y < 400u; y++) {
      for (x = 0; x < 600u; x++) idx[y * 600u + x] = (x < 300u) ? 1u : 2u;
    }
    gif_start("GIF89a", 600, 400, CT4, 4, 0);
    gif_image(0, 0, 600, 400, NULL, 0, 0, 2, idx, 600u * 400u);
    gif_end();
    n = gn;
    CHECK(decode_gif(n) == 0);
    CHECK(dims[0] == 480u && dims[1] == 320u);
    expect_px("scaled left", 10, 10, RED);
    expect_px("scaled left edge", 239, 160, RED);
    expect_px("scaled right edge", 240, 160, GREEN);
    expect_px("scaled right", 470, 310, GREEN);
  }

  /* ---- 8. malformed input is refused, not half-drawn ------------------- */
  {
    /* Header only. */
    gif_start("GIF89a", 2, 2, CT4, 4, 0);
    CHECK(decode_gif(gn) != 0);

    /* Well-formed header and table, no image, just the trailer. */
    gif_end();
    CHECK(decode_gif(gn) != 0);

    /* Unknown block where a block must start. */
    gif_start("GIF89a", 2, 2, CT4, 4, 0);
    put8(0x99);
    gif_end();
    CHECK(decode_gif(gn) != 0);

    /* Minimum code size 1 (the format starts at 2). */
    gif_start("GIF89a", 2, 2, CT4, 4, 0);
    put8(0x2C);
    put16(0);
    put16(0);
    put16(2);
    put16(2);
    put8(0);
    put8(1);
    put8(2);
    put8(0x00);
    put8(0x00);
    gif_end();
    CHECK(decode_gif(gn) != 0);

    /* Image data that stops before the end code / terminator: two bytes in
     * a block that never terminates. */
    gif_start("GIF89a", 2, 2, CT4, 4, 0);
    put8(0x2C);
    put16(0);
    put16(0);
    put16(2);
    put16(2);
    put8(0);
    put8(2);
    put8(2);
    put8(0x00);
    put8(0x00);
    CHECK(decode_gif(gn) != 0);

    /* Zero-size screen, and one past the dimension limit. */
    gif_start("GIF89a", 0, 5, CT4, 4, 0);
    gif_end();
    CHECK(decode_gif(gn) != 0);
    gif_start("GIF89a", 5000, 5, CT4, 4, 0);
    gif_end();
    CHECK(decode_gif(gn) != 0);
  }

  /* ---- 9. the sniffer itself ------------------------------------------- */
  CHECK(imgview_is_gif((const UINT8 *)"GIF87a", 6u) == 1);
  CHECK(imgview_is_gif((const UINT8 *)"GIF89a", 6u) == 1);
  CHECK(imgview_is_gif((const UINT8 *)"GIF88a", 6u) == 0);
  CHECK(imgview_is_gif((const UINT8 *)"GIF89", 5u) == 0);
  CHECK(imgview_is_gif((const UINT8 *)"\xFF\xD8\xFF", 3u) == 0);

  /* ---- 10. committed fixtures ------------------------------------------ */
  {
    UINT8 *buf = read_file(argv[1], &n);

    CHECK(n > 0u);
    CHECK(imgview_decode(buf, n, work, WORK_CAP, pixels, PIXEL_CAP, dims) == 0);
    CHECK(dims[0] == 64u && dims[1] == 40u);
    /* Three full-frame frames (red, green, blue): the last one is shown. */
    expect_px("anim final", 5, 5, BLUE);
    expect_px("anim final 2", 60, 35, BLUE);
    free(buf);
  }
  {
    UINT8 *buf = read_file(argv[2], &n);

    CHECK(imgview_decode(buf, n, work, WORK_CAP, pixels, PIXEL_CAP, dims) == 0);
    CHECK(dims[0] == 32u && dims[1] == 24u);
    expect_px("static fixture tl", 0, 0, 0xFF0000u);
    expect_px("static fixture br", 31, 23, 0x0000FFu);
    free(buf);
  }
  {
    /* The JPEG path still works through the same entry point. */
    UINT8 *buf = read_file(argv[3], &n);

    CHECK(imgview_decode(buf, n, work, WORK_CAP, pixels, PIXEL_CAP, dims) == 0);
    CHECK(dims[0] > 0u && dims[1] > 0u);
    free(buf);
  }

  printf("%d checks / %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
