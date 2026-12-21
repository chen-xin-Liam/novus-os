/*
 * Host regression for graphics/nd_jpeg.c: a progressive scan header that
 * names coefficients outside an 8x8 block.
 *
 * SOF2 divides the 8x8 coefficient block between scans: the SOS header
 * carries Ss/Se (the spectral band, 0..63) and Ah/Al (the successive
 * approximation bits). The decoder keeps a 64-entry zig-zag table (jp_nat)
 * and a 64-short coefficient slot per block, and it indexes both with Ss..Se
 * directly. Nothing checked those two bytes, so a file that says Se=200 made
 * the scan walk 136 bytes past the end of jp_nat - using whatever constant
 * lives there as the coefficient index - and then store a coefficient at that
 * offset inside a 64-entry slot. For the last block of a component that store
 * lands past the end of the coefficient allocation: a crafted .jpg in the
 * image viewer (or a staged wallpaper) wrote over the kernel heap, and
 * nd_jpeg_decode() answered "success" while it did it.
 *
 * The assertion is on the rejection: both Ss/Se outside 0..63 and Ss > Se
 * have to come back as -1, and nothing may be written outside an allocation.
 * Every buffer the decoder asks for carries a 512-byte 0xAB tail panel and a
 * 16-byte 0xCD head panel, checked after each release, so a stray store is
 * caught even when it does not hit unmapped memory.
 *
 * Build/run: scripts/jpeg-sos-selftest.sh
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "heap.h"
#include "nd.h"

/* ---- allocations with poison panels ----------------------------------- */

#define HEAD_PANEL 16u
#define TAIL_PANEL 512u

static UINT8 *g_base[64];
static UINT64 g_size[64];
static int    g_nalloc;
static UINT32 g_bad_alloc_free;

static void panel_check_one(int i, const char *where) {
  UINT32 k;

  for (k = 0; k < HEAD_PANEL; k++) {
    if (g_base[i][k] != 0xCDu) {
      fprintf(stderr, "FAIL %s: head panel of #%d (size %llu) byte %u = 0x%02X\n",
              where, i, (unsigned long long)g_size[i], k, g_base[i][k]);
      g_bad_alloc_free++;
      break;
    }
  }
  for (k = 0; k < TAIL_PANEL; k++) {
    const UINT8 *t = g_base[i] + HEAD_PANEL + g_size[i] + k;

    if (*t != 0xABu) {
      fprintf(stderr,
              "FAIL %s: tail panel of #%d (size %llu) byte +%u = 0x%02X "
              "(store %llu bytes past the end of the allocation)\n",
              where, i, (unsigned long long)g_size[i], k, *t,
              (unsigned long long)(k + 1u));
      g_bad_alloc_free++;
      break;
    }
  }
}

static void panels_check(const char *where) {
  int i;

  for (i = 0; i < g_nalloc; i++) {
    panel_check_one(i, where);
  }
}

void *kmalloc(UINT64 size) {
  UINT8 *p;

  if (size == 0u) {
    size = 1u;
  }
  if (g_nalloc >= 64) {
    fprintf(stderr, "harness: too many live allocations\n");
    exit(3);
  }
  p = (UINT8 *)malloc((size_t)(HEAD_PANEL + size + TAIL_PANEL));
  if (p == NULL) {
    return NULL;
  }
  memset(p, 0xCD, (size_t)HEAD_PANEL);
  memset(p + HEAD_PANEL, 0, (size_t)size);
  memset(p + HEAD_PANEL + size, 0xAB, TAIL_PANEL);
  g_base[g_nalloc] = p;
  g_size[g_nalloc] = size;
  g_nalloc++;
  return p + HEAD_PANEL;
}

static void panel_check_one(int i, const char *where);

void kfree(void *ptr) {
  int i;

  if (ptr == NULL) {
    return;
  }
  {
    UINT8 *base = (UINT8 *)ptr - HEAD_PANEL;

    for (i = 0; i < g_nalloc; i++) {
      if (g_base[i] == base) {
        /* The buffer is still complete here, which is why the panels are
         * judged on release and not only at the end: the decoder frees its
         * planes before it returns. */
        panel_check_one(i, "free");
        free(base);
        g_base[i] = g_base[g_nalloc - 1];
        g_size[i] = g_size[g_nalloc - 1];
        g_nalloc--;
        return;
      }
    }
  }
  fprintf(stderr, "harness: kfree of a pointer the harness did not hand out\n");
  exit(3);
}

static int g_verbose;
void kputs(const char *s) {
  if (g_verbose) {
    fputs(s, stderr);
  }
}
void kputs_hex(UINT64 v) {
  if (g_verbose) {
    fprintf(stderr, "%llx", (unsigned long long)v);
  }
}

/* The decoder's only nd_* dependency: the pixel surface. */
int nd_surface_create(nd_surface_t *s, INT32 w, INT32 h) {
  if (s == NULL || w <= 0 || h <= 0) {
    return -1;
  }
  memset(s, 0, sizeof(*s));
  s->px = (UINT32 *)kmalloc((UINT64)w * (UINT64)h * 4u);
  if (s->px == NULL) {
    return -1;
  }
  s->w = w;
  s->h = h;
  s->stride = (UINT32)w;
  s->owned = 1u;
  return 0;
}

void nd_surface_destroy(nd_surface_t *s) {
  if (s != NULL && s->px != NULL) {
    kfree(s->px);
    s->px = NULL;
  }
}

/* The codec itself, the shipped file, unchanged. */
#include "../graphics/nd_jpeg.c"

/* ---- fixture ---------------------------------------------------------- */

