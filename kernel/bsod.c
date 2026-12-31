/**
 * Novus OS - kernel stop screen.
 *
 * This module is deliberately self-contained. It owns one static snapshot,
 * draws straight into the display surface and presents one full frame. It
 * never allocates, never takes an IPC path and never waits on a scheduler
 * primitive, so it is safe to call from a fault handler with interrupts
 * already disabled.
 */

#include "bsod.h"
#include "debug_dump.h"
#include "kernel.h"
#include "klog.h"
#include "irq.h"
#include "nd.h"
#include "cpu.h"

#define BSOD_SEQ_TIMEOUT    300u  /* ticks (~3 s at the 10 ms timer tick) */
#define BSOD_SEQ_TABS       5u
#define BSOD_SEQ_SHIFTS     2u

#define BSOD_C_BG_TOP   ND_RGB(0, 0, 170)
#define BSOD_C_BG_BOT   ND_RGB(0, 0, 112)
#define BSOD_C_BAR      ND_RGB(0, 0, 80)
#define BSOD_C_TEXT     ND_RGB(255, 255, 255)
#define BSOD_C_DIM      ND_RGB(192, 192, 220)
#define BSOD_C_LINE     ND_RGB(96, 96, 190)
#define BSOD_C_WARN     ND_RGB(255, 107, 107)

typedef struct {
  UINT32 code;
  UINT32 vector;
  UINT64 errcode;
  int has_exception;
  char short_name[48];
  char desc[2][96];
} bsod_snapshot_t;

static bsod_snapshot_t g_snap;
static volatile int g_active;
static volatile UINT32 g_ticks;
static volatile UINT8 g_mods;
static volatile UINT8 g_seq_tabs;
static volatile UINT8 g_seq_shifts;
static volatile UINT32 g_seq_start;

/* ------------------------------------------------------------------ */
/* Small formatters: no libc printf in the freestanding kernel.         */
/* ------------------------------------------------------------------ */

static char *bsod_copy(char *dst, const char *src) {
  while (*src != '\0') *dst++ = *src++;
  *dst = '\0';
  return dst;
}

static void bsod_hex64(char *out, UINT64 v) {
  static const char hx[] = "0123456789ABCDEF";
  UINT32 i;

  out[0] = '0';
  out[1] = 'x';
  for (i = 0u; i < 16u; i++) {
    out[2u + i] = hx[(UINT32)((v >> (60u - 4u * i)) & 0xFu)];
  }
  out[18] = '\0';
}

static void bsod_hex32(char *out, UINT32 v) {
  static const char hx[] = "0123456789ABCDEF";
  UINT32 i;

  out[0] = '0';
  out[1] = 'x';
  for (i = 0u; i < 8u; i++) {
    out[2u + i] = hx[(UINT32)((v >> (28u - 4u * i)) & 0xFu)];
  }
  out[10] = '\0';
}

static void bsod_label_hex(char *out, const char *label, UINT64 v) {
  bsod_hex64(bsod_copy(bsod_copy(out, label), " = "), v);
}

/* ------------------------------------------------------------------ */
/* Stop-code mapping. Keep DEBUG.md in sync with these six entries.    */
/* ------------------------------------------------------------------ */

static UINT32 bsod_code_for_vector(UINT32 vector) {
  switch (vector) {
  case 8u:  /* #DF  */
  case 12u: /* #SS  */
  case 17u: /* #AC  */
  case 19u: /* #XM  */
    return BSOD_BC_IRQL;
  case 14u: /* #PF  */
    return BSOD_BC_PAGE_FAULT;
  case 18u: /* #MC  */
    return BSOD_BC_WHEA;
  default:
    return BSOD_BC_KMODE_EXCEPTION;
  }
}

