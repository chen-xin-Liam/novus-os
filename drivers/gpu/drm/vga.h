/**
 * Novus OS - VGA text mode console (80x25, buffer at 0xB8000).
 */

#ifndef NOVUS_VGA_H
#define NOVUS_VGA_H

#include "uefi.h"

void vga_init(void);
void vga_clear(void);
void vga_putc(char c);
void vga_puts(const char *s);
void vga_set_color(UINT8 attr);

/* Pure-text console (server edition): enter mode 3, ANSI output, PS/2
 * keyboard input. vga_text_mode() returns 1 when the CRTC readback
 * confirms text mode is on the glass. */
int  vga_text_mode(void);
int  vga_text_active(void);
void vga_text_takeover(void); /* clear screen, stop kernel log mirroring */
int  vga_log_off(void);
int  vga_gop_active(void);
void vga_boot_status(const char *init, const char *load); /* bottom-right hint */
void vga_con_out(const UINT8 *buf, UINT32 len);
UINT32 vga_con_read(UINT8 *buf, UINT32 len);
void vga_con_feed_key(UINT32 key, UINT8 mods);

/* B-19: the measured cost of one CRTC port access, and whether the hardware
 * cursor was given up because that cost is pathological. */
UINT64 vga_io_cost(void);
/* Cycles per store into the 0xB8000 text plane, measured at init. */
UINT64 vga_store_cost(void);
int vga_is_quiet(void);

#endif /* NOVUS_VGA_H */
