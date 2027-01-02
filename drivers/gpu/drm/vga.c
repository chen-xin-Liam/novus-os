/**
 * Novus OS - VGA text mode console driver (80x25, buffer at 0xB8000).
 */

#include "vga.h"
#include "cpu.h"
#include "serial.h"
#include "klog.h"
#include "vga_font.h"
#include "nd_input.h"

#define VGA_WIDTH  80
#define VGA_HEIGHT 25
#define VGA_MEM    ((volatile UINT16 *)0xB8000)

#define VGA_CRTC_INDEX 0x3D4
#define VGA_CRTC_DATA  0x3D5

static UINTN vga_col;
static UINTN vga_row;
static UINT8 vga_attr = 0x07;

/* B-19: the hardware cursor was repositioned for every character, and every
 * one of those updates is four writes to the CRTC ports at 0x3D4/0x3D5. On a
 * laptop those legacy ports are trapped by the platform firmware, where one
 * access costs about a millisecond - measured on the EliteBook, one line of
 * ninety characters cost 65 ms of a boot that never needed to show a cursor
 * (the VGA text plane is not even on the glass under GOP). So the cost is
 * measured once, and the cursor is either driven once per line or not at
 * all. The text buffer itself is untouched: what a machine with a real VGA
 * output sees is identical, just written in one go. */
#define VGA_SLOW_CYCLES 100000ULL /* ~40 us at 2.5 GHz: far above a real CRTC write */

static int    g_vga_cursor_off;
static int    g_vga_cursor_due;
static int    g_vga_text_off;   /* B-23: the text plane itself is trapped */
static UINT64 g_vga_cost;
static UINT64 g_vga_store_cost;

static UINT64 vga_rdtsc(void) {
  UINT32 lo, hi;

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((UINT64)hi << 32) | (UINT64)lo;
}

UINT64 vga_io_cost(void) { return g_vga_cost; }

UINT64 vga_store_cost(void) { return g_vga_store_cost; }

int vga_is_quiet(void) { return g_vga_cursor_off; }

static UINT16 vga_entry(char c, UINT8 attr) {
  return (UINT16)(((UINT16)attr << 8) | (UINT8)c);
}

static void vga_update_cursor(void) {
  UINT16 pos = (UINT16)(vga_row * VGA_WIDTH + vga_col);
  io_out8(VGA_CRTC_INDEX, 0x0E);
  io_out8(VGA_CRTC_DATA, (UINT8)(pos >> 8));
  io_out8(VGA_CRTC_INDEX, 0x0F);
  io_out8(VGA_CRTC_DATA, (UINT8)(pos & 0xFF));
}

void vga_clear(void) {
  UINTN i;
  for (i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++) {
    VGA_MEM[i] = vga_entry(' ', vga_attr);
  }
  vga_col = 0;
  vga_row = 0;
}

void vga_init(void) {
  UINT64 t0;
  UINT64 t1;

  /* One cursor update, timed: four port accesses, so the per-access cost is
   * a quarter of it. */
  t0 = vga_rdtsc();
  vga_update_cursor();
  t1 = vga_rdtsc();
  g_vga_cost = (t1 - t0) / 4u;
  g_vga_cursor_off = (g_vga_cost > VGA_SLOW_CYCLES) ? 1 : 0;
  g_vga_cursor_due = 0;
  vga_clear();
  /* B-23: and the text plane itself. 0xB8000 is a legacy reservation; under
   * GOP the panel never shows it, but a firmware that traps the region still
   * charges for every character written into it. Sixteen stores to the
   * bottom-right cell, which vga_clear has just blanked anyway. */
  {
    UINT32 k;

    t0 = vga_rdtsc();
    for (k = 0u; k < 16u; k++) {
      VGA_MEM[VGA_WIDTH * VGA_HEIGHT - 1u] = vga_entry(' ', vga_attr);
    }
    t1 = vga_rdtsc();
    g_vga_store_cost = (t1 - t0) / 16u;
    g_vga_text_off = (g_vga_store_cost > VGA_SLOW_CYCLES) ? 1 : 0;
  }
  if (g_vga_cursor_off == 0) {
    vga_update_cursor();
  }
}

void vga_set_color(UINT8 attr) {
  vga_attr = attr;
}

