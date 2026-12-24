/**
 * Novus OS - VGA text console (clean-room implementation).
 *
 * Bounded, self-contained text output for pre-GOP diagnostics and text-mode
 * fallback. No firmware calls and no third-party source are used.
 */

#include "vga_console.h"

VOID ref_vga_text_init(ref_vga_text_t *v, UINT16 *text_mem,
                       const ref_io_t *io, UINT8 attr) {
  if (!v)
    return;
  *v = (ref_vga_text_t){0};
  if (io)
    v->io = *io;
  v->text_mem = text_mem;
  v->cols     = REF_VGA_COLS;
  v->rows     = REF_VGA_ROWS;
  v->attr     = attr ? attr : REF_VGA_FG_WHITE;
}

VOID ref_vga_text_set_attr(ref_vga_text_t *v, UINT8 attr) {
  if (v)
    v->attr = attr;
}

VOID ref_vga_text_clear(ref_vga_text_t *v) {
  UINT32 i;
  if (!v || !v->text_mem)
    return;
  for (i = 0; i < (UINT32)v->cols * (UINT32)v->rows; ++i) {
    v->text_mem[i] = (UINT16)(0x20u | ((UINT16)v->attr << 8));
  }
  v->x = 0;
  v->y = 0;
  ref_vga_text_set_cursor(v);
}

VOID ref_vga_text_scroll(ref_vga_text_t *v) {
  UINT32 row, col;
  if (!v || !v->text_mem)
    return;
  for (row = 0; row + 1u < v->rows; ++row) {
    for (col = 0; col < v->cols; ++col) {
      v->text_mem[row * v->cols + col] =
        v->text_mem[(row + 1u) * v->cols + col];
    }
  }
  for (col = 0; col < v->cols; ++col) {
    v->text_mem[(v->rows - 1u) * v->cols + col] =
      (UINT16)(0x20u | ((UINT16)v->attr << 8));
  }
  v->y = (UINT8)(v->rows - 1u);
}

VOID ref_vga_text_set_cursor(ref_vga_text_t *v) {
  UINT16 pos;
  if (!v || !v->io.out8)
    return;
  pos = (UINT16)((UINT16)v->y * v->cols + v->x);
  ref_out8(&v->io, REF_VGA_CRTC_INDEX, 0x0Eu);
  ref_out8(&v->io, REF_VGA_CRTC_DATA, (UINT8)((pos >> 8) & 0xFFu));
  ref_out8(&v->io, REF_VGA_CRTC_INDEX, 0x0Fu);
  ref_out8(&v->io, REF_VGA_CRTC_DATA, (UINT8)(pos & 0xFFu));
}

VOID ref_vga_text_putc(ref_vga_text_t *v, UINT8 ch) {
  if (!v || !v->text_mem)
    return;
  if (ch == '\r') {
    v->x = 0;
    return;
  }
  if (ch == '\n') {
    v->x = 0;
    if (++v->y >= v->rows)
      ref_vga_text_scroll(v);
    ref_vga_text_set_cursor(v);
    return;
  }
  if (ch == '\b') {
    if (v->x > 0u)
      v->x--;
    else if (v->y > 0u) {
      v->y--;
      v->x = (UINT8)(v->cols - 1u);
    }
    ref_vga_text_set_cursor(v);
    return;
  }
  if (ch < 0x20u || ch >= 0x7Fu)
    return;
  v->text_mem[(UINT32)v->y * v->cols + v->x] =
    (UINT16)(ch | ((UINT16)v->attr << 8));
  if (++v->x >= v->cols) {
    v->x = 0;
    if (++v->y >= v->rows)
      ref_vga_text_scroll(v);
  }
  ref_vga_text_set_cursor(v);
}

VOID ref_vga_text_puts(ref_vga_text_t *v, const char *s) {
  if (!v || !s)
    return;
  while (*s)
    ref_vga_text_putc(v, (UINT8)*s++);
}