static void bsod_set_names(bsod_snapshot_t *s) {
  switch (s->code) {
  case BSOD_BC_PAGE_FAULT:
    bsod_copy(s->short_name, "PAGE_FAULT_IN_NONPAGED_AREA");
    bsod_copy(s->desc[0], "A thread referenced memory the kernel cannot map.");
    bsod_copy(s->desc[1], "Record the vector and error code when reporting this fault.");
    break;
  case BSOD_BC_IRQL:
    bsod_copy(s->short_name, "IRQL_NOT_LESS_OR_EQUAL");
    bsod_copy(s->desc[0], "A fault or invalid access occurred at elevated IRQL.");
    bsod_copy(s->desc[1], "Record the vector and error code when reporting this fault.");
    break;
  case BSOD_BC_WHEA:
    bsod_copy(s->short_name, "WHEA_UNCORRECTABLE_ERROR");
    bsod_copy(s->desc[0], "The CPU reported a machine-check exception.");
    bsod_copy(s->desc[1], "Hardware, microcode or a corrupt page table may be at fault.");
    break;
  case BSOD_BC_BAD_POOL:
    bsod_copy(s->short_name, "BAD_POOL_CALLER");
    bsod_copy(s->desc[0], "A kernel component panicked or exhausted its memory pool.");
    bsod_copy(s->desc[1], "Report the stop code shown above.");
    break;
  case BSOD_BC_MANUAL:
    bsod_copy(s->short_name, "MANUAL_STOP");
    bsod_copy(s->desc[0], "The stop screen was triggered from the keyboard.");
    bsod_copy(s->desc[1], "Press Ctrl+Alt+R to restart the machine.");
    break;
  default:
    bsod_copy(s->short_name, "KMODE_EXCEPTION_NOT_HANDLED");
    bsod_copy(s->desc[0], "An unhandled exception was raised in kernel mode.");
    bsod_copy(s->desc[1], "Record the vector and error code when reporting this fault.");
    break;
  }
}

/* ------------------------------------------------------------------ */
/* Snapshot and drawing                                                */
/* ------------------------------------------------------------------ */

static void bsod_init_snapshot(UINT32 code, bsod_snapshot_t *s) {
  memset(s, 0, sizeof(*s));
  s->code = code;
  bsod_set_names(s);
}

static void bsod_draw(nd_surface_t *s, const bsod_snapshot_t *snap) {
  char buf[64];
  INT32 W = s->w;
  INT32 H = s->h;
  INT32 y;
  INT32 footer_y = H - 40;

  nd_gradient_v(s, nd_rect(0, 0, W, H), BSOD_C_BG_TOP, BSOD_C_BG_BOT);

  /* Header band: sad face, product name and a compact stop-code chip. */
  nd_fill_rect(s, nd_rect(0, 0, W, 64), BSOD_C_BAR);
  nd_frame(s, nd_rect(16, 14, 52, 36), 2, BSOD_C_TEXT);
  nd_text(s, 26, 18, ":(", BSOD_C_TEXT, 2u);
  nd_text(s, 84, 14, "Novus OS", BSOD_C_TEXT, 2u);
  nd_text(s, 84, 40, "STOP / KERNEL FAULT", BSOD_C_WARN, 1u);
  bsod_hex32(buf, snap->code);
  if (W > 420) {
    nd_text(s, W - (INT32)nd_text_width(buf, 2u) - 20, 22, buf,
            BSOD_C_TEXT, 2u);
  }
  nd_hline(s, 0, W - 1, 64, BSOD_C_LINE);

  y = 84;
  nd_text(s, 24, y,
          "A problem has been detected and Novus OS has been stopped.",
          BSOD_C_TEXT, 1u);
  y += 23;
  bsod_hex32(buf, snap->code);
  nd_text(s, 24, y, buf, BSOD_C_TEXT, 2u);
  if (W > 520) {
    nd_text(s, 190, y + 4, snap->short_name, BSOD_C_TEXT, 2u);
  } else {
    nd_text(s, 24, y + 22, snap->short_name, BSOD_C_TEXT, 1u);
    y += 20;
  }
  y += 36;
  nd_text(s, 24, y, snap->desc[0], BSOD_C_DIM, 1u);
  y += 18;
  nd_text(s, 24, y, snap->desc[1], BSOD_C_DIM, 1u);
  y += 27;

  if (snap->has_exception && y + 50 < footer_y) {
    nd_hline(s, 24, W - 24, y, BSOD_C_LINE);
    y += 14;
    bsod_label_hex(buf, "VECTOR", snap->vector);
    nd_text(s, 24, y, buf, BSOD_C_TEXT, 1u);
    y += 18;
    bsod_label_hex(buf, "ERROR_CODE", snap->errcode);
    nd_text(s, 24, y, buf, BSOD_C_TEXT, 1u);
    y += 22;
  }
  /* Keep the recovery hint static: no network, storage or IPC in a fault. */
  if (y + 24 < footer_y && W >= 512) {
    nd_text(s, 24, y, "After reboot: nsh > help bsod", BSOD_C_DIM, 1u);
    y += 20;
    if (y + 18 < footer_y && W >= 672) {
      nd_text(s, 24, y, "https://github.com/chen-xin-Liam/novus-os#support",
              BSOD_C_DIM, 1u);
    }
  }

  nd_fill_rect(s, nd_rect(0, footer_y, W, 40), BSOD_C_BAR);
  nd_hline(s, 0, W - 1, footer_y, BSOD_C_LINE);
  nd_text(s, 24, footer_y + 12,
          "Press Ctrl+Alt+R to restart / 按 Ctrl+Alt+R 重启",
          BSOD_C_DIM, 1u);
}