/* Shift the whole screen up by one line and blank the last row. */
static void vga_scroll(void) {
  UINTN i;
  for (i = 0; i < VGA_WIDTH * (VGA_HEIGHT - 1); i++) {
    VGA_MEM[i] = VGA_MEM[i + VGA_WIDTH];
  }
  for (i = VGA_WIDTH * (VGA_HEIGHT - 1); i < VGA_WIDTH * VGA_HEIGHT; i++) {
    VGA_MEM[i] = vga_entry(' ', vga_attr);
  }
  vga_row = VGA_HEIGHT - 1;
}

void vga_putc(char c) {
  if (g_vga_text_off != 0) {
    /* Nothing on the panel reads this plane, and this machine charges a
     * millisecond a character to write it. Keep the bookkeeping (the row
     * counter is what a later fbcon handoff reads) and skip the stores. */
    if (c == '\n' || vga_col >= VGA_WIDTH) {
      vga_col = 0;
      vga_row++;
    } else if (c != '\r') {
      vga_col++;
    }
    if (vga_row >= VGA_HEIGHT) {
      vga_row = VGA_HEIGHT - 1;
    }
    return;
  }
  if (c == '\n') {
    vga_col = 0;
    vga_row++;
    g_vga_cursor_due = 1;
  } else if (c == '\r') {
    vga_col = 0;
  } else {
    VGA_MEM[vga_row * VGA_WIDTH + vga_col] = vga_entry(c, vga_attr);
    vga_col++;
    if (vga_col >= VGA_WIDTH) {
      vga_col = 0;
      vga_row++;
      g_vga_cursor_due = 1;
    }
  }
  if (vga_row >= VGA_HEIGHT) {
    vga_scroll();
    g_vga_cursor_due = 1;
  }
  /* B-19: once a line, not once a character. */
  if (g_vga_cursor_due != 0) {
    g_vga_cursor_due = 0;
    if (g_vga_cursor_off == 0) {
      vga_update_cursor();
    }
  }
}

void vga_puts(const char *s) {
  while (*s) {
    vga_putc(*s++);
  }
}

/* ------------------------------------------------------------------ */
/* Pure-text console for the text-only editions (server).              */
/*                                                                     */
/* The UEFI firmware leaves the GPU in a GOP graphics mode, so the     */
/* legacy VGA text plane at 0xB8000 is not on the glass. Entering      */
/* standard mode 3 (80x25, 16 colours, the BIOS text mode) puts the    */
/* hardware back into text mode: no framebuffer, no NovusDisplay, no   */
/* font stack - the VGA character ROM draws the glyphs. When the       */
/* machine has no VGA text mode at all the console stays on the        */
/* serial line (vga_text_active() == 0).                               */
/* ------------------------------------------------------------------ */

static int g_vga_text_active;
static int g_vga_log_off;

int vga_text_active(void) { return g_vga_text_active; }

/* ANSI console state for vga_con_out(). */
static int g_esc;        /* 0 none, 1 after ESC, 2 after ESC[ */
static int g_esc_num;
static int g_esc_param;
static UINT8 g_attr = 0x0F; /* bright white on black */

/* The 16-colour VGA text palette indices for SGR 30..37 / 90..97. */
static const UINT8 sgr_fg[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };

static void vga_clear_line_from_cursor(void) {
  UINTN i = vga_row * VGA_WIDTH + vga_col;
  UINTN end = vga_row * VGA_WIDTH + VGA_WIDTH;
  while (i < end) {
    VGA_MEM[i] = vga_entry(' ', g_attr);
    i++;
  }
}

static void vga_esc_end(int final) {
  int p = (g_esc_param == 0) ? 1 : g_esc_param;
  switch (final) {
  case 'J':
    if (g_esc_param == 2 || g_esc_param == 3) {
      vga_clear();
      vga_update_cursor();
    }
    break;
  case 'H':
  case 'f':
    vga_col = 0;
    vga_row = 0;
    vga_update_cursor();
    break;
  case 'G':
    vga_col = (UINTN)(p - 1);
    if (vga_col >= VGA_WIDTH) {
      vga_col = VGA_WIDTH - 1;
    }
    vga_update_cursor();
    break;
  case 'C':
    vga_col += (UINTN)p;
    if (vga_col >= VGA_WIDTH) {
      vga_col = VGA_WIDTH - 1;
    }
    vga_update_cursor();
    break;
  case 'D':
    vga_col = (vga_col > (UINTN)p) ? vga_col - (UINTN)p : 0;
    vga_update_cursor();
    break;
  case 'A':
    vga_row = (vga_row > (UINTN)p) ? vga_row - (UINTN)p : 0;
    vga_update_cursor();
    break;
  case 'B':
    vga_row += (UINTN)p;
    if (vga_row >= VGA_HEIGHT) {
      vga_row = VGA_HEIGHT - 1;
    }
    vga_update_cursor();
    break;
  case 'K':
    vga_clear_line_from_cursor();
    break;
  case 'm': {
    /* SGR: only the foreground colour is kept (the text plane is 16
     * colours, one attribute byte per cell). */
    int code = g_esc_num;
    if (code == 0 || code == 39) {
      g_attr = 0x0F;
    } else if (code >= 30 && code <= 37) {
      g_attr = sgr_fg[code - 30];
    } else if (code >= 90 && code <= 97) {
      g_attr = (UINT8)(sgr_fg[code - 90] | 0x08);
    }
    break;
  }
  default:
    break;
  }
  g_esc = 0;
  g_esc_num = 0;
  g_esc_param = 0;
}

