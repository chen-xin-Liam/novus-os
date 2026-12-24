/**
 * Novus OS - VGA text console reference driver (80x25, 16 colours).
 *
 * Text cell format is two bytes: ASCII glyph and an attribute byte
 * (4-bit foreground, 4-bit background, blink bit). Cursor geometry uses the
 * standard CRTC index/data port pair; all port access goes through ref_io_t.
 */

#ifndef NOVUS_REF_VGA_CONSOLE_H
#define NOVUS_REF_VGA_CONSOLE_H

#include "ref_io.h"

#define REF_VGA_TEXT_BASE 0x000B8000ULL
#define REF_VGA_CRTC_INDEX 0x3D4u
#define REF_VGA_CRTC_DATA  0x3D5u
#define REF_VGA_COLS 80u
#define REF_VGA_ROWS 25u

#define REF_VGA_FG_WHITE 0x07u
#define REF_VGA_FG_RED   0x0Cu
#define REF_VGA_FG_GREEN 0x0Au
#define REF_VGA_FG_BLUE  0x09u

typedef struct {
  ref_io_t io;
  UINT16  *text_mem;
  UINT8    cols;
  UINT8    rows;
  UINT8    attr;
  UINT8    x;
  UINT8    y;
} ref_vga_text_t;

VOID ref_vga_text_init(ref_vga_text_t *v, UINT16 *text_mem,
                       const ref_io_t *io, UINT8 attr);
VOID ref_vga_text_set_attr(ref_vga_text_t *v, UINT8 attr);
VOID ref_vga_text_clear(ref_vga_text_t *v);
VOID ref_vga_text_scroll(ref_vga_text_t *v);
VOID ref_vga_text_putc(ref_vga_text_t *v, UINT8 ch);
VOID ref_vga_text_puts(ref_vga_text_t *v, const char *s);
VOID ref_vga_text_set_cursor(ref_vga_text_t *v);

#endif /* NOVUS_REF_VGA_CONSOLE_H */