typedef struct {
  UINT8 b[1024];
  UINT32 n;
} jpg_buf_t;

static void put(jpg_buf_t *j, UINT8 v) {
  if (j->n >= sizeof(j->b)) {
    fprintf(stderr, "harness: fixture overflow\n");
    exit(3);
  }
  j->b[j->n++] = v;
}
static void put16(jpg_buf_t *j, UINT32 v) {
  put(j, (UINT8)(v >> 8));
  put(j, (UINT8)(v & 0xFFu));
}

/* One 8x8, one-component frame. `sof` picks baseline (0xC0) or progressive
 * (0xC2); `ss`/`se` go into the scan header verbatim. */
static void build(jpg_buf_t *j, UINT8 sof, UINT8 ss, UINT8 se) {
  int i;

  memset(j, 0, sizeof(*j));
  put(j, 0xFF); put(j, 0xD8);                       /* SOI */

  put(j, 0xFF); put(j, 0xDB); put16(j, 67u);        /* DQT, one 8-bit table */
  put(j, 0x00);
  for (i = 0; i < 64; i++) {
    put(j, 1u);
  }

  put(j, 0xFF); put(j, sof); put16(j, 11u);         /* SOF, 8x8, 1 component */
  put(j, 8u);
  put16(j, 8u);
  put16(j, 8u);
  put(j, 1u);
  put(j, 0x01); put(j, 0x11); put(j, 0x00);

  /* DHT: DC table 0 = one 1-bit code -> symbol 0x00; AC table 0 = both 1-bit
   * codes -> symbol 0x01 (run 0, size 1). Every bit pattern therefore decodes
   * to "one coefficient, no zero run", so a scan over a bogus band keeps
   * consuming the padding and walks its block index all the way to Se. */
  put(j, 0xFF); put(j, 0xC4); put16(j, 39u);
  put(j, 0x00);
  put(j, 1u);
  for (i = 1; i < 16; i++) {
    put(j, 0u);
  }
  put(j, 0x00);
  put(j, 0x10);
  put(j, 2u);
  for (i = 1; i < 16; i++) {
    put(j, 0u);
  }
  put(j, 0x01); put(j, 0x01);

  put(j, 0xFF); put(j, 0xDA); put16(j, 8u);         /* SOS */
  put(j, 1u);
  put(j, 0x01); put(j, 0x00);
  put(j, ss); put(j, se); put(j, 0x00);
  /* Entropy bits: 100 stuffed 0xFF bytes, i.e. all ones. A progressive scan
   * whose band runs past coefficient 63 keeps reading them - which is the
   * whole point. */
  for (i = 0; i < 100; i++) {
    put(j, 0xFF); put(j, 0x00);
  }
  put(j, 0xFF); put(j, 0xD9);                       /* EOI */
}

/* ---- cases ------------------------------------------------------------ */

static int checks;
static int failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static int decode(jpg_buf_t *j, nd_surface_t *out) {
  int rc;

  panels_check("before");
  rc = nd_jpeg_decode(j->b, j->n, 8, out);
  panels_check("after");
  if (out->px != NULL) {
    nd_surface_destroy(out);
  }
  return rc;
}

int main(void) {
  static jpg_buf_t j;
  nd_surface_t out;
  UINT32 bad_before;

  /* 1. Se outside a block: 64..200 names 137 coefficients that do not exist.
   *    The decoder used to accept it and index the zig-zag table with 64..200. */
  build(&j, 0xC2, 64u, 200u);
  bad_before = g_bad_alloc_free;
  memset(&out, 0, sizeof(out));
  CHECK(decode(&j, &out) == -1);
  CHECK(g_bad_alloc_free == bad_before);

  /* 2. Se just past the block (64) with Ss inside it. */
  build(&j, 0xC2, 0u, 64u);
  bad_before = g_bad_alloc_free;
  memset(&out, 0, sizeof(out));
  CHECK(decode(&j, &out) == -1);
  CHECK(g_bad_alloc_free == bad_before);

  /* 3. Ss past Se: an empty band is not a legal scan either. */
  build(&j, 0xC2, 63u, 0u);
  bad_before = g_bad_alloc_free;
  memset(&out, 0, sizeof(out));
  CHECK(decode(&j, &out) == -1);
  CHECK(g_bad_alloc_free == bad_before);

  /* 4. Control: a legal progressive DC scan still decodes. */
  build(&j, 0xC2, 0u, 0u);
  bad_before = g_bad_alloc_free;
  memset(&out, 0, sizeof(out));
  CHECK(decode(&j, &out) == 0);
  CHECK(g_bad_alloc_free == bad_before);

  /* 5. Control: a baseline frame still decodes (its scan header carries the
   *    fixed 0/63 pair, which has to keep working). */
  build(&j, 0xC0, 0u, 63u);
  bad_before = g_bad_alloc_free;
  memset(&out, 0, sizeof(out));
  CHECK(decode(&j, &out) == 0);
  CHECK(g_bad_alloc_free == bad_before);

  /* 6. Control: a baseline frame whose scan header carries nonsense is still
   *    accepted, because a sequential scan codes whole blocks and the two
   *    bytes mean nothing there. Rejecting it would refuse files that other
   *    decoders open. */
  build(&j, 0xC0, 64u, 200u);
  bad_before = g_bad_alloc_free;
  memset(&out, 0, sizeof(out));
  CHECK(decode(&j, &out) == 0);
  CHECK(g_bad_alloc_free == bad_before);

  fprintf(stderr, "[JPEG-SOS] %d checks, %d failures, %u panel violations\n",
          checks, failures, g_bad_alloc_free);
  return failures == 0 ? 0 : 1;
}