/* Write a shell byte stream to the VGA text plane with the small ANSI
 * subset nsh emits (SGR colours, cursor movement, clear, erase-line),
 * mirrored to the serial line. */
void vga_con_out(const UINT8 *buf, UINT32 len) {
  UINT32 i;

  for (i = 0u; i < len; i++) {
    UINT8 b = buf[i];

    if (g_esc != 0) {
      if (g_esc == 1) {
        if (b == '[') {
          g_esc = 2;
          g_esc_num = 0;
          g_esc_param = 0;
        } else {
          g_esc = 0;
        }
        continue;
      }
      if (b >= '0' && b <= '9') {
        g_esc_num = g_esc_num * 10 + (int)(b - '0');
        if (g_esc_num > 9999) {
          g_esc_num = 9999;
        }
      } else if (b == ';') {
        g_esc_param = g_esc_num;
        g_esc_num = 0;
      } else if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')) {
        vga_esc_end((int)b);
      } else {
        g_esc = 0;
        g_esc_num = 0;
        g_esc_param = 0;
      }
      continue;
    }
    if (b == 0x1Bu) {
      g_esc = 1;
      continue;
    }
    if (b == '\n') {
      vga_col = 0;
      vga_row++;
      if (vga_row >= VGA_HEIGHT) {
        vga_scroll();
      }
    } else if (b == '\r') {
      vga_col = 0;
    } else if (b == '\b' || b == 0x7Fu) {
      if (vga_col > 0) {
        vga_col--;
        VGA_MEM[vga_row * VGA_WIDTH + vga_col] = vga_entry(' ', g_attr);
      }
    } else if (b == '\t') {
      UINTN to = (vga_col / 8u + 1u) * 8u;
      while (vga_col < to && vga_col < VGA_WIDTH) {
        VGA_MEM[vga_row * VGA_WIDTH + vga_col] = vga_entry(' ', g_attr);
        vga_col++;
      }
    } else if (b >= 0x20u) {
      if (vga_col >= VGA_WIDTH) {
        vga_col = 0;
        vga_row++;
        if (vga_row >= VGA_HEIGHT) {
          vga_scroll();
        }
      }
      VGA_MEM[vga_row * VGA_WIDTH + vga_col] = vga_entry((char)b, g_attr);
      vga_col++;
    }
  }
  vga_update_cursor();
}

/* ---- PS/2 keyboard for the text console (polled, set 1) ---------- */

static UINT8 g_kbd_shift;
static UINT8 g_kbd_ctrl;
static UINT8 g_kbd_e0;
static UINT8 g_kbd_queue[64];
static UINT32 g_kbd_qn;

static const char kbd_map[0x60] = {
  0, 0x1B, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
  '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
  0, 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
  0, '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
  '*', 0, ' '
};
static const char kbd_map_shift[0x60] = {
  0, 0x1B, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
  '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
  0, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
  0, '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
  '*', 0, ' '
};

static void kbd_push(UINT8 b) {
  if (g_kbd_qn < sizeof(g_kbd_queue)) {
    g_kbd_queue[g_kbd_qn++] = b;
  }
}

