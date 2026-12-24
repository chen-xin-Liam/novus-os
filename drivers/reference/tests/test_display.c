/**
 * Host unit tests for the Novus reference display drivers.
 */

#include <stdio.h>
#include <string.h>
#include "gop_fb.h"
#include "vga_console.h"

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

typedef struct {
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION modes[3];
  UINT32                               current;
  UINT32                               set_calls;
} fake_gop_t;

static EFI_STATUS EFIAPI fake_query(EFI_GRAPHICS_OUTPUT_PROTOCOL *this,
                                    UINT32 num, UINTN *size,
                                    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info) {
  fake_gop_t *f = (fake_gop_t *)this->Blt;
  if (num >= 3u)
    return 1;
  *size = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  *info = &f->modes[num];
  return 0;
}

static EFI_STATUS EFIAPI fake_set(EFI_GRAPHICS_OUTPUT_PROTOCOL *this,
                                  UINT32 num) {
  fake_gop_t *f = (fake_gop_t *)this->Blt;
  if (num >= 3u)
    return 1;
  f->current = num;
  f->set_calls++;
  return 0;
}

typedef struct {
  UINT32 x, y, w, h, calls;
} flush_record_t;

static VOID fake_flush(UINT32 x, UINT32 y, UINT32 w, UINT32 h, VOID *ctx) {
  flush_record_t *r = (flush_record_t *)ctx;
  r->x              = x;
  r->y              = y;
  r->w              = w;
  r->h              = h;
  r->calls++;
}

static UINT8  fake_out8_log[64];
static UINT32 fake_out8_len;

static VOID fake_out8(UINT16 port, UINT8 value, VOID *ctx) {
  (VOID) port;
  (VOID) ctx;
  if (fake_out8_len < sizeof(fake_out8_log)) {
    fake_out8_log[fake_out8_len++] = value;
  }
}

static int test_surface(void) {
  UINT8              buf[16u * 8u * 4u];
  ref_surface_t      s;
  ref_rect_t         r                  = {2u, 1u, 4u, 2u};
  ref_color_t        red                = {0x11u, 0x22u, 0x33u, 0xFFu};
  ref_color_t        blue               = {0x44u, 0x55u, 0x66u, 0xFFu};
  static const UINT8 glyph[16]          = {0x80u, 0x40u};
  static const UINT8 src[16u * 8u * 3u] = {9u, 8u, 7u};

  memset(buf, 0, sizeof(buf));
  CHECK(ref_surface_init(&s, buf, 16u, 8u, 16u * 4u, 32u, REF_FMT_RGBX8));
  CHECK(!ref_surface_init(&s, NULL, 16u, 8u, 64u, 32u, REF_FMT_RGBX8));
  CHECK(!ref_surface_init(&s, buf, 0u, 8u, 64u, 32u, REF_FMT_RGBX8));

  ref_surface_fill(&s, &r, red);
  CHECK(buf[(1u * 16u + 2u) * 4u] == 0x11u);
  CHECK(buf[(2u * 16u + 5u) * 4u + 2u] == 0x33u);
  CHECK(buf[(3u * 16u + 2u) * 4u] == 0u); /* outside clipped rect */

  ref_surface_put_pixel(&s, 20u, 20u, blue); /* out of bounds: no-op */
  ref_surface_rect(&s, &(ref_rect_t){0u, 0u, 16u, 8u}, blue);
  CHECK(buf[(1u * 16u + 0u) * 4u] == 0x44u); /* left border */
  CHECK(buf[(1u * 16u + 2u) * 4u] == 0x11u); /* interior untouched */

  ref_surface_blit(&s, &(ref_rect_t){0u, 0u, 16u, 8u}, src, 16u * 3u);
  CHECK(buf[0] == 9u && buf[1] == 8u && buf[2] == 7u);

  ref_surface_scroll(&s, 1u, red);
  CHECK(buf[(7u * 16u + 0u) * 4u] == 0x11u);
  CHECK(buf[0] == 0u); /* scrolled one row up */

  ref_surface_draw_glyph(&s, 0u, 0u, glyph, blue, red);
  CHECK(buf[0] == 0x44u && buf[4u] == 0x11u);
  CHECK(buf[(1u * 16u + 1u) * 4u] == 0x44u);
  printf("display.surface: PASS\n");
  return 0;
}