/* ------------------------------------------------------------------ */
/* Reset and key handling                                              */
/* ------------------------------------------------------------------ */

/* In the stop screen interrupts stay off, so the regular reboot path's
 * disk standby would be unsafe. Use the legacy reset registers directly. */
static void bsod_hard_reset(void) {
  io_out8(0xCF9u, 0x06u);
  io_wait();
  io_out8(0x64u, 0xFEu);
  for (;;) {
    __asm__ volatile("pause");
  }
}

static void bsod_request_reset(void) {
  /* The hotkey fires from the timer interrupt (IF=0). The regular reboot
   * path starts with disk standby, which is unsafe there, so use the same
   * direct reset from both normal and stop-screen mode. */
  bsod_hard_reset();
}

static void bsod_seq_reset(void) {
  g_seq_tabs = 0u;
  g_seq_shifts = 0u;
  g_seq_start = g_ticks;
}

static void bsod_seq_key(UINT8 sc, UINT8 mods) {
  (void)mods;

  if (g_seq_tabs != 0u &&
      (g_ticks - g_seq_start) > BSOD_SEQ_TIMEOUT) {
    bsod_seq_reset();
  }

  if (sc == BSOD_SCAN_TAB) {
    if (g_seq_tabs < BSOD_SEQ_TABS) {
      if (g_seq_tabs == 0u) {
        g_seq_start = g_ticks;
      }
      g_seq_tabs++;
    } else {
      g_seq_tabs = 1u;
      g_seq_start = g_ticks;
    }
    g_seq_shifts = 0u;
    return;
  }
  if (sc == BSOD_SCAN_SHIFT_L || sc == BSOD_SCAN_SHIFT_R) {
    if (g_seq_tabs == BSOD_SEQ_TABS) {
      g_seq_shifts++;
      if (g_seq_shifts >= BSOD_SEQ_SHIFTS) {
        bsod_seq_reset();
        bsod_manual(BSOD_BC_MANUAL);
      }
    } else {
      bsod_seq_reset();
    }
    return;
  }
  bsod_seq_reset();
}

static void bsod_key_common(UINT8 sc, int down, UINT8 mods) {
  g_mods = mods;
  if (down == 0) {
    return;
  }
  if (sc == BSOD_SCAN_R &&
      (mods & (BSOD_MOD_CTRL | BSOD_MOD_ALT)) ==
          (BSOD_MOD_CTRL | BSOD_MOD_ALT)) {
    bsod_request_reset();
    return;
  }
  bsod_seq_key(sc, mods);
}