static void kbd_handle_scancode(UINT8 sc) {
  UINT8 make = (UINT8)(sc & 0x7Fu);
  UINT8 released = (UINT8)(sc & 0x80u);

  if (sc == 0xE0u) {
    g_kbd_e0 = 1u;
    return;
  }
  if (g_kbd_e0) {
    g_kbd_e0 = 0u;
    if (released) {
      return;
    }
    /* Arrows / editing keys travel as the ANSI sequences a terminal
     * sends, which is what nsh's line editor reads. */
    switch (make) {
    case 0x48: kbd_push(0x1Bu); kbd_push('['); kbd_push('A'); break;
    case 0x50: kbd_push(0x1Bu); kbd_push('['); kbd_push('B'); break;
    case 0x4D: kbd_push(0x1Bu); kbd_push('['); kbd_push('C'); break;
    case 0x4B: kbd_push(0x1Bu); kbd_push('['); kbd_push('D'); break;
    case 0x47: kbd_push(0x1Bu); kbd_push('['); kbd_push('H'); break;
    case 0x4F: kbd_push(0x1Bu); kbd_push('['); kbd_push('F'); break;
    case 0x53: kbd_push(0x1Bu); kbd_push('['); kbd_push('3');
               kbd_push('~'); break;
    default: break;
    }
    return;
  }
  if (make == 0x2Au || make == 0x36u) {
    g_kbd_shift = (UINT8)(released ? 0u : 1u);
    return;
  }
  if (make == 0x1Du) {
    g_kbd_ctrl = (UINT8)(released ? 0u : 1u);
    return;
  }
  if (released || make >= 0x60u) {
    return;
  }
  {
    char c = g_kbd_shift ? kbd_map_shift[make] : kbd_map[make];
    if (c == 0) {
      return;
    }
    if (g_kbd_ctrl != 0u) {
      if (c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 1);
      } else if (c >= 'A' && c <= 'Z') {
        c = (char)(c - 'A' + 1);
      } else {
        return;
      }
    }
    kbd_push((UINT8)c);
  }
}

static void kbd_poll(void) {
  UINT32 guard = 0u;
  while (guard++ < 32u) {
    UINT8 st = io_in8(0x64u);
    if ((st & 0x01u) == 0u) {
      break;
    }
    {
      UINT8 data = io_in8(0x60u);
      if ((st & 0x20u) != 0u) {
        continue; /* aux port: mouse, not the keyboard */
      }
      kbd_handle_scancode(data);
    }
  }
}

/* SYS_CONSOLE read for the display console: PS/2 keyboard only, so the
 * display and the serial line have separate input streams. Non-blocking. */
UINT32 vga_con_read(UINT8 *buf, UINT32 len) {
  UINT32 n = 0u;

  if (g_kbd_qn == 0u) {
    kbd_poll();
  }
  while (g_kbd_qn > 0u && n < len) {
    buf[n++] = g_kbd_queue[0];
    {
      UINT32 i;
      for (i = 1u; i < g_kbd_qn; i++) {
        g_kbd_queue[i - 1u] = g_kbd_queue[i];
      }
    }
    g_kbd_qn--;
  }
  return n;
}

/* Load the 8x16 character generator into VGA plane 2 (the text-mode font
 * RAM). OVMF never runs the legacy VGA BIOS, so the font plane is empty
 * and QEMU/real hardware would draw blank glyphs. This is text-mode
 * character generator memory, not a graphics framebuffer. */
static void vga_load_font(void) {
  volatile UINT8 *win = (volatile UINT8 *)0xA0000;
  UINT32 ch;
  UINT32 r;

  io_out8(0x3C4u, 0x02u); /* sequencer: map mask = plane 2 only */
  io_out8(0x3C5u, 0x04u);
  io_out8(0x3C4u, 0x04u); /* memory mode: ext mem, odd/even disabled */
  io_out8(0x3C5u, 0x06u);
  io_out8(0x3CEu, 0x00u); /* graphics: set/reset off */
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x01u);
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x02u);
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x03u); /* data rotate: none */
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x04u); /* read mode 0 */
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x05u); /* write mode 0, memory map A0000 128K */
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x06u);
  io_out8(0x3CFu, 0x00u);
  io_out8(0x3CEu, 0x08u); /* bit mask: all bits */
  io_out8(0x3CFu, 0xFFu);

  /* Each glyph occupies 32 dwords in plane 2; rows 0..15 live at dword
   * offset 32*ch + r. With odd/even disabled a byte store at aperture
   * offset D lands in plane 2 of dword D. */
  for (ch = 0u; ch < 256u; ch++) {
    for (r = 0u; r < 16u; r++) {
      win[32u * ch + r] = k_vga_font[ch * 16u + r];
    }
  }
}

/* Enter VGA text mode 3 (80x25, 16 colours). Returns 1 when the CRTC
 * readback confirms the mode took effect. */