static int test_gop(void) {
  fake_gop_t                        f    = {0};
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {0};
  EFI_GRAPHICS_OUTPUT_PROTOCOL      gop  = {0};
  UINT8                             fb[128u * 48u * 4u];
  ref_surface_t                     s;
  UINT32                            picked = 99u;
  flush_record_t                    rec    = {0};

  f.modes[0].HorizontalResolution = 800u;
  f.modes[0].VerticalResolution   = 600u;
  f.modes[0].PixelFormat          = PixelBltOnly;
  f.modes[0].PixelsPerScanLine    = 800u;
  f.modes[1].HorizontalResolution = 1024u;
  f.modes[1].VerticalResolution   = 768u;
  f.modes[1].PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  f.modes[1].PixelsPerScanLine    = 1024u;
  f.modes[2].HorizontalResolution = 128u;
  f.modes[2].VerticalResolution   = 48u;
  f.modes[2].PixelFormat          = PixelRedGreenBlueReserved8BitPerColor;
  f.modes[2].PixelsPerScanLine    = 128u;
  gop.QueryMode                   = fake_query;
  gop.SetMode                     = fake_set;
  gop.Blt                         = &f;
  gop.Mode                        = &mode;
  mode.MaxMode                    = 3u;
  mode.FrameBufferBase            = (UINTN)(UINTN)fb;
  mode.FrameBufferSize            = sizeof(fb);

  CHECK(ref_gop_pick_mode(&gop, 1024u, 768u, &picked) == REF_OK);
  CHECK(picked == 1u);
  CHECK(ref_gop_pick_mode(&gop, 128u, 48u, &picked) == REF_OK);
  CHECK(picked == 2u);
  CHECK(ref_gop_attach(&gop, 2u, fb, &s) == REF_OK);
  CHECK(f.current == 2u && f.set_calls == 1u);
  CHECK(s.width == 128u && s.height == 48u && s.stride == 128u * 4u);
  CHECK(s.format == REF_FMT_RGBX8);
  CHECK(ref_gop_attach(&gop, 0u, fb, &s) == REF_ERR_NODEV); /* BltOnly */

  ref_gop_present(&s, &(ref_rect_t){4u, 5u, 10u, 6u}, fake_flush, &rec);
  CHECK(rec.calls == 1u && rec.x == 4u && rec.y == 5u &&
        rec.w == 10u && rec.h == 6u);
  printf("display.gop-fb: PASS\n");
  return 0;
}

static int test_vga_text(void) {
  UINT16         cells[REF_VGA_COLS * REF_VGA_ROWS];
  ref_io_t       io = {0};
  ref_vga_text_t v;
  char           line[REF_VGA_COLS + 1u];
  UINT32         i;

  memset(cells, 0, sizeof(cells));
  io.out8 = fake_out8;
  ref_vga_text_init(&v, cells, &io, REF_VGA_FG_WHITE);
  ref_vga_text_clear(&v);
  CHECK(cells[0] == (UINT16)(0x20u | (REF_VGA_FG_WHITE << 8)));

  ref_vga_text_puts(&v, "Novus");
  CHECK(cells[0] == (UINT16)('N' | (REF_VGA_FG_WHITE << 8)));
  CHECK(cells[4] == (UINT16)('s' | (REF_VGA_FG_WHITE << 8)));
  CHECK(v.x == 5u && v.y == 0u);
  CHECK(fake_out8_len >= 4u); /* CRTC cursor low/high pair */

  for (i = 0; i < REF_VGA_ROWS; ++i)
    ref_vga_text_putc(&v, '\n');
  CHECK(v.y == REF_VGA_ROWS - 1u);
  /* First line scrolled away; last line is blank attribute-filled. */
  CHECK(cells[0] == (UINT16)(0x20u | (REF_VGA_FG_WHITE << 8)));
  for (i = 0; i < REF_VGA_COLS; ++i) {
    line[i] = (char)(cells[(REF_VGA_ROWS - 1u) * REF_VGA_COLS + i] & 0xFFu);
  }
  line[REF_VGA_COLS] = '\0';
  CHECK(line[0] == ' ');
  printf("display.vga-console: PASS\n");
  return 0;
}

int main(void) {
  if (test_surface() || test_gop() || test_vga_text())
    return 1;
  printf("display: all reference tests passed\n");
  return 0;
}