void bsod_key_hook(UINT8 sc, int down) {
  UINT8 mods = (UINT8)g_mods;

  if (sc == BSOD_SCAN_SHIFT_L || sc == BSOD_SCAN_SHIFT_R) {
    mods = down ? (UINT8)(mods | BSOD_MOD_SHIFT)
                : (UINT8)(mods & (UINT8)~BSOD_MOD_SHIFT);
  } else if (sc == BSOD_SCAN_CTRL) {
    mods = down ? (UINT8)(mods | BSOD_MOD_CTRL)
                : (UINT8)(mods & (UINT8)~BSOD_MOD_CTRL);
  } else if (sc == BSOD_SCAN_ALT) {
    mods = down ? (UINT8)(mods | BSOD_MOD_ALT)
                : (UINT8)(mods & (UINT8)~BSOD_MOD_ALT);
  }
  bsod_key_common(sc, down, mods);
}

void bsod_key_hook_mods(UINT8 sc, int down, UINT8 mods) {
  bsod_key_common(sc, down, mods);
}

void bsod_hotkey_tick(void) {
  g_ticks++;
}

int bsod_active(void) {
  return g_active;
}

/* Poll 8042 directly. Interrupts are already off and stay off, so no other
 * driver can consume the reset keystrokes before this loop sees them. */
static void bsod_wait_reboot(void) __attribute__((noreturn));

static void bsod_wait_reboot(void) {
  for (;;) {
    UINT8 st = io_in8(0x64u);

    if ((st & 1u) != 0u) {
      UINT8 b;

      /* Bit 5 marks a mouse byte: IRQs are off, so stale AUX data would
       * otherwise be decoded as keyboard scancodes. */
      if ((st & 0x20u) != 0u) {
        (void)io_in8(0x60u);
        continue;
      }
      b = io_in8(0x60u);
      if (b == 0xE0u || b == 0xE1u) {
        continue;
      }
      if ((b & 0x80u) != 0u) {
        bsod_key_hook((UINT8)(b & 0x7Fu), 0);
      } else {
        bsod_key_hook(b, 1);
      }
    }
    __asm__ volatile("pause");
  }
}

/* ------------------------------------------------------------------ */
/* Entry points                                                        */
/* ------------------------------------------------------------------ */

static void bsod_present(bsod_snapshot_t *s) __attribute__((noreturn));

static void bsod_present(bsod_snapshot_t *s) {
  nd_surface_t *surf;
  char line[sizeof("[BSOD] *** STOP: 0x00000000 ") + sizeof(s->short_name) +
            sizeof(" ***")];
  char *code = bsod_copy(line, "[BSOD] *** STOP: ");

  g_active = 1;
  (void)irq_save(); /* deliberately never restored: the stop is terminal */

  bsod_hex32(code, s->code);
  bsod_copy(bsod_copy(bsod_copy(code + 10, " "), s->short_name), " ***");
  klog_emit(KLOG_EMERG, line);

  {
    debug_dump_bsod_t dump;

    dump.code = s->code;
    dump.vector = s->vector;
    dump.errcode = s->errcode;
    dump.has_exception = s->has_exception;
    dump.short_name = s->short_name;
    debug_dump_capture(&dump);
  }

  surf = nd_canvas();
  if (surf != 0 && surf->px != 0 && surf->w > 320 && surf->h > 240) {
    nd_cursor_hide();
    bsod_draw(surf, s);
    nd_present(nd_rect(0, 0, surf->w, surf->h));
  } else {
    klog_emit(KLOG_ALERT, "[BSOD] framebuffer unavailable; serial log only");
  }
  bsod_wait_reboot();
}

void bsod_fault(UINT32 vector, UINT64 errcode) {
  bsod_snapshot_t *s = &g_snap;

  if (g_active != 0) {
    bsod_wait_reboot();
  }
  bsod_init_snapshot(bsod_code_for_vector(vector), s);
  s->vector = vector;
  s->errcode = errcode;
  s->has_exception = 1;
  bsod_present(s);
}

void bsod_manual(UINT32 code) {
  bsod_snapshot_t *s = &g_snap;

  if (g_active != 0) {
    bsod_wait_reboot();
  }
  bsod_init_snapshot(code, s);
  bsod_present(s);
}