int vga_text_mode(void) {
  static const UINT8 seq[5] = { 0x03, 0x00, 0x03, 0x00, 0x02 };
  static const UINT8 crtc[25] = {
    0x5F, 0x4F, 0x50, 0x82, 0x55, 0x81, 0xBF, 0x1F,
    0x00, 0x4F, 0x0D, 0x0E, 0x00, 0x00, 0x00, 0x00,
    0x9C, 0x8E, 0x8F, 0x28, 0x1F, 0x96, 0xB9, 0xA3, 0xFF
  };
  static const UINT8 gfx[9] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0E, 0x00, 0xFF
  };
  /* Attribute controller: identity mapping (attribute n -> DAC entry n).
   * The DAC entries below are then the actual 16-colour text palette,
   * so attribute 0x0F is white, 0x0C red, 0x0A green, 0x09 blue. */
  static const UINT8 attr[21] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
    0x0C, 0x00, 0x0F, 0x08, 0x00
  };
  static const UINT8 dac[16 * 3] = {
    0,0,0,  0,0,3,  0,3,0,  0,3,3,   /* black blue green cyan */
    3,0,0,  3,0,3,  3,2,0,  2,2,2,   /* red magenta brown gray */
    1,1,1,  1,1,3,  1,3,1,  1,3,3,   /* dgray bblue bgreen bcyan */
    3,1,1,  3,1,3,  3,3,1,  3,3,3    /* bred bmagenta yellow white */
  };
  UINT32 i;
  UINT8  rb;

  /* QEMU stdvga / Bochs VBE: OVMF leaves the adapter in a VBE graphics
   * mode, and while VBE is enabled the legacy mode-3 register writes have
   * no effect on the scanout. Disable VBE first (harmless no-op on cards
   * without the extension - the port simply ignores the write). */
  io_out16(0x1CEu, 4u); /* VBE_DISPI_INDEX_ENABLE */
  io_out16(0x1CFu, 0u); /* disabled */
  /* Character generator first (plane 2), then the mode 3 register set
   * below restores the text plane programming it temporarily borrowed. */
  vga_load_font();
  io_out8(0x3C2u, 0x67u); /* misc output: colour, 80x25, 25 MHz */
  for (i = 0u; i < 5u; i++) {
    io_out8(0x3C4u, (UINT8)i);
    io_out8(0x3C5u, seq[i]);
  }
  io_out8(0x3D4u, 0x11u); /* unlock CRTC registers 0..7 */
  io_out8(0x3D5u, (UINT8)(crtc[0x11] & 0x7Fu));
  for (i = 0u; i < 25u; i++) {
    io_out8(0x3D4u, (UINT8)i);
    io_out8(0x3D5u, crtc[i]);
  }
  for (i = 0u; i < 9u; i++) {
    io_out8(0x3CEu, (UINT8)i);
    io_out8(0x3CFu, gfx[i]);
  }
  (void)io_in8(0x3DAu); /* reset the attribute controller flip-flop */
  for (i = 0u; i < 21u; i++) {
    io_out8(0x3C0u, (UINT8)i);
    io_out8(0x3C0u, attr[i]);
  }
  io_out8(0x3C0u, 0x20u); /* enable video */
  /* 6-bit DAC palette (R,G,B) for the 16 text colours. OVMF does not run
   * the legacy VGA BIOS, so the palette has to be loaded explicitly. */
  io_out8(0x3C8u, 0u);
  for (i = 0u; i < sizeof(dac); i++) {
    io_out8(0x3C9u, dac[i]);
  }

  /* Readback: CRTC register 0 (horizontal total) is 0x5F in mode 3. */
  io_out8(0x3D4u, 0x00u);
  rb = io_in8(0x3D5u);
  {
    UINT16 vbe;
    io_out16(0x1CEu, 4u);
    vbe = io_in16(0x1CFu);
    if (vbe != 0u) {
      klog_emit(KLOG_WARN, "[CON] VBE still enabled after disable");
    }
  }
  g_vga_text_active = (rb == 0x5Fu) ? 1 : 0;
  if (g_vga_text_active) {
    vga_col = 0;
    vga_row = 0;
    g_attr = 0x0F;
    vga_clear();
    g_vga_cursor_off = 0;
    g_vga_text_off = 0;
    vga_update_cursor();
  }
  return g_vga_text_active;
}

/* Called when the console shell takes over the display: clear the kernel
 * boot log off the glass and stop mirroring later kernel log lines (they
 * still go to the serial line), so shell output never overlaps with logs. */
