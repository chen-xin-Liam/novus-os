/**
 * Novus OS - the built-in NovusDisplay font (M5).
 *
 * A 5x7 font in a 6x9 cell: readable at 1x on a 320x200 fallback screen,
 * and at 2x on a 1280x800 framebuffer. The shapes are drawn here rather
 * than loaded from firmware or a font file, so the same text looks the
 * same on every machine and M5 has no external dependency at all.
 *
 * Encoding: 7 bytes per glyph, one per row, bit 4 is the leftmost of the
 * five columns. Printable ASCII only (32..126).
 */

#include "nd_internal.h"
#include "nd_font_uni.h"
#include "nd_lang.h"
#include "nd_ttf.h"
#include "heap.h"
#include "../fs/novusfs/novusfs.h"
#include "../kernel/nvus_paths.h"
#include <nd_font_fallback.h>

static const UINT8 g_font[95][ND_GLYPH_H] = {
    /* 32 ' ' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 33 '!' */ {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    /* 34 '"' */ {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 35 '#' */ {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A},
    /* 36 '$' */ {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04},
    /* 37 '%' */ {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
    /* 38 '&' */ {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D},
    /* 39 ''' */ {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 40 '(' */ {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},
    /* 41 ')' */ {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    /* 42 '*' */ {0x00, 0x0A, 0x04, 0x1F, 0x04, 0x0A, 0x00},
    /* 43 '+' */ {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    /* 44 ',' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08},
    /* 45 '-' */ {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    /* 46 '.' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04},
    /* 47 '/' */ {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10},
    /* 48 '0' */ {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
    /* 49 '1' */ {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 50 '2' */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
    /* 51 '3' */ {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    /* 52 '4' */ {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
    /* 53 '5' */ {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    /* 54 '6' */ {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
    /* 55 '7' */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    /* 56 '8' */ {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
    /* 57 '9' */ {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    /* 58 ':' */ {0x00, 0x00, 0x04, 0x00, 0x00, 0x04, 0x00},
    /* 59 ';' */ {0x00, 0x00, 0x04, 0x00, 0x00, 0x04, 0x08},
    /* 60 '<' */ {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02},
    /* 61 '=' */ {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    /* 62 '>' */ {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
    /* 63 '?' */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    /* 64 '@' */ {0x0E, 0x11, 0x01, 0x0D, 0x15, 0x15, 0x0E},
    /* 65 'A' */ {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* 66 'B' */ {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    /* 67 'C' */ {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    /* 68 'D' */ {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
    /* 69 'E' */ {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    /* 70 'F' */ {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    /* 71 'G' */ {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
    /* 72 'H' */ {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* 73 'I' */ {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 74 'J' */ {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    /* 75 'K' */ {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    /* 76 'L' */ {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    /* 77 'M' */ {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    /* 78 'N' */ {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},
    /* 79 'O' */ {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* 80 'P' */ {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    /* 81 'Q' */ {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    /* 82 'R' */ {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    /* 83 'S' */ {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
    /* 84 'T' */ {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    /* 85 'U' */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* 86 'V' */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    /* 87 'W' */ {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11},
    /* 88 'X' */ {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    /* 89 'Y' */ {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
    /* 90 'Z' */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    /* 91 '[' */ {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
    /* 92 '\' */ {0x10, 0x08, 0x08, 0x04, 0x02, 0x02, 0x01},
    /* 93 ']' */ {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
    /* 94 '^' */ {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00},
    /* 95 '_' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
    /* 96 '`' */ {0x08, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 97 'a' */ {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F},
    /* 98 'b' */ {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E},
    /* 99 'c' */ {0x00, 0x00, 0x0E, 0x11, 0x10, 0x11, 0x0E},
    /* 100 'd' */ {0x01, 0x01, 0x0F, 0x11, 0x11, 0x11, 0x0F},
    /* 101 'e' */ {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E},
    /* 102 'f' */ {0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08},
    /* 103 'g' */ {0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    /* 104 'h' */ {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x11},
    /* 105 'i' */ {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E},
    /* 106 'j' */ {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C},
    /* 107 'k' */ {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12},
    /* 108 'l' */ {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 109 'm' */ {0x00, 0x00, 0x1A, 0x15, 0x15, 0x15, 0x15},
    /* 110 'n' */ {0x00, 0x00, 0x1E, 0x11, 0x11, 0x11, 0x11},
    /* 111 'o' */ {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E},
    /* 112 'p' */ {0x00, 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10},
    /* 113 'q' */ {0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x01},
    /* 114 'r' */ {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10},
    /* 115 's' */ {0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E},
    /* 116 't' */ {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06},
    /* 117 'u' */ {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D},
    /* 118 'v' */ {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04},
    /* 119 'w' */ {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A},
    /* 120 'x' */ {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11},
    /* 121 'y' */ {0x00, 0x11, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    /* 122 'z' */ {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F},
    /* 123 '{' */ {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02},
    /* 124 '|' */ {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    /* 125 '}' */ {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08},
    /* 126 '~' */ {0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00},
};

const UINT8 *nd_font_rows(UINT8 ch) {
  if (ch < 32u || ch > 126u) {
    return g_font[0]; /* blank, not a garbage glyph */
  }
  return g_font[ch - 32u];
}

/* Defined with the coverage synthesiser below; the loader reports through it
 * once so a boot log says whether grey really came out. */
static void nd_font_gray_selftest(void);

/* ---- UTF-8 ------------------------------------------------------------ */

/* The caller owns the byte cursor: successful decoding advances by one
 * complete UTF-8 sequence, while malformed input consumes one byte and
 * returns U+FFFD so a bad byte cannot make a text walk loop forever.
 *
 * Strictness matters now that every codepoint can be rendered: overlong
 * forms, UTF-16 surrogates and anything above U+10FFFF are rejected rather
 * than turned into a glyph or a width that no font table agrees on. */
UINT32 nd_utf8_next(const char **text) {
  const UINT8 *p = (const UINT8 *)*text;
  UINT32       cp;
  UINT32       extra;
  UINT32       min;
  UINT32       i;

  if (p == 0 || p[0] == 0u) {
    return 0;
  }
  if (p[0] < 0x80u) {
    *text += 1;
    return p[0];
  }
  if ((p[0] & 0xE0u) == 0xC0u) {
    cp = (UINT32)(p[0] & 0x1Fu);
    extra = 1u;
    min = 0x80u;
  } else if ((p[0] & 0xF0u) == 0xE0u) {
    cp = (UINT32)(p[0] & 0x0Fu);
    extra = 2u;
    min = 0x800u;
  } else if ((p[0] & 0xF8u) == 0xF0u) {
    cp = (UINT32)(p[0] & 0x07u);
    extra = 3u;
    min = 0x10000u;
  } else {
    *text += 1;
    return 0xFFFDu; /* stray continuation byte or 0xF8..0xFF */
  }
  for (i = 1; i <= extra; i++) {
    if ((p[i] & 0xC0u) != 0x80u) {
      *text += 1;
      return 0xFFFDu; /* truncated sequence */
    }
    cp = (cp << 6) | (UINT32)(p[i] & 0x3Fu);
  }
  if (cp < min || cp > 0x10FFFFu ||
      (cp >= 0xD800u && cp <= 0xDFFFu)) {
    *text += 1;
    return 0xFFFDu; /* overlong, surrogate or out of range */
  }
  *text += (INT32)(extra + 1u);
  return cp;
}

/* Encode one codepoint; returns the byte count, or 0 when `cp` is not a
 * Unicode scalar value. The caller provides at least four bytes. */
UINT32 nd_utf8_encode(UINT32 cp, char out[4]) {
  if (cp < 0x80u) {
    out[0] = (char)cp;
    return 1u;
  }
  if (cp < 0x800u) {
    out[0] = (char)(0xC0u | (cp >> 6));
    out[1] = (char)(0x80u | (cp & 0x3Fu));
    return 2u;
  }
  if (cp < 0x10000u) {
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
      return 0u;
    }
    out[0] = (char)(0xE0u | (cp >> 12));
    out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = (char)(0x80u | (cp & 0x3Fu));
    return 3u;
  }
  if (cp <= 0x10FFFFu) {
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4u;
  }
  return 0u;
}

/* ---- glyph lookup and metrics ----------------------------------------- */

static UINT32 popcount8(UINT8 v) {
  v = (UINT8)(v - ((v >> 1) & 0x55u));
  v = (UINT8)((v & 0x33u) + ((v >> 2) & 0x33u));
  return (UINT32)((v + (v >> 4)) & 0x0Fu);
}

/* Glyph bitmap data, loaded at boot from /Novus/fonts/font.bin in the system partition
 * (see nd_font_load_from). NULL until that happens, which only affects the
 * non-ASCII faces; the ASCII 5x7 face is embedded and always available. */
static const UINT8 *g_font_data = NULL;

/* ND_BITMAP_ASCII_TOP (nd.h) is where the 5x7 ASCII face sits inside the
 * 16-row line cell. */

/* ---- built-in face registry ------------------------------------------- */
#define ND_FACE_OUTLINE 0u
#define ND_FACE_BITMAP  1u
#define ND_FACE_COUNT   4u
#define ND_FACE_SANS    0u
#define ND_FACE_SANS_B 1u
#define ND_FACE_MONO    2u
#define ND_FACE_COMPACT 3u

typedef struct {
  const char *id;
  const char *label;
  UINT8       kind;
  UINT8       style;
  UINT8       unifont_ascii; /* draw ASCII from the 8x16 bitmap table */
} nd_face_desc_t;

static const nd_face_desc_t g_faces[ND_FACE_COUNT] = {
    {"sans", "Novus Sans", ND_FACE_OUTLINE, ND_TTF_STYLE_REGULAR, 0u},
    {"sans-bold", "Novus Sans Bold", ND_FACE_OUTLINE, ND_TTF_STYLE_BOLD, 0u},
    {"mono", "Novus Mono", ND_FACE_BITMAP, ND_TTF_STYLE_REGULAR, 1u},
    {"mono-compact", "Novus Mono Compact", ND_FACE_BITMAP,
     ND_TTF_STYLE_REGULAR, 0u},
};

/* Legacy bitmap face until a boot path calls nd_font_init_builtin(); the
 * host renderer tests therefore keep their original 6 px ASCII metrics. */
static UINT32 g_face_index = ND_FACE_COMPACT;
static UINT8  g_face_user;
static const UINT8 *g_builtin_data;
static UINT64       g_builtin_size;

static int face_is_outline(void) {
  return g_face_user != 0u || g_faces[g_face_index].kind == ND_FACE_OUTLINE;
}

static int face_uses_unifont_ascii(void) {
  return g_face_user == 0u &&
         g_faces[g_face_index].kind == ND_FACE_BITMAP &&
         g_faces[g_face_index].unifont_ascii != 0u;
}

static const UINT8 *font_bitmap_find(UINT32 cp, UINT32 *wide,
                                     int allow_ascii);

void nd_font_set_data(const UINT8 *data) {
  g_font_data = data;
}

/* Read /Novus/fonts/font.bin from an already-mounted NovusFS instance and cache it in a
 * kernel buffer. Called during the boot-stage mount window (the live root)
 * and again for an installed GPT system partition. Returns 0 once loaded. */
int nd_font_load_from(struct novusfs_fs *fs) {
  UINT32 ino;
  UINT64 size;
  UINT16 mode;
  UINT8  *buf;
  INT64  n;

  if (g_font_data != NULL) {
    return 0;
  }
  if (fs == NULL) {
    kputs("[FONT] no system filesystem: embedded UI glyphs active\n");
    return -1;
  }
  ino = novusfs_lookup_path(fs, NOVUSFS_ROOT_INO, NVUS_FONT_FILE);
  if (ino == 0) {
    kputs("[FONT] /Novus/fonts/font.bin missing in system partition\n");
    return -1;
  }
  if (novusfs_stat(fs, ino, &size, &mode) != 0 || size == 0) {
    kputs("[FONT] stat /Novus/fonts/font.bin failed\n");
    return -1;
  }
  if (size != ND_FONT_DATA_SIZE) {
    kputs("[FONT] invalid font size: using embedded UI glyphs\n");
    return -1;
  }
  buf = (UINT8 *)kmalloc(size);
  if (buf == NULL) {
    kputs("[FONT] alloc for /Novus/fonts/font.bin failed\n");
    return -1;
  }
  n = novusfs_read(fs, ino, 0, buf, size);
  if (n < 0 || (UINT64)n != size) {
    kputs("[FONT] read /Novus/fonts/font.bin failed\n");
    kfree(buf);
    return -1;
  }
  g_font_data = buf;
  kputs("[FONT] loaded ");
  kputs_hex(size);
  kputs(" bytes from system partition\n");
  nd_font_gray_selftest();
  return 0;
}

/* ---- coverage out of the monochrome tables -----------------------------
 * The shipped face is a 1bpp bitmap: a pixel is ink or it is not, so text at
 * 1x keeps a staircase wherever a stroke turns and text drawn at 2x or 3x is
 * blocks of 2x2 or 3x3 pixels. Only the outline path had coverage, and a
 * fresh system has no outline face - /Novus/fonts/font.bin is all it ships -
 * so every glyph in the UI, console included, went out thresholded.
 *
 * This builds the grey the renderer already knows how to blend, from the same
 * bitmap. Each output pixel takes the area of its footprint that is ink: at
 * 2x and above the footprint is one output pixel, so a one pixel stem comes
 * out two pixels of solid ink with a single soft pixel beside it. The coverage
 * is then lifted with x*(2-x) so the boundary pixel keeps a hint of the stroke
 * it belongs to and one pixel stems (which is most of a 16 pixel hanzi) stay
 * at full weight.
 *
 * At 1x the raster is the bitmap itself, so the resample is the identity and
 * the glyph stays exactly as authored: no halo, and a stem reaches the full
 * requested colour instead of 93% of it. Blurring a one-to-one copy only cost
 * contrast and pushed ink a row up; there is no sub-pixel shape to recover.
 *
 * A miss costs one raster per (codepoint, cell). The slots mirror the outline
 * cache, smaller because a screen holds far fewer distinct bitmap glyphs than
 * a face has outlines.
 */
#define ND_AA_CELL_MAX (ND_CJK_W * 3u)
#define ND_AA_SLOTS 96u

typedef struct {
  UINT32 cp;
  UINT32 cell;
  UINT32 used;
  UINT8  cov[ND_AA_CELL_MAX * ND_AA_CELL_MAX];
} nd_aa_slot_t;

static nd_aa_slot_t g_aa[ND_AA_SLOTS];
static UINT32       g_aa_clock;

/* One axis of the resample: which source pixels output pixel k covers, and
 * with what share. Coordinates are in 1/1024 of a source pixel and the shares
 * are normalised to 256, so the two axes multiply into a 0..65536 coverage. */
#define ND_AA_SPREAD 358u /* a third of an output pixel, in 1/1024 */
#define ND_AA_WMAX 4u

typedef struct {
  UINT32 i; /* source pixel on this axis */
  UINT32 w; /* its share of the output pixel, out of 256 */
} aa_w_t;

static UINT32 aa_axis(UINT32 cell, UINT32 k, UINT32 src, aa_w_t *o) {
  UINT32 step = (src * 1024u) / cell;
  UINT32 wide = step + (step * ND_AA_SPREAD) / 1024u;
  INT32  lo = (INT32)(k * step + step / 2u) - (INT32)(wide / 2u);
  INT32  hi = lo + (INT32)wide;
  INT32  end = (INT32)(src * 1024u);
  UINT32 n = 0;
  UINT32 total = 0;
  UINT32 acc = 0;
  UINT32 s;
  UINT32 p;

  /* Native size: one output pixel per source pixel, so the honest coverage
   * is the source pixel itself. Widening here would only add a grey halo and
   * cap every stem below the requested colour - a one pixel stem came out at
   * 237 of 255 with a 61 shadow either side, and the whole glyph never
   * reached its foreground tone. */
  if (cell == src) {
    o[0].i = k;
    o[0].w = 256u;
    return 1u;
  }

  if (lo < 0) lo = 0;
  if (hi > end) hi = end;
  if (hi <= lo) {
    o[0].i = (k * src) / cell;
    if (o[0].i >= src) o[0].i = src - 1u;
    o[0].w = 256u;
    return 1u;
  }
  for (s = (UINT32)(lo / 1024); s < src && n < ND_AA_WMAX; s++) {
    INT32  a = (INT32)(s * 1024u);
    INT32  b = a + 1024;
    INT32  from = (a > lo) ? a : lo;
    INT32  to = (b < hi) ? b : hi;

    if ((INT32)a >= hi) {
      break;
    }
    if (to <= from) {
      continue;
    }
    o[n].i = s;
    o[n].w = (UINT32)(to - from);
    total += o[n].w;
    n++;
  }
  if (n == 0u || total == 0u) {
    o[0].i = (k * src) / cell;
    if (o[0].i >= src) o[0].i = src - 1u;
    o[0].w = 256u;
    return 1u;
  }
  for (p = 0; p < n; p++) {
    o[p].w = (o[p].w * 256u + total / 2u) / total;
    acc += o[p].w;
  }
  if (acc != 256u) { /* rounding drift lands on the heaviest source pixel */
    UINT32 best = 0;
    UINT32 bv = 0;

    for (p = 0; p < n; p++) {
      if (o[p].w > bv) {
        bv = o[p].w;
        best = p;
      }
    }
    if (acc < 256u) {
      o[best].w += 256u - acc;
    } else if (o[best].w >= acc - 256u) {
      o[best].w -= acc - 256u;
    }
  }
  return n;
}

/* Rasterise one bitmap glyph into a `cell` x `cell` coverage map. ASCII comes
 * from the 5x7 table and sits on the bottom of the 16 row cell the way
 * draw_ascii places it; everything else comes from the packed 16x16 rows. */
static const UINT8 *aa_build(UINT32 cp, UINT32 cell) {
  UINT8         m[ND_CJK_H][ND_CJK_W];
  UINT32        i;
  UINT32        j;
  UINT32        slot = ND_AA_SLOTS;
  UINT32        oldest = 0xFFFFFFFFu;
  nd_aa_slot_t *e;

  for (i = 0; i < ND_CJK_H; i++) {
    for (j = 0; j < ND_CJK_W; j++) m[i][j] = 0u;
  }

  if (cp < 0x80u) {
    UINT32       w = 8u;
    const UINT8 *rows = 0;

    if (face_uses_unifont_ascii() != 0 && g_font_data != 0) {
      rows = font_bitmap_find(cp, &w, 1);
    }
    if (rows != 0) {
      /* Novus Mono: the 8x16 Unifont half-width ASCII cell, so Latin and
       * hanzi come from one table and one baseline inside the line. */
      if (w > ND_CJK_W) w = ND_CJK_W;
      for (i = 0; i < ND_CJK_H; i++) {
        UINT16 bits = (UINT16)(((UINT16)rows[i * 2u] << 8) | rows[i * 2u + 1u]);

        for (j = 0; j < w; j++) {
          if ((bits & (UINT16)(0x8000u >> j)) != 0u) m[i][j] = 1u;
        }
      }
    } else {
      const UINT8 *bits5 = nd_font_rows((UINT8)cp);
      UINT32       top = ND_BITMAP_ASCII_TOP;

      for (i = 0; i < ND_GLYPH_H; i++) {
        for (j = 0; j < ND_GLYPH_W; j++) {
          if ((bits5[i] & (UINT8)(1u << (4u - j))) != 0u) m[top + i][j] = 1u;
        }
      }
    }
  } else {
    UINT32       w = ND_CJK_W;
    const UINT8 *rows = font_bitmap_find(cp, &w, 0);

    if (rows == 0) {
      return 0;
    }
    if (w > ND_CJK_W) w = ND_CJK_W;
    for (i = 0; i < ND_CJK_H; i++) {
      UINT16 bits = (UINT16)(((UINT16)rows[i * 2u] << 8) | rows[i * 2u + 1u]);

      for (j = 0; j < w; j++) {
        if ((bits & (UINT16)(0x8000u >> j)) != 0u) m[i][j] = 1u;
      }
    }
  }

  for (i = 0; i < ND_AA_SLOTS; i++) {
    if (g_aa[i].used == 0u) {
      slot = i;
      break;
    }
    if (g_aa[i].used < oldest) {
      oldest = g_aa[i].used;
      slot = i;
    }
  }
  e = &g_aa[slot];
  e->cp = cp;
  e->cell = cell;
  e->used = ++g_aa_clock;

  for (i = 0; i < cell; i++) {
    aa_w_t wy[ND_AA_WMAX];
    UINT32 ny = aa_axis(cell, i, ND_CJK_H, wy);
    UINT32 a;

    for (j = 0; j < cell; j++) {
      aa_w_t wx[ND_AA_WMAX];
      UINT32 nx = aa_axis(cell, j, ND_CJK_W, wx);
      UINT32 cov = 0;
      UINT32 lev;
      UINT32 x;

      for (a = 0; a < ny; a++) {
        for (x = 0; x < nx; x++) {
          if (m[wy[a].i][wx[x].i] != 0u) {
            cov += wy[a].w * wx[x].w;
          }
        }
      }
      lev = (cov * 255u + 32768u) >> 16;
      lev = (lev * (510u - lev)) / 255u;
      e->cov[i * cell + j] = (UINT8)lev;
    }
  }
  return e->cov;
}

static const UINT8 *aa_lookup(UINT32 cp, UINT32 cell) {
  UINT32 i;

  for (i = 0; i < ND_AA_SLOTS; i++) {
    if (g_aa[i].used != 0u && g_aa[i].cp == cp && g_aa[i].cell == cell) {
      g_aa[i].used = ++g_aa_clock;
      return g_aa[i].cov;
    }
  }
  return aa_build(cp, cell);
}

/* Antialiased variant of nd_glyph_find: returns a coverage map for any
 * codepoint the UI can draw. An outline face is rasterised when one is
 * loaded; otherwise the bitmap is blurred and sampled into the same shape, so
 * "no .ttf dropped into /Novus/font" no longer means "no antialiasing". */
/* Pick the raster cell for a text scale: one em is ND_CJK_W pixels, and
 * larger text is rasterised larger rather than magnified, up to three times
 * the base cell. `*k` is the cache cell multiplier (1, 2 or 3) and `*blk`
 * how many pixels each coverage cell covers on screen; k is chosen as a
 * divisor of scale so the glyph fills the requested size exactly. */
static void font_glyph_cell(UINT32 scale, UINT32 *k, UINT32 *blk) {
  UINT32 kk;

  if (scale == 0u) {
    scale = 1u;
  }
  if (scale % 3u == 0u) {
    kk = 3u;
  } else if (scale % 2u == 0u) {
    kk = 2u;
  } else {
    kk = 1u;
  }
  if (kk > scale) {
    kk = scale;
  }
  if (kk > 3u) {
    kk = 3u;
  }
  *k = kk;
  *blk = scale / kk;
}

/* Antialiased variant of nd_glyph_find: returns a coverage map for any
 * codepoint the UI can draw. An outline face is rasterised when one is
 * loaded; otherwise the bitmap is blurred and sampled into the same shape, so
 * "no .ttf dropped into /Novus/font" no longer means "no antialiasing". */
/* `*px` is the cell in pixels, `*blk` how many pixels each coverage cell
 * covers on screen. */
const UINT8 *nd_glyph_gray(UINT32 cp, UINT32 scale, UINT32 *px,
                           UINT32 *blk) {
  UINT32 k;
  UINT32 b;
  UINT32 cell;

  if (scale == 0u) {
    scale = 1u;
  }
  font_glyph_cell(scale, &k, &b);
  cell = ND_CJK_W * k;
  if (cp >= 0x20u && face_is_outline() != 0 && nd_ttf_active() != 0) {
    UINT32       wide = cell;
    const UINT8 *gray = nd_ttf_glyph_gray(cp, cell, &wide);

    if (gray != 0) {
      if (px != 0) {
        *px = cell;
      }
      if (blk != 0) {
        *blk = b;
      }
      return gray;
    }
  }
  /* No outline face is loaded, or the face loaded but does not cover this
   * codepoint. The bitmap gets the same treatment so the console, the
   * wizard and every window are antialiased on a stock install. */
  if (cp >= 0x20u) {
    const UINT8 *cov = aa_lookup(cp, cell);

    if (cov != 0) {
      if (px != 0) {
        *px = cell;
      }
      if (blk != 0) {
        *blk = b;
      }
      return cov;
    }
  }
  return 0;
}

/* Boot-time proof that the bitmap path behaves at both sizes: rasterise one Han
 * glyph and one Latin glyph through the call the renderer uses. At 1x the copy
 * is one-to-one and every ink pixel must land on 255; at 2x the upscale must
 * produce pixels that are neither fully on nor fully off. A 2x run with no grey
 * means the synthesis fell back to a threshold and large text is aliased. */
static void nd_font_gray_selftest(void) {
  static const UINT32 probes[2] = {0x4E2Du /* 中 */, 0x41u /* A */};
  static const UINT32 scales[2] = {1u, 2u};
  UINT32 s;
  UINT32 p;

  for (s = 0; s < 2u; s++) {
    for (p = 0; p < 2u; p++) {
      UINT32       px = 0u;
      UINT32       blk = 0u;
      const UINT8 *cov = nd_glyph_gray(probes[p], scales[s], &px, &blk);
      UINT32       soft = 0u;
      UINT32       ink = 0u;
      UINT32       full = 0u;
      UINT32       i;

      if (cov == 0 || px == 0u) {
        kputs("[FONT] self-check U+");
        kputs_hex(probes[p]);
        kputs(": no coverage\n");
        continue;
      }
      for (i = 0; i < px * px; i++) {
        if (cov[i] != 0u) ink++;
        if (cov[i] == 255u) full++;
        if (cov[i] != 0u && cov[i] != 255u) soft++;
      }
      kputs("[FONT] self-check U+");
      kputs_hex(probes[p]);
      kputs(" @");
      kputs_hex(scales[s]);
      kputs("x: ");
      kputs_hex(px);
      kputs("px cell, ");
      kputs_hex(ink);
      kputs(" covered, ");
      kputs_hex(full);
      kputs(" solid, ");
      kputs_hex(soft);
      kputs(" antialiased\n");
      if (scales[s] != 1u && soft == 0u) {
        kputs("[FONT] self-check: upscaled text has no grey, aliased\n");
      }
    }
  }
}

static const UINT8 *font_bitmap_find(UINT32 cp, UINT32 *wide,
                                     int allow_ascii) {
  UINT16       slot;
  UINT32       byte;
  UINT32       bit;
  UINT32       rank;
  UINT32       i;
  const UINT8 *valid;

  if (g_font_data == NULL) {
    UINT32 lo = 0, hi = sizeof(g_fallback_font) / sizeof(g_fallback_font[0]);

    if (cp < 0x80u) {
      return 0;
    }
    while (lo < hi) {
      UINT32 mid = lo + (hi - lo) / 2;
      if (cp < g_fallback_font[mid].cp) hi = mid;
      else if (cp > g_fallback_font[mid].cp) lo = mid + 1;
      else {
        if (wide != 0) *wide = g_fallback_font[mid].wide;
        return g_fallback_font[mid].bits;
      }
    }
    return 0;
  }
  if ((allow_ascii == 0 && cp < 0x80u) || cp < 0x20u || cp > 0x10FFFFu) {
    return 0;
  }
  slot = g_uni_page[cp >> 8];
  if (slot == ND_UNI_EMPTY) {
    return 0;
  }
  byte = (cp & 0xFFu) >> 3;
  bit = cp & 7u;
  valid = &g_uni_valid[(UINT32)slot * 32u];
  if ((valid[byte] & (UINT8)(1u << bit)) == 0u) {
    return 0;
  }
  rank = 0;
  for (i = 0; i < byte; i++) {
    rank += popcount8(valid[i]);
  }
  rank += popcount8((UINT8)(valid[byte] & (UINT8)((1u << bit) - 1u)));
  if (wide != 0) {
    *wide = ((g_uni_wide[(UINT32)slot * 32u + byte] & (UINT8)(1u << bit)) != 0u)
                ? ND_CJK_ADV
                : 8u;
  }
  return g_font_data + (g_uni_base[slot] + rank) * ND_UNI_GLYPH_BYTES;
}

const UINT8 *nd_glyph_find(UINT32 cp, UINT32 *wide) {
  /* A selected outline face wins over the shipped bitmap table: the user
   * dropped it there (or picked a built-in sans face) precisely to change
   * how text looks. Any codepoint the face does not cover falls through to
   * the bitmap paths below, so a Latin-only face does not lose CJK. */
  if (cp >= 0x20u && face_is_outline() != 0 && nd_ttf_active() != 0) {
    const UINT8 *rows = nd_ttf_glyph(cp, wide);

    if (rows != 0) {
      return rows;
    }
  }
  return font_bitmap_find(cp, wide, face_uses_unifont_ascii());
}

/* Binary search over the generated advance ranges. The table starts at
 * U+0080; ASCII keeps its own 5x7 face and 6 pixel cell. */
UINT32 nd_uni_adv(UINT32 cp) {
  UINT32 lo = 0;
  UINT32 hi = g_uni_width_count;
  UINT32 ttf;

  if (cp < 0x20u) {
    return 0u;
  }
  /* The advance must come from whatever face actually draws the glyph,
   * otherwise a loaded face renders into a column width taken from the
   * bitmap table and the text drifts apart. */
  if (face_is_outline() != 0) {
    ttf = nd_ttf_advance(cp);
    if (ttf != 0u) {
      return ttf;
    }
  }
  if (cp < 0x80u) {
    /* Novus Mono uses Unifont's 8 px half-width Latin cell so terminal
     * columns line up with the 8/16 px Unicode cells; the compact face
     * keeps the original 5x7 6 px cell. */
    return (face_uses_unifont_ascii() != 0) ? 8u : (UINT32)ND_FONT_ADV;
  }
  while (lo < hi) {
    UINT32 mid = (lo + hi) / 2u;

    if (cp < g_uni_width[mid].start) {
      hi = mid;
    } else if (cp > g_uni_width[mid].end) {
      lo = mid + 1u;
    } else {
      return g_uni_width[mid].adv;
    }
  }
  return 8u;
}

UINT32 nd_char_adv(UINT32 cp, UINT32 scale) {
  if (scale == 0u) {
    scale = 1u;
  }
  return nd_uni_adv(cp) * scale;
}

UINT32 nd_text_width(const char *text, UINT32 scale) {
  const char *p = nd_lang_tr(text);
  UINT32      w = 0;

  if (text == 0 || scale == 0u) {
    return 0;
  }
  while (p != 0 && *p != '\0') {
    UINT32 cp = nd_utf8_next(&p);

    w += nd_char_adv(cp, scale);
  }
  return w;
}

UINT32 nd_text_width_n(const char *text, UINT32 bytes, UINT32 scale) {
  const char *p = text;
  const char *end;
  UINT32      w = 0;

  if (text == 0 || scale == 0u) {
    return 0;
  }
  end = text + bytes;
  while (p < end && *p != '\0') {
    UINT32 cp = nd_utf8_next(&p);

    if (p > end) {
      break; /* the range ended inside a sequence: stop before it */
    }
    w += nd_char_adv(cp, scale);
  }
  return w;
}

/* One 16-row cell for every printable string, whatever face draws it.
 * Latin-only text used to report a 7-row cell and then rely on the old
 * bottom-flush ASCII bitmap to land in it with a negative y offset; that
 * made mixed lines put Latin at a different baseline from hanzi and broke
 * as soon as the ASCII bitmap moved onto the shared baseline. The grey
 * renderer always builds a 16-row cell, so report the same height here. */
UINT32 nd_text_height(const char *text, UINT32 scale) {
  const char *p = nd_lang_tr(text);
  UINT32      h = (scale != 0u) ? ND_GLYPH_H * scale : ND_GLYPH_H;
  UINT32      uni = (scale != 0u) ? ND_CJK_H * scale : ND_CJK_H;

  if (p == 0) {
    return h;
  }
  while (p != 0 && *p != '\0') {
    UINT32 cp = nd_utf8_next(&p);

    if (cp >= 0x20u) {
      return (h > uni) ? h : uni;
    }
  }
  return h;
}

UINT32 nd_font_height(UINT32 scale) { return (scale != 0u) ? ND_GLYPH_H * scale : 0u; }

/* ---- TrueType faces from the system tree -------------------------------- */

#define FONT_CAND_MAX 8u

typedef struct {
  char   name[FONT_CAND_MAX][NOVUSFS_NAME_MAX];
  UINT32 n;
} font_cands_t;

static UINT8 *g_ttf_file; /* user drop-in face bytes: owned here */
static UINT64 g_ttf_size;
static char   g_ttf_name[NOVUSFS_NAME_MAX];

static char font_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int font_is_sfnt(const char *name) {
  UINT32 len = 0;
  const char *ext;

  while (name[len] != '\0') {
    len++;
  }
  if (len < 5u) {
    return 0;
  }
  ext = name + len - 4u;
  if (ext[0] != '.') {
    return 0;
  }
  if (font_lower(ext[1]) != 't') {
    return 0;
  }
  if (font_lower(ext[2]) == 't' && font_lower(ext[3]) == 'f') {
    return 1; /* .ttf */
  }
  if (font_lower(ext[2]) == 't' && font_lower(ext[3]) == 'c') {
    return 1; /* .ttc */
  }
  if (font_lower(ext[2]) == 'o' && font_lower(ext[3]) == 'f') {
    return 1; /* .otf */
  }
  return 0;
}

static void font_collect(void *ctx, UINT32 ino, const char *name) {
  font_cands_t *c = (font_cands_t *)ctx;
  UINT32        i = 0;

  (void)ino;
  if (c->n >= FONT_CAND_MAX || font_is_sfnt(name) == 0) {
    return;
  }
  while (name[i] != '\0' && i + 1u < NOVUSFS_NAME_MAX) {
    c->name[c->n][i] = name[i];
    i++;
  }
  c->name[c->n][i] = '\0';
  c->n++;
}

static int font_load_one(struct novusfs_fs *fs, const char *dir,
                         const char *name) {
  char   path[96];
  UINT32 ino;
  UINT64 size = 0;
  UINT16 mode = 0;
  UINT8 *buf;
  INT64  n;
  UINT32 k = 0;
  UINT32 i = 0;
  int    rc;

  while (dir[k] != '\0' && k + 1u < sizeof(path)) {
    path[k] = dir[k];
    k++;
  }
  if (k > 0u && k + 1u < sizeof(path) && path[k - 1u] != '/') {
    path[k++] = '/';
  }
  while (name[i] != '\0' && k + 1u < sizeof(path)) {
    path[k++] = name[i++];
  }
  path[k] = '\0';

  ino = novusfs_lookup_path(fs, NOVUSFS_ROOT_INO, path);
  if (ino == 0) {
    return -1;
  }
  if (novusfs_stat(fs, ino, &size, &mode) != 0 || size < 64u ||
      size > (32u * 1024u * 1024u)) {
    kputs("[FONT] ");
    kputs(path);
    kputs(": size out of range, skipped\n");
    return -1;
  }
  buf = (UINT8 *)kmalloc(size);
  if (buf == NULL) {
    kputs("[FONT] ");
    kputs(path);
    kputs(": no memory for ");
    kputs_hex(size);
    kputs(" bytes\n");
    return -1;
  }
  n = novusfs_read(fs, ino, 0, buf, size);
  if (n < 0 || (UINT64)n != size) {
    kputs("[FONT] ");
    kputs(path);
    kputs(": read failed\n");
    kfree(buf);
    return -1;
  }
  rc = nd_ttf_load_image(buf, size, name);
  if (rc != 0) {
    kfree(buf);
    return -1;
  }
  if (g_ttf_file != NULL) {
    kfree(g_ttf_file); /* replace the previous user face */
  }
  g_ttf_file = buf;
  g_ttf_size = size;
  for (i = 0; i < sizeof(g_ttf_name) - 1u && name[i] != '\0'; i++) {
    g_ttf_name[i] = name[i];
  }
  g_ttf_name[i] = '\0';
  g_face_user = 1u; /* a user drop-in wins until a config selects a built-in */
  kputs("[FONT] outline face ");
  kputs(name);
  kputs(": ");
  kputs_hex(size);
  kputs(" bytes, ");
  kputs_hex(nd_ttf_glyph_count());
  kputs(" glyphs, ");
  kputs_hex(ND_CJK_ADV);
  kputs("px cell\n");
  /* Boot-time proof that the outline path really produces ink: rasterise
   * one Han glyph and one Latin glyph through the same call the renderer
   * uses, and report the number of set bits in each cell. A zero here
   * means the face loaded but nothing would be drawn. */
  {
    static const UINT32 probes[2] = {0x4E2Du /* 中 */, 0x41u /* A */};
    UINT32 p;

    for (p = 0; p < 2u; p++) {
      UINT32 wide = 0u;
      const UINT8 *cell = nd_ttf_glyph(probes[p], &wide);
      UINT32 ink = 0u;
      UINT32 i;

      if (cell == NULL) {
        continue;
      }
      for (i = 0; i < 32u; i++) {
        UINT8 v = cell[i];

        while (v != 0u) {
          ink += (v & 1u);
          v = (UINT8)(v >> 1);
        }
      }
      kputs("[FONT] self-check U+");
      kputs_hex(probes[p]);
      kputs(": ");
      kputs_hex(wide);
      kputs("px advance, ");
      kputs_hex(ink);
      kputs(" covered pixels\n");
    }
  }
  return 0;
}

/* Scan the drop folder (and the older fonts folder) for a usable outline
 * face. Files are tried in directory order: the first one that parses wins,
 * which is why a bad download does not disable the whole feature. */
int nd_font_load_ttf(struct novusfs_fs *fs) {
  static font_cands_t cands;
  static const char  *dirs[2] = {NVUS_FONT_DIR, "/Novus/fonts"};
  UINT32              d;
  UINT32              i;

  if (fs == NULL) {
    return -1;
  }
  for (d = 0; d < 2u; d++) {
    UINT32 dir_ino = novusfs_lookup_path(fs, NOVUSFS_ROOT_INO, dirs[d]);

    if (dir_ino == 0) {
      continue;
    }
    cands.n = 0;
    (void)novusfs_dir_readdir(fs, dir_ino, font_collect, &cands);
    if (cands.n == 0u) {
      if (d == 0u) {
        kputs("[FONT] " NVUS_FONT_DIR ": no .ttf/.otf present, bitmap font in use\n");
      }
      continue;
    }
    for (i = 0; i < cands.n; i++) {
      if (font_load_one(fs, dirs[d], cands.name[i]) == 0) {
        return 0;
      }
    }
  }
  return -1;
}

/* ---- built-in family selection ----------------------------------------- */

UINT32 nd_font_face_count(void) { return ND_FACE_COUNT; }

const char *nd_font_face_id(UINT32 index) {
  return (index < ND_FACE_COUNT) ? g_faces[index].id : 0;
}

const char *nd_font_face_label(UINT32 index) {
  return (index < ND_FACE_COUNT) ? g_faces[index].label : 0;
}

const char *nd_font_current_id(void) {
  return (g_face_user != 0u) ? "user" : g_faces[g_face_index].id;
}

const char *nd_font_current_label(void) {
  return (g_face_user != 0u) ? "User Font" : g_faces[g_face_index].label;
}

/* Case-insensitive, length-bounded compare used for config tokens. */
static int font_id_eq(const char *a, UINT32 n, const char *b) {
  UINT32 i = 0;

  while (i < n && b[i] != '\0') {
    char ca = font_lower(a[i]);
    char cb = font_lower(b[i]);

    if (ca != cb) {
      return 0;
    }
    i++;
  }
  return i == n && b[i] == '\0';
}

int nd_font_select_index(UINT32 index) {
  if (index >= ND_FACE_COUNT) {
    return -1;
  }
  if (g_faces[index].kind == ND_FACE_OUTLINE) {
    if (g_builtin_data == 0 || g_builtin_size < 64u) {
      kputs("[FONT] built-in outline data is not present\n");
      return -1;
    }
    if (nd_ttf_load_image_style(g_builtin_data, g_builtin_size,
                                g_faces[index].label,
                                g_faces[index].style) != 0) {
      kputs("[FONT] built-in outline face failed to load\n");
      return -1;
    }
  }
  g_face_user = 0u;
  g_face_index = index;
  kputs("[FONT] active face ");
  kputs(g_faces[index].id);
  kputs(" (");
  kputs(g_faces[index].label);
  kputs("), A=");
  kputs_hex(nd_char_adv('A', 1u));
  kputs("px space=");
  kputs_hex(nd_char_adv(' ', 1u));
  kputs("px\n");
  return 0;
}

int nd_font_select(const char *id) {
  UINT32 i;

  if (id == 0) {
    return -1;
  }
  /* Trim ASCII whitespace at both ends so a config line with CR/LF or
   * indentation selects the same face as the bare id. */
  {
    UINT32 start = 0;
    UINT32 end = 0;

    while (id[start] == ' ' || id[start] == '\t' || id[start] == '\r' ||
           id[start] == '\n') {
      start++;
    }
    while (id[start + end] != '\0') {
      end++;
    }
    while (end > 0u && (id[start + end - 1u] == ' ' ||
                        id[start + end - 1u] == '\t' ||
                        id[start + end - 1u] == '\r' ||
                        id[start + end - 1u] == '\n')) {
      end--;
    }
    if (end == 0u) {
      return -1;
    }
    if (font_id_eq(&id[start], end, "user") != 0) {
      if (g_ttf_file == 0) {
        return -1;
      }
      if (nd_ttf_load_image_style(g_ttf_file, g_ttf_size, g_ttf_name,
                                  ND_TTF_STYLE_REGULAR) != 0) {
        return -1;
      }
      g_face_user = 1u;
      kputs("[FONT] active face user (");
      kputs(g_ttf_name);
      kputs(")\n");
      return 0;
    }
    if (font_id_eq(&id[start], end, "legacy") != 0) {
      return nd_font_select_index(ND_FACE_COMPACT);
    }
    for (i = 0; i < ND_FACE_COUNT; i++) {
      if (font_id_eq(&id[start], end, g_faces[i].id) != 0) {
        return nd_font_select_index(i);
      }
    }
  }
  return -1;
}

void nd_font_set_builtin_face(const UINT8 *data, UINT64 size) {
  g_builtin_data = data;
  g_builtin_size = size;
}

/* Read /Novus/fonts/font.cfg. Returns 1 when a valid choice was applied. */
static int font_apply_config(struct novusfs_fs *fs) {
  char   raw[64];
  UINT32 ino;
  UINT64 size = 0;
  UINT16 mode = 0;
  INT64  n;
  UINT32 i;
  UINT32 len;
  UINT32 start = 0;
  UINT32 end;

  if (fs == 0) {
    return 0;
  }
  ino = novusfs_lookup_path(fs, NOVUSFS_ROOT_INO, NVUS_FONT_CFG);
  if (ino == 0) {
    return 0;
  }
  if (novusfs_stat(fs, ino, &size, &mode) != 0 || size == 0 ||
      size >= sizeof(raw)) {
    kputs("[FONT] " NVUS_FONT_CFG ": invalid size, ignored\n");
    return 0;
  }
  n = novusfs_read(fs, ino, 0, raw, size);
  if (n < 0 || (UINT64)n != size) {
    kputs("[FONT] " NVUS_FONT_CFG ": read failed, ignored\n");
    return 0;
  }
  len = (UINT32)size;
  raw[len] = '\0';
  /* Stop at the first comment / newline / NUL. */
  for (i = 0; i < len; i++) {
    if (raw[i] == '#' || raw[i] == '\r' || raw[i] == '\n' ||
        raw[i] == '\0') {
      raw[i] = '\0';
      len = i;
      break;
    }
  }
  while (start < len && (raw[start] == ' ' || raw[start] == '\t')) {
    start++;
  }
  end = len;
  while (end > start && (raw[end - 1u] == ' ' || raw[end - 1u] == '\t')) {
    end--;
  }
  raw[end] = '\0';
  if (end == start) {
    return 0;
  }
  if (nd_font_select(&raw[start]) == 0) {
    kputs("[FONT] " NVUS_FONT_CFG ": selected ");
    kputs(nd_font_current_id());
    kputs("\n");
    return 1;
  }
  kputs("[FONT] " NVUS_FONT_CFG ": unknown face, using default\n");
  return 0;
}

void nd_font_init_builtin(struct novusfs_fs *fs) {
  static UINT8 listed;

  if (listed == 0u) {
    kputs("[FONT] built-in faces: sans, sans-bold, mono, mono-compact\n");
    listed = 1u;
  }
  /* An explicit config file always wins, including over a user drop-in
   * font, so a broken download cannot keep the chosen UI face away. */
  if (font_apply_config(fs) != 0) {
    return;
  }
  if (g_face_user != 0u) {
    kputs("[FONT] user drop-in face active: ");
    kputs(g_ttf_name);
    kputs("\n");
    return;
  }
  if (g_builtin_data != 0 && g_builtin_size >= 64u) {
    if (nd_font_select_index(ND_FACE_SANS) == 0) {
      return;
    }
  }
  g_face_user = 0u;
  g_face_index = ND_FACE_COMPACT;
  kputs("[FONT] built-in outline unavailable, using Novus Mono Compact\n");
}