void vga_text_takeover(void) {
  g_vga_log_off = 1;
  g_attr = 0x0F;
  g_esc = 0;
  g_esc_num = 0;
  g_esc_param = 0;
  vga_clear();
  vga_update_cursor();
}

int vga_log_off(void) { return g_vga_log_off; }

/* Bottom-right "Initialize xxx, load xxx" hint during kernel loading.
 * Writes only the last row, without touching the cursor or the log rows. */
void vga_boot_status(const char *init, const char *load) {
  char line[80];
  UINTN n = 0u;
  const char *p = "Initialize ";
  UINTN col;

  if (g_vga_text_active == 0 || init == 0 || load == 0) {
    return;
  }
  while (*p != '\0' && n + 1u < sizeof(line)) line[n++] = *p++;
  p = init;
  while (*p != '\0' && n + 1u < sizeof(line)) line[n++] = *p++;
  p = ", load ";
  while (*p != '\0' && n + 1u < sizeof(line)) line[n++] = *p++;
  p = load;
  while (*p != '\0' && n + 1u < sizeof(line)) line[n++] = *p++;
  line[n] = '\0';
  col = (n >= VGA_WIDTH) ? 0u : VGA_WIDTH - n;
  for (UINTN i = 0u; i < n; i++) {
    VGA_MEM[(VGA_HEIGHT - 1u) * VGA_WIDTH + col + i] =
      vga_entry(line[i], 0x0Au); /* bright green status */
  }
}

/* Feed a key event from the USB HID boot keyboard into the text console
 * queue (graphics/nd_input.c is not compiled in the text-only editions,
 * so gfxstub.c routes nd_input_feed_key() here). */
void vga_con_feed_key(UINT32 key, UINT8 mods) {
  if (key == ND_KEY_ENTER || key == (UINT32)'\n' || key == (UINT32)'\r') {
    kbd_push(0x0du);
    return;
  }
  if (key == ND_KEY_TAB) {
    kbd_push(0x09u);
    return;
  }
  if (key == ND_KEY_BACK) {
    kbd_push(0x08u);
    return;
  }
  if (key == ND_KEY_ESC) {
    kbd_push(0x1Bu);
    return;
  }
  if (key == ND_KEY_DELETE) {
    kbd_push(0x1Bu); kbd_push('['); kbd_push('3'); kbd_push('~');
    return;
  }
  if (key == ND_KEY_LEFT || key == ND_KEY_RIGHT ||
      key == ND_KEY_UP || key == ND_KEY_DOWN ||
      key == ND_KEY_HOME || key == ND_KEY_END) {
    char c = (key == ND_KEY_LEFT) ? 'D' : (key == ND_KEY_RIGHT) ? 'C'
           : (key == ND_KEY_UP) ? 'A' : (key == ND_KEY_DOWN) ? 'B'
           : (key == ND_KEY_HOME) ? 'H' : 'F';
    kbd_push(0x1Bu); kbd_push('['); kbd_push((UINT8)c);
    return;
  }
  if (key >= ND_KEY_BASE) {
    return;
  }
  if ((mods & ND_MOD_CTRL) != 0u) {
    UINT32 c = key;
    if (c >= 'a' && c <= 'z') {
      kbd_push((UINT8)(c - 'a' + 1u));
    } else if (c >= 'A' && c <= 'Z') {
      kbd_push((UINT8)(c - 'A' + 1u));
    }
    return;
  }
  if (key < 0x20u) {
    return;
  }
  /* UTF-8 encode so CJK / non-ASCII input survives the console queue. */
  if (key < 0x80u) {
    kbd_push((UINT8)key);
  } else if (key < 0x800u) {
    kbd_push((UINT8)(0xC0u | (key >> 6u)));
    kbd_push((UINT8)(0x80u | (key & 0x3Fu)));
  } else if (key < 0x10000u) {
    kbd_push((UINT8)(0xE0u | (key >> 12u)));
    kbd_push((UINT8)(0x80u | ((key >> 6u) & 0x3Fu)));
    kbd_push((UINT8)(0x80u | (key & 0x3Fu)));
  } else {
    kbd_push((UINT8)(0xF0u | (key >> 18u)));
    kbd_push((UINT8)(0x80u | ((key >> 12u) & 0x3Fu)));
    kbd_push((UINT8)(0x80u | ((key >> 6u) & 0x3Fu)));
    kbd_push((UINT8)(0x80u | (key & 0x3Fu)));
  }
}
