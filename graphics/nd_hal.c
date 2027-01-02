/**
 * Novus OS - NovusDisplay hardware layer (M5).
 *
 * README 11.1 asks for one interface over the display hardware. Here the
 * hardware is a UEFI linear framebuffer: the boot stage reads the current
 * Graphics Output Protocol mode before ExitBootServices (the only time the
 * protocol can be called) and leaves the numbers in `g_disp`; the kernel
 * stage binds a surface straight to that physical range through the low
 * 4 GiB identity map.
 *
 * Presentation works the way a compositor on Windows does: the scene is
 * drawn into an off-screen buffer (nd_frame) and the finished rectangle is
 * copied to the glass once (nd_present). Two properties fall out of that:
 *
 *   - no intermediate state is ever visible, so dragging a window or
 *     rebuilding the shell after a theme change does not flicker;
 *   - the copy is one row-wise blit that can be started inside the
 *     display's vertical blank, so it does not cross the scanout and
 *     tear. The blank comes from the VGA status port when the firmware
 *     drives a VGA-compatible CRTC; when it does not, the blit still runs,
 *     just without the phase reference.
 *
 * The software pointer is an overlay on top of that present, not a
 * save-under patch of the framebuffer. Save-under forces the caller to
 * hide the arrow before every draw and put it back afterwards - the arrow
 * blinks for as long as the paint takes - and its saved pixels go stale as
 * soon as anything repaints the area underneath.
 *
 * If the firmware offered no usable linear framebuffer the layer reports
 * "none" and the VGA text console (vga.c) stays the only output - the
 * fallback the spec asks for. Boot messages always go there as well, so a
 * display failure never hides the reason.
 */

#include "kernel.h"
#include "mm.h"
#include "cpu.h"
#include "fbcon.h"
#include "nd.h"
#include "boot_scanout.h"
#include "serial.h"
#include <stddef.h>

#define ND_FB_MAX_WIDTH  8192u
#define ND_FB_MAX_HEIGHT 4320u
#define ND_LOW_4G       0x100000000ULL

#define ND_CURSOR_W 12
#define ND_CURSOR_H 20

/* VGA input status register 1: bit 3 is set while the CRTC is in vertical
 * retrace, i.e. while the display is not reading the framebuffer. */
#define ND_VGA_STATUS 0x3DAu
#define ND_VGA_VRETRACE 0x08u
/* How long a present may wait for the blank. This runs in the timer tick
 * with interrupts off, so a whole frame (~16 ms) would stall input and
 * serial; a fraction of one only shifts the copy into the blank when the
 * blank is about to start anyway. Tearing is not fully eliminated without
 * a hardware flip or a vblank interrupt - what this buys is that the
 * common large present (a dragged window, a theme switch) lands inside
 * the blank whenever its phase allows, and the row-wise blit that
 * follows is short enough to stay there. */
#define ND_BLANK_SPINS   64u
/* Hard time bound for the blank wait. The status port can be trapped by the
 * firmware, which turns one read into ~1 ms; a spin count alone therefore
 * cannot bound the wait. 250k cycles is about 100 us on a 2.5 GHz core. */
#define ND_BLANK_CYCLES 250000u
/* B-31: how long the one-shot retrace probe may take, in TSC cycles. The probe
 * has to see the bit both set and clear, which on a real CRTC means watching
 * for more than one frame - a fifth of a second of reads is not unreasonable
 * when each of them costs a microsecond. What is unreasonable is that the
 * count alone bounded it: 20000 reads of a port the firmware traps (the same
 * trap that made COM1 cost 0.76 ms a character on the EliteBook) is fifteen
 * seconds spent before the first frame, and the loop had no way to notice. So
 * the loop is bounded by time as well, and the verdict says which bound ended
 * it - "unavailable" after 40 ms and "unavailable" after 20000 reads are
 * different facts about the machine. */
#define ND_PROBE_CYCLES  100000000ULL /* 40 ms at 2.5 GHz, 100 ms at 1 GHz */
/* Presents smaller than this skip the wait. Kept above the cursor/icon size so
 * latency-sensitive pointer moves are not delayed, but low enough that the
 * common window drag repaint (a few hundred squared pixels) lands in the blank.
 * ~362x362 pixels. */
#define ND_BLANK_MIN_AREA 0x20000

/* .data, not .bss: kernel_entry zeroes .bss on the way into kmain, which
 * would erase exactly the mode the boot stage captured a moment earlier.
 * The section attribute keeps the linker from moving a zero-initialised
 * object back into the zeroed range. */
static nd_display_t g_disp __attribute__((section(".data")));
static nd_surface_t g_screen;
static int          g_screen_ready;

/* Compositor buffer. Allocated in nd_init() from the kernel heap; when that
 * fails the stack keeps working, one direct draw at a time, and says so. */
static nd_surface_t g_frame;
static int          g_frame_ok;

/* Vertical retrace probe: 0 not yet run, 1 usable, 2 not usable. */
static UINT8 g_retrace;
/* B-31: what the probe cost and how it ended - the read count and the
 * microseconds, reported on the same line as the verdict, because "no retrace
 * bit" on a machine whose every port read costs a millisecond is a different
 * statement about that machine than the same words on a machine where the reads
 * were free. */
static UINT32 g_retrace_probe_reads;
static UINT32 g_retrace_probe_us;

/* Used by the boot-time report above, defined with the pointer diagnostics
 * further down. */
static void hal_dec(UINT32 v);

/* ---- frame timing ----------------------------------------------------- */

static nd_frame_stats_t g_present_stats;
static UINT32           g_present_seq;

UINT64 nd_tsc(void) {
  UINT32 lo = 0;
  UINT32 hi = 0;

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((UINT64)hi << 32) | (UINT64)lo;
}

UINT64 nd_tsc_khz(void) {
  static UINT64 khz;
  UINT32 a = 0, b = 0, c = 0, d = 0;

  if (khz != 0u) {
    return khz;
  }
  cpuid(0u, 0u, &a, &b, &c, &d);
  if (a >= 0x15u) {
    UINT32 ea = 0, eb = 0, ec = 0;

    cpuid(0x15u, 0u, &ea, &eb, &ec, &d);
    if (ea != 0u && eb != 0u && ec != 0u) {
      khz = ((UINT64)eb * (UINT64)ec) / ((UINT64)ea * 1000u);
    }
  }
  if (khz == 0u && a >= 0x16u) {
    UINT32 mhz = 0;

    cpuid(0x16u, 0u, &mhz, &b, &c, &d);
    khz = (UINT64)mhz * 1000u;
  }
  return khz; /* 0 means "unknown": log cycles only, no invented time base */
}

/* Console-safe decimal writer: kputs_hex would make a cycle count unreadable
 * and a second serializer here would itself skew the measurement. */
static void nd_dec(UINT64 v) {  char  buf[24];
  UINT32 i = sizeof(buf) - 1u;

  buf[i] = '\0';
  do {
    buf[--i] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u && i != 0u);
  kputs(&buf[i]);
}

/* Temporary boot-stage bisect: real milliseconds per capture phase. The
 * clock comes from the boot stage through nd_boot_clock_set(); the kernel
 * build never calls it, so the probe falls back to the guest TSC. */
static UINT64 (*g_boot_clock)(void);

void nd_boot_clock_set(UINT64 (*fn)(void)) {
  g_boot_clock = fn;
}

static UINT64 cap_now(void) {
  return g_boot_clock != 0 ? g_boot_clock() : 0u;
}

static void cap_ms(const char *tag, UINT64 t0) {
  UINT64 now = cap_now();
  UINT64 cyc = nd_tsc() - t0;
  UINT64 khz = nd_tsc_khz();

  kputs("[CAP] ");
  kputs(tag);
  kputs(" ");
  if (now != 0u && now >= t0) {
    nd_dec(now - t0);
    kputs("ms real at ");
    nd_dec(now);
  } else {
    nd_dec(khz != 0u ? cyc / khz : cyc);
    kputs(khz != 0u ? "ms tsc\n" : "cyc\n");
  }
  kputs("\n");
}

void nd_frame_timing(const char *label, UINT64 t0, UINT64 t1,
                     UINT32 w, UINT32 h) {
  UINT64 cycles = (t1 >= t0) ? (t1 - t0) : 0u;
  UINT64 khz = nd_tsc_khz();

  /* B-34: per-frame timing is a boot instrument. Once the console is down to
   * the post-budget trickle a key press emits a handful of these, and each one
   * occupies the port for a tenth of a second - long enough to fill the
   * pending-line ring and push out the one line that says why a connect
   * failed. Measured frame times are for the boot, not for the desktop. */
  if (serial_is_quiet()) {
    return;
  }
  kputs("[NDF] ");
  kputs(label);
  kputs(" ");
  nd_dec(w);
  kputs("x");
  nd_dec(h);
  kputs(" cycles=");
  nd_dec(cycles);
  if (khz != 0u) {
    kputs(" us=");
    nd_dec((cycles * 1000u) / khz);
  }
  kputs("\n");
}

void nd_frame_stats(nd_frame_stats_t *out) {
  if (out != 0) {
    *out = g_present_stats;
  }
}

/* Map a framebuffer uncacheable and return a pointer to its first pixel.
 * mm_map_phys() accepts any physical address but aligns the mapping to a 2
 * MiB boundary, so the offset between fb_phys and that boundary is added
 * back: otherwise pixel (0,0) would land up to 2 MiB into the device. */
static int  g_fb_wc;

static void *nd_map_framebuffer(UINT64 phys, UINT64 size) {
  void *base;

  if (size == 0u) {
    size = 1u;
  }
  /* Say what the decision was made from, every time: the choice between the
   * identity window and a second mapping is the difference between a path
   * that draws on this machine and one that has never been exercised, and
   * the log should not leave it to be inferred from which line appears. */
  kputs("[ND] map: phys=");
  kputs_hex(phys);
  kputs(" size=");
  kputs_hex(size);
  kputs(" ram_top=");
  kputs_hex(mm_ram_top());
  kputs("\n");
  /* The framebuffer is inside the identity window: mm_init() already
   * described these pages, and marked the scanout range uncacheable when it
   * did. Use that address instead of building a second mapping - it is the
   * one the boot text console draws through, so it is known to work on the
   * hardware before the desktop ever paints. The devmap below is for a
   * framebuffer above ram_top (a card's VRAM aperture), which no identity
   * page covers. */
  /* The text console, when it started, is already drawing on this exact
   * scanout through a raw pointer - the boot log on the screen is the
   * proof. Take that pointer when it is the same framebuffer: no second
   * mapping, no cache-policy guesswork, and the address is one that has
   * demonstrably worked on this machine. */
  {
    void *console_fb = fbcon_framebuffer();

    if (console_fb != 0 && (UINT64)(UINTN)console_fb == phys) {
      kputs("[ND] scanout taken from the text console\n");
      return console_fb;
    }
  }
  /* Only the scanout mm_init() marked write-combining may be used as it
   * stands. A second, mirrored output that happens to sit below ram_top is
   * inside the identity map but follows the generic MMIO policy (UC), so it
   * still needs its own WC mapping.
   *
   * Note the condition: the primary scanout is used as it stands whenever the
   * boot stage could reach it, *including* when it sits above ram_top. That
   * is the HP case - the panel's scanout is at 0x4000000000 - and mm_init()
   * was handed fb_phys/fb_size precisely so it would identity-map that range
   * uncached even though the firmware memory map does not describe it. The
   * boot splash has been drawing through that address since the first frame,
   * so it is known good. Building a second mapping for the same 8 MiB was
   * the step that stopped this machine dead. */
  if (phys != 0u && phys == g_disp.fb_phys && g_disp.fb_boot_usable) {
    kputs("[ND] primary scanout used as it stands (boot mapping)\n");
    /* B-12: this mapping is the one mm_init() built, and since that point
     * mm_enable_pat_late() has had the chance to repaint it write-combining.
     * mm_pat_available() is the single source of truth for which type it
     * ended up with, so the full-frame paths can pick their strategy from
     * this instead of assuming the worst. */
    g_fb_wc = (mm_pat_available() != 0) ? 1 : 0;
    kputs(g_fb_wc != 0
              ? "[ND] boot scanout is write-combining (PAT)\n"
              : "[ND] boot scanout stays uncached; full-frame copies stay slow\n");
    return (void *)(UINTN)phys;
  }
  /* Write-combining, not uncacheable. The scanout is written far more than
   * it is read, and on a discrete card every pixel store is a PCIe
   * transaction into the VRAM aperture: UC means one transaction per
   * 32-bit word, WC lets the CPU merge a cache line's worth before it
   * leaves, which is the difference between a usable and an unusable
   * desktop over PCIe. Reads (the cursor save/restore path) are still
   * uncached, so they stay correct, just slow. */
  base = mm_map_phys(phys, size, MM_MAP_WC);
  if (base == 0) {
    g_fb_wc = 0;
    return 0;
  }
  /* The mapping request is a wish; mm decides what the CPU can actually
   * do. Recorded here so the desktop knows whether a full-screen copy is
   * a few milliseconds or most of a frame: the hand-over animation should
   * never be attempted on an uncached scanout. */
  g_fb_wc = (mm_wc_fell_back() == 0) ? 1 : 0;
  kputs(g_fb_wc != 0 ? "[ND] scanout is write-combining\n"
                     : "[ND] scanout fell back to uncached; full-frame copies stay slow\n");
  return (void *)((char *)base + (phys & 0x1FFFFFull));
}

int nd_framebuffer_is_wc(void) { return g_fb_wc; }

static INT32     g_cx;
static INT32     g_cy;
static int       g_cursor_visible;
static nd_color_t g_cursor_under[ND_CURSOR_W * ND_CURSOR_H];
static INT32      g_cursor_under_x;
static INT32      g_cursor_under_y;
static int        g_cursor_under_valid;
/* Pointer damage accumulated since the last present. A mouse that samples at
 * 1 kHz sends many positions per frame; each one used to save the pixels
 * under the old arrow and repaint the new one straight into the scan buffer,
 * so N events cost 2N save/restore passes for one visible frame. Positions
 * are now collected here and one present does a single restore/overlay at
 * the final position. */
static int        g_cursor_damage_valid;
static nd_rect_t  g_cursor_damage_rect;

static void present_probe(void);

/* The pointer shape: X = black outline, W = white body, . = transparent.
 *
 * The tail is a straight vertical bar (columns 5..8) that hangs off the
 * bottom edge of the head, exactly like the system pointer it imitates. An
 * earlier version drifted the tail one column right on every row below the
 * head, which read as a bent, frayed needle on a 1920x1080 panel - the tip
 * landed on the last row with a single black pixel and no fill. */
static const char *const g_cursor_shape[ND_CURSOR_H] = {
    "X...........",
    "XX..........",
    "XWX.........",
    "XWWX........",
    "XWWWX.......",
    "XWWWWX......",
    "XWWWWWX.....",
    "XWWWWWWX....",
    "XWWWWWWWX...",
    "XWWWWWWWWX..",
    "XWWWWWWWWWX.",
    "XWWWWWWXXXX.",
    "XWWWXWWX....",
    "XWWX.XWWX...",
    "XWX..XWWX...",
    "XX...XWWX...",
    "X....XWWX...",
    ".....XWWX...",
    "......XWX...",
    "............",
};

/* ---- boot stage ------------------------------------------------------- */

/* Every graphics output the firmware offers. The boot stage fills this
 * in and the kernel stage reads it after ExitBootServices, so it lives in
 * .data: the kernel's entry point clears .bss, not .data. */
static nd_output_t g_outputs[ND_MAX_OUTPUTS] __attribute__((section(".data")));
static UINT32 g_output_count __attribute__((section(".data")));

/* Can the renderer draw into this pixel format directly? */
static int mode_drawable(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info,
                         UINT32 *bgr_out) {
  if (info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
    *bgr_out = 1u;
  } else if (info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
    *bgr_out = 0u;
  } else if (info->PixelFormat == PixelBitMask) {
    /* Most GOPs expose a 32-bit XRGB/XBGR bitmask whose component order we
     * use to pick BGR vs RGB so the common cases stay colour-correct. Odd
     * masks are still drawn as 32bpp rather than dropping the whole output. */
    if (info->PixelInformation.RedMask == 0x000000FFu &&
        info->PixelInformation.BlueMask == 0x00FF0000u) {
      *bgr_out = 0u;
    } else {
      *bgr_out = 1u;
    }
  } else {
    return 0;
  }
  return 1;
}

/* ---- EDID and mode choice --------------------------------------------- */

/* Installed by some firmware for an output that exists but is not the
 * active one. A laptop panel usually only carries Active, and a fair number
 * of 2012-era firmwares carry neither - which is exactly why nothing below
 * requires EDID to succeed. */
#define ND_EDID_DISCOVERED_GUID                                          \
  NOVUS_EFI_GUID(0x1C0C34F6, 0xD380, 0x41FA, 0xA0, 0x49, 0x8A, 0xD0, 0x6C, \
                 0x1A, 0x66, 0xAA)

typedef struct {
  UINT32      w;
  UINT32      h;
  UINT32      refresh_mhz;
  UINT32      mode_count;
  nd_mode_t   modes[ND_MM_MAX_MODES];
  UINT8       digital;
  const char *source; /* which protocol answered, for the serial log */
} nd_pref_t;

static void pref_add_mode(nd_pref_t *p, UINT32 w, UINT32 h,
                          UINT32 refresh_mhz) {
  UINT32 i;

  if (p == 0 || w < 320u || h < 200u || w > ND_FB_MAX_WIDTH ||
      h > ND_FB_MAX_HEIGHT) {
    return;
  }
  if (refresh_mhz != 0u &&
      (refresh_mhz < 1000u || refresh_mhz > 1000000u)) {
    return;
  }
  for (i = 0u; i < p->mode_count; i++) {
    if (p->modes[i].width == w && p->modes[i].height == h &&
        p->modes[i].refresh_mhz == refresh_mhz) {
      return;
    }
  }
  if (p->mode_count >= ND_MM_MAX_MODES) {
    return;
  }
  p->modes[p->mode_count].width = w;
  p->modes[p->mode_count].height = h;
  p->modes[p->mode_count].refresh_mhz = refresh_mhz;
  p->mode_count++;
}

/* One 18-byte detailed timing descriptor: pixel clock is in 10 kHz units,
 * totals include blanking, so refresh_mhz = pclk*10^7 / (htotal*vtotal). */
static int edid_parse_dtd(const UINT8 *d, UINT32 off, nd_pref_t *p,
                          UINT32 *w_out, UINT32 *h_out, UINT32 *r_out) {
  UINT32 pclk;
  UINT32 hact, hblank, vact, vblank, htotal, vtotal;
  UINT64 denom;
  UINT64 mhz;

  if (off + 18u > 128u) {
    return 0;
  }
  pclk = (UINT32)d[off] | ((UINT32)d[off + 1u] << 8);
  if (pclk == 0u) {
    return 0; /* monitor descriptor, not a timing */
  }
  hact = (UINT32)d[off + 2u] | ((UINT32)(d[off + 4u] & 0xF0u) << 4);
  hblank = (UINT32)d[off + 3u] | ((UINT32)(d[off + 4u] & 0x0Fu) << 8);
  vact = (UINT32)d[off + 5u] | ((UINT32)(d[off + 7u] & 0xF0u) << 4);
  vblank = (UINT32)d[off + 6u] | ((UINT32)(d[off + 7u] & 0x0Fu) << 8);
  htotal = hact + hblank;
  vtotal = vact + vblank;
  if (hact < 320u || vact < 200u || hact > ND_FB_MAX_WIDTH ||
      vact > ND_FB_MAX_HEIGHT || htotal == 0u || vtotal == 0u) {
    return 0;
  }
  denom = (UINT64)htotal * (UINT64)vtotal;
  mhz = ((UINT64)pclk * 10000000ULL + denom / 2u) / denom;
  if (mhz < 1000ULL || mhz > 1000000ULL) {
    return 0;
  }
  *w_out = hact;
  *h_out = vact;
  *r_out = (UINT32)mhz;
  pref_add_mode(p, hact, vact, (UINT32)mhz);
  return 1;
}

static void edid_parse_established(const UINT8 *d, nd_pref_t *p) {
  /* VESA established timings bitmaps (EDID bytes 35..37). */
  static const struct {
    UINT8  byte;
    UINT8  bit;
    UINT16 w;
    UINT16 h;
    UINT16 hz;
  } tab[] = {
    {35u, 0u, 800u, 600u, 60u},   {35u, 1u, 800u, 600u, 56u},
    {35u, 2u, 640u, 480u, 75u},   {35u, 3u, 640u, 480u, 72u},
    {35u, 4u, 640u, 480u, 67u},   {35u, 5u, 640u, 480u, 60u},
    {35u, 6u, 720u, 400u, 88u},   {35u, 7u, 720u, 400u, 70u},
    {36u, 7u, 800u, 600u, 72u},   {36u, 6u, 800u, 600u, 75u},
    {36u, 5u, 832u, 624u, 75u},   {36u, 4u, 1024u, 768u, 87u},
    {36u, 3u, 1024u, 768u, 60u},  {36u, 2u, 1024u, 768u, 70u},
    {36u, 1u, 1024u, 768u, 75u},  {36u, 0u, 1280u, 1024u, 75u},
    {37u, 7u, 1152u, 870u, 75u},
  };
  UINT32 i;

  for (i = 0u; i < (UINT32)(sizeof(tab) / sizeof(tab[0])); i++) {
    if ((d[tab[i].byte] & (1u << tab[i].bit)) != 0u) {
      pref_add_mode(p, tab[i].w, tab[i].h, (UINT32)tab[i].hz * 1000u);
    }
  }
}

static void edid_parse_standard(const UINT8 *d, nd_pref_t *p) {
  UINT32 i;

  for (i = 0u; i < 8u; i++) {
    UINT32 b1 = d[38u + i * 2u];
    UINT32 b2 = d[39u + i * 2u];
    UINT32 w, h, hz, aspect;

    if (b1 == 0x01u || b2 == 0x01u) {
      continue; /* unused descriptor */
    }
    w = (b1 + 31u) * 8u;
    aspect = (b2 >> 6) & 3u;
    switch (aspect) {
      case 0u: h = w * 10u / 16u; break; /* 16:10 */
      case 1u: h = w * 3u / 4u; break;   /* 4:3 */
      case 2u: h = w * 4u / 5u; break;   /* 5:4 */
      default: h = w * 9u / 16u; break;  /* 16:9 */
    }
    hz = (b2 & 0x3Fu) + 60u;
    pref_add_mode(p, w, h, hz * 1000u);
  }
}

/* Byte 54 starts the first 18-byte descriptor. Bytes 56..61 are only a
 * resolution when that descriptor is a detailed timing: a descriptor with a
 * zero pixel clock is a monitor name/serial/range block, and reading a
 * resolution out of it invents a mode that matches no GOP entry. */
static int edid_parse(const UINT8 *d, UINT32 size, nd_pref_t *p) {
  UINT32 off;
  UINT32 first = 1;
  int    got = 0;

  if (d == 0 || size < 128u || d[0] != 0x00u || d[1] != 0xFFu ||
      d[18] != 0x01u) {
    return 0;
  }
  /* Byte 20, bit 7: 1 = digital input (DP, eDP, HDMI), 0 = analog. */
  p->digital = (d[20] & 0x80u) ? 1u : 0u;
  for (off = 54u; off <= 108u; off += 18u) {
    UINT32 w = 0, h = 0, r = 0;

    if (!edid_parse_dtd(d, off, p, &w, &h, &r)) {
      continue;
    }
    got = 1;
    if (first) {
      p->w = w;
      p->h = h;
      p->refresh_mhz = r;
      first = 0;
    }
  }
  edid_parse_standard(d, p);
  edid_parse_established(d, p);
  if (!got && p->mode_count == 0u) {
    return 0;
  }
  if (!got && p->mode_count != 0u) {
    /* No DTD: use the highest-resolution advertised timing as the
     * "preferred" hint rather than leaving selection blind. */
    UINT32 i, best = 0u;
    UINT64 best_area = 0u;

    for (i = 0u; i < p->mode_count; i++) {
      UINT64 area = (UINT64)p->modes[i].width * p->modes[i].height;

      if (area > best_area) {
        best_area = area;
        best = i;
      }
    }
    p->w = p->modes[best].width;
    p->h = p->modes[best].height;
    p->refresh_mhz = p->modes[best].refresh_mhz;
  }
  return 1;
}

static int edid_try(EFI_SYSTEM_TABLE *st, EFI_HANDLE handle, EFI_GUID *guid,
                    const char *source, nd_pref_t *p) {
  EFI_EDID_ACTIVE_PROTOCOL *edid = NULL;

  if (EFI_ERROR(st->BootServices->HandleProtocol(handle, guid,
                                                (VOID **)&edid)) ||
      edid == 0 || edid->Data == 0 || edid->Size < 128u) {
    return 0;
  }
  if (!edid_parse(edid->Data, edid->Size, p)) {
    return 0;
  }
  p->source = source;
  return 1;
}

/* What does the display ask for? Only a hint: the mode list is what the
 * output can actually do, and the choice below still works without this. */
static void edid_preferred(EFI_SYSTEM_TABLE *st, EFI_HANDLE handle,
                           nd_pref_t *p) {
  EFI_GUID  active = EFI_EDID_ACTIVE_PROTOCOL_GUID;
  EFI_GUID  discovered = ND_EDID_DISCOVERED_GUID;
  nd_pref_t t;

  memset(p, 0, sizeof(*p));
  p->source = "none";
  if (edid_try(st, handle, &active, "edid-active", &t)) {
    *p = t;
    return;
  }
  if (edid_try(st, handle, &discovered, "edid-discovered", &t)) {
    *p = t;
    return;
  }
}

static UINT32 mode_distance(UINT32 w, UINT32 h, UINT32 pw, UINT32 ph) {
  return (w > pw ? w - pw : pw - w) + (h > ph ? h - ph : ph - h);
}

/* A desktop shape: 5:4 through 19:10. Mode lists also carry 1:1 entries that
 * no laptop or monitor presents - QEMU's OVMF lists 2048x2048 among the VBE
 * modes - and "largest area" walks straight into one. Without EDID there is
 * nothing better to go on than "a screen is not square". */
static int mode_aspect_sane(UINT32 w, UINT32 h) {
  return (UINT64)w * 10u >= (UINT64)h * 12u &&
         (UINT64)w * 10u <= (UINT64)h * 19u;
}

/* Below this the firmware is not presenting a desktop: 640x480 is its VGA
 * fallback, 800x600 one step above it. A mode at or above 1024x768 is left
 * alone unless EDID names something larger, so a machine that already boots
 * at a usable size pays no mode set and sees no change. */
#define ND_MODE_GOOD_AREA (1024ULL * 768ULL)

/* One line with everything the firmware admits to offering. On a machine
 * stuck at 640x480 this line alone answers the only question that matters:
 * did POST leave a better mode unused (our selection bug), or does the
 * controller genuinely have nothing above the VGA fallback (a native mode
 * set is the only way out)? */
static void gop_mode_report(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                            UINT32 out_index) {
  UINT32 m;
  UINT32 shown = 0u;

  if (gop->Mode == 0 || gop->QueryMode == 0) {
    return;
  }
  kputs("[ND] output ");
  kputs_hex(out_index);
  kputs(" modes(");
  kputs_hex(gop->Mode->MaxMode);
  kputs("):");
  for (m = 0; m < gop->Mode->MaxMode && shown < 24u; m++) {
    UINTN                                size = 0;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;

    if (EFI_ERROR(gop->QueryMode(gop, m, &size, &info)) || info == 0) {
      continue;
    }
    kputs(" ");
    kputs_hex(m);
    kputs("=");
    kputs_hex(info->HorizontalResolution);
    kputs("x");
    kputs_hex(info->VerticalResolution);
    if (m == gop->Mode->Mode) {
      kputs("*");
    }
    shown++;
  }
  if (shown < gop->Mode->MaxMode) {
    kputs(" ...");
  }
  kputs("\n");
}

/* Pick the best mode this output offers.
 *
 * The firmware's mode at handover is whatever its POST left behind, and on a
 * machine that could not read the panel EDID at POST that is the VGA
 * fallback, 640x480. The previous logic switched only when EDID named a
 * resolution and the list contained that exact one, and its EDID probe was
 * skipped entirely above 1024x600. A single failed or misparsed EDID read
 * therefore pinned the desktop at 640x480 for the life of the install even
 * when 1366x768 sat unused in the list.
 *
 * Order now: (1) the mode closest to the display's preferred timing, when one
 * is known and it is not smaller than what is on screen; (2) when the firmware
 * left a fallback (below 1024x768), the largest desktop-shaped mode. A switch
 * only happens when it improves on the current mode, so firmware that already
 * picked a usable mode is left alone and no mode set is paid for. */
static void gop_choose_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                            const nd_pref_t *pref, UINT32 out_index) {
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *cur;
  UINT32 best = 0xFFFFFFFFu;
  UINT32 best_w = 0u;
  UINT32 best_h = 0u;
  UINT32 best_dist = 0xFFFFFFFFu;
  UINT64 best_area = 0u;
  UINT64 cur_area;
  UINT32 cur_w;
  UINT32 cur_h;
  UINT32 bgr = 0;
  UINT32 m;

  if (gop->Mode == 0 || gop->Mode->Info == 0 || gop->QueryMode == 0 ||
      gop->SetMode == 0) {
    return;
  }
  cur = gop->Mode->Info;
  cur_w = cur->HorizontalResolution;
  cur_h = cur->VerticalResolution;
  cur_area = (UINT64)cur_w * (UINT64)cur_h;
  if (!mode_drawable(cur, &bgr)) {
    cur_area = 0u; /* not drawable: any drawable mode is an improvement */
  }

  for (m = 0; m < gop->Mode->MaxMode; m++) {
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
    UINTN                                 size = 0;
    UINT64                                area;
    UINT32                                d;

    if (EFI_ERROR(gop->QueryMode(gop, m, &size, &info)) || info == 0) {
      continue;
    }
    if (info->HorizontalResolution < 320u || info->VerticalResolution < 200u ||
        info->HorizontalResolution > ND_FB_MAX_WIDTH ||
        info->VerticalResolution > ND_FB_MAX_HEIGHT ||
        !mode_drawable(info, &bgr)) {
      continue;
    }
    area = (UINT64)info->HorizontalResolution *
           (UINT64)info->VerticalResolution;
    /* A near match to the preferred timing is the panel mode. Anything
     * further away than 64 lines/pixels is not "the panel at a different
     * timings", it is a different mode, and size judges it better. */
    if (pref->w != 0u && pref->h != 0u) {
      d = mode_distance(info->HorizontalResolution, info->VerticalResolution,
                        pref->w, pref->h);
      if (d <= 64u && area >= cur_area &&
          (d < best_dist || (d == best_dist && area > best_area))) {
        best_dist = d;
        best_area = area;
        best = m;
        best_w = info->HorizontalResolution;
        best_h = info->VerticalResolution;
      }
    }
  }

  if (best_dist == 0xFFFFFFFFu && cur_area < ND_MODE_GOOD_AREA) {
    /* No preferred timing, or none near enough, and the firmware is sitting
     * on a fallback: take the largest desktop-shaped mode. Rescuing a
     * 640x480 boot is the whole point; re-sizing a machine that already came
     * up at 1024x768 or better is not, so that case never enters here and
     * never pays a SetMode. */
    for (m = 0; m < gop->Mode->MaxMode; m++) {
      EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
      UINTN                                 size = 0;
      UINT64                                area;

      if (EFI_ERROR(gop->QueryMode(gop, m, &size, &info)) || info == 0 ||
          !mode_drawable(info, &bgr)) {
        continue;
      }
      if (info->HorizontalResolution > ND_FB_MAX_WIDTH ||
          info->VerticalResolution > ND_FB_MAX_HEIGHT ||
          !mode_aspect_sane(info->HorizontalResolution,
                            info->VerticalResolution)) {
        continue;
      }
      area = (UINT64)info->HorizontalResolution *
             (UINT64)info->VerticalResolution;
      if (area > cur_area && area > best_area) {
        best_area = area;
        best = m;
        best_w = info->HorizontalResolution;
        best_h = info->VerticalResolution;
      }
    }
  }

  if (best == 0xFFFFFFFFu || best == gop->Mode->Mode) {
    if (cur_area <= 640u * 480u) {
      /* The evidence a native mode set needs: the firmware left the VGA
       * fallback and has nothing better to give. */
      kputs("[ND] output ");
      kputs_hex(out_index);
      kputs(": no mode better than ");
      kputs_hex(cur_w);
      kputs("x");
      kputs_hex(cur_h);
      kputs(", firmware left its fallback\n");
    }
    return;
  }

  if (EFI_ERROR(gop->SetMode(gop, best))) {
    kputs("[ND] output ");
    kputs_hex(out_index);
    kputs(": SetMode ");
    kputs_hex(best);
    kputs(" failed, keeping ");
    kputs_hex(cur_w);
    kputs("x");
    kputs_hex(cur_h);
    kputs("\n");
    return;
  }
  /* SetMode re-reads the mode block; a firmware that lies about what it
   * switched to is caught here instead of producing a stretched desktop
   * nobody can explain. */
  if (gop->Mode->Info == 0 ||
      gop->Mode->Info->HorizontalResolution != best_w ||
      gop->Mode->Info->VerticalResolution != best_h) {
    kputs("[ND] output ");
    kputs_hex(out_index);
    kputs(": SetMode ");
    kputs_hex(best);
    kputs(" did not stick\n");
    return;
  }
  kputs("[ND] output ");
  kputs_hex(out_index);
  kputs(": mode ");
  kputs_hex(cur_w);
  kputs("x");
  kputs_hex(cur_h);
  kputs(" -> ");
  kputs_hex(best_w);
  kputs("x");
  kputs_hex(best_h);
  kputs(" (index ");
  kputs_hex(best);
  kputs("/");
  kputs_hex(gop->Mode->MaxMode);
  kputs(", ");
  kputs(pref->source);
  if (pref->w != 0u) {
    kputs(" ");
    kputs_hex(pref->w);
    kputs("x");
    kputs_hex(pref->h);
  }
  kputs(")\n");
}

static UINT32 pref_refresh_for(const nd_pref_t *p, UINT32 w, UINT32 h) {
  UINT32 i;
  UINT32 best = 0u;

  if (p->w == w && p->h == h && p->refresh_mhz != 0u) {
    return p->refresh_mhz;
  }
  for (i = 0u; i < p->mode_count; i++) {
    if (p->modes[i].width == w && p->modes[i].height == h &&
        p->modes[i].refresh_mhz > best) {
      best = p->modes[i].refresh_mhz;
    }
  }
  return best;
}

static int out_has_mode_wh(const nd_output_t *o, UINT32 w, UINT32 h) {
  UINT32 i;

  for (i = 0u; i < o->mode_count; i++) {
    if (o->modes[i].width == w && o->modes[i].height == h) {
      return 1;
    }
  }
  return 0;
}

static void out_add_mode(nd_output_t *o, UINT32 w, UINT32 h,
                         UINT32 refresh_mhz) {
  UINT32 i;

  if (w < 320u || h < 200u || w > ND_FB_MAX_WIDTH || h > ND_FB_MAX_HEIGHT) {
    return;
  }
  for (i = 0u; i < o->mode_count; i++) {
    if (o->modes[i].width == w && o->modes[i].height == h &&
        o->modes[i].refresh_mhz == refresh_mhz) {
      return;
    }
  }
  if (o->mode_count >= ND_MM_MAX_MODES) {
    return;
  }
  o->modes[o->mode_count].width = w;
  o->modes[o->mode_count].height = h;
  o->modes[o->mode_count].refresh_mhz = refresh_mhz;
  o->mode_count++;
}

/* Merge the GOP mode list with the EDID timing table: every hardware mode is
 * offered at each refresh EDID gives for that resolution (or unknown when
 * EDID has no match), then EDID-only timings that fit the scanout limits are
 * added as logical modes. The chosen mode always comes first. */
static void output_collect_modes(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                 const nd_pref_t *pref, nd_output_t *o) {
  UINT32 m;
  UINT32 i;

  out_add_mode(o, o->width, o->height, o->refresh_mhz);
  if (pref == 0 || gop == 0 || gop->Mode == 0 || gop->QueryMode == 0) {
    return;
  }
  for (m = 0u; m < gop->Mode->MaxMode && o->mode_count < ND_MM_MAX_MODES; m++) {
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = 0;
    UINTN                                 size = 0;
    UINT32                                w, h, bgr = 0, added = 0;

    if (EFI_ERROR(gop->QueryMode(gop, m, &size, &info)) || info == 0 ||
        !mode_drawable(info, &bgr)) {
      continue;
    }
    w = info->HorizontalResolution;
    h = info->VerticalResolution;
    if (w < 320u || h < 200u || w > ND_FB_MAX_WIDTH ||
        h > ND_FB_MAX_HEIGHT || !mode_aspect_sane(w, h)) {
      continue;
    }
    for (i = 0u; i < pref->mode_count; i++) {
      if (pref->modes[i].width == w && pref->modes[i].height == h) {
        out_add_mode(o, w, h, pref->modes[i].refresh_mhz);
        added = 1;
      }
    }
    if (!added && !out_has_mode_wh(o, w, h)) {
      out_add_mode(o, w, h, 0u);
    }
  }
  for (i = 0u; i < pref->mode_count && o->mode_count < ND_MM_MAX_MODES; i++) {
    out_add_mode(o, pref->modes[i].width, pref->modes[i].height,
                 pref->modes[i].refresh_mhz);
  }
}

int nd_capture_boot(void *system_table) {
  EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)system_table;
  novus_timeline("nd boot capture start");
  UINT64            t_scan = 0;
  UINT64            t_step;
  UINT64            t_all = cap_now();
  EFI_GUID          gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
  EFI_HANDLE       *handles = NULL;
  UINTN             n = 0;
  UINTN             i;
  UINT32            count = 0;

  memset(&g_disp, 0, sizeof(g_disp));
  memset(g_outputs, 0, sizeof(g_outputs));
  g_output_count = 0;
  g_disp.backend = "none";
  if (st == 0 || st->BootServices == 0) {
    return 0;
  }
  t_step = cap_now();
  /* Every graphics output the firmware offers, not just the first one. Ask
   * for the protocol, not for every handle: walking the whole handle table
   * and failing HandleProtocol on each non-display handle costs more than
   * the display work itself on a firmware with a long device list. */
  if (!EFI_ERROR(st->BootServices->LocateHandleBuffer(ByProtocol, &gop_guid,
                                                      NULL, &n, &handles)) &&
      handles != 0) {
    cap_ms("locate handles", t_step);
    t_step = cap_now();
    for (i = 0; i < n && count < ND_MAX_OUTPUTS; i++) {
      EFI_GRAPHICS_OUTPUT_PROTOCOL         *gop = NULL;
      EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
      nd_output_t *o = &g_outputs[count];
      nd_pref_t    pref;
      UINT32       bgr = 0;
      UINT64       size;

      if (EFI_ERROR(st->BootServices->HandleProtocol(handles[i], &gop_guid,
                                                    (VOID **)&gop)) ||
          gop == 0 || gop->Mode == 0 || gop->Mode->Info == 0) {
        continue;
      }
      /* What the firmware admits to offering, always - this is the line a
       * machine stuck at 640x480 is diagnosed from. Asking for it costs one
       * QueryMode per entry and no mode set. */
      gop_mode_report(gop, count);
      /* EDID only refines the choice between modes of similar size; it is
       * no longer the gate that decides whether a better mode is used at
       * all. Probing it unconditionally is also what makes a panel whose
       * post-1024x600 firmware mode was stretched to the wrong timing get
       * its native mode back. */
      edid_preferred(st, handles[i], &pref);
      if (count == 0u) {
        cap_ms("edid probe", t_step);
      }
      t_step = cap_now();
      gop_choose_mode(gop, &pref, count);
      if (count == 0u) {
        cap_ms("mode choose", t_step);
      }
      t_step = cap_now();

      info = gop->Mode->Info;
      if (!mode_drawable(info, &bgr)) {
        continue;
      }
      if (info->HorizontalResolution == 0u || info->VerticalResolution == 0u ||
          info->HorizontalResolution > ND_FB_MAX_WIDTH ||
          info->VerticalResolution > ND_FB_MAX_HEIGHT) {
        continue;
      }
      /* A framebuffer above 4 GiB is no longer a reason to drop the output:
       * the kernel maps it on demand through mm_map_phys. Accept it as long
       * as the base is non-zero; store our own byte size for the mapping. */
      size = (UINT64)info->PixelsPerScanLine * (UINT64)info->VerticalResolution *
             4u;
      if (gop->Mode->FrameBufferBase == 0) {
        continue;
      }

      o->available = 1;
      o->bgr = (UINT8)bgr;
      o->digital = pref.digital;
      o->primary = (count == 0u) ? 1u : 0u;
      o->width = info->HorizontalResolution;
      o->height = info->VerticalResolution;
      o->pitch = info->PixelsPerScanLine;
      o->pref_width = pref.w;
      o->pref_height = pref.h;
      o->refresh_mhz = pref_refresh_for(&pref, o->width, o->height);
      o->pref_refresh_mhz = pref.refresh_mhz;
      o->mode_count = 0u;
      output_collect_modes(gop, &pref, o);
      o->fb_phys = gop->Mode->FrameBufferBase;
      o->fb_size = (UINT32)size;
      count++;
    }
  }
  g_output_count = count;
  cap_ms("output loop done", t_step);
  if (count == 0u) {
    return 0;
  }

  /* The first output carries the desktop; the others mirror it. */
  {
    nd_output_t *p = &g_outputs[0];
    int          boot_map;

    /* The splash and the firmware-logo capture draw straight through this
     * physical address before the kernel's tables exist, so ask the live
     * boot tables whether it is reachable - and build the mapping when it
     * is not, instead of refusing every scanout above 4 GiB. */
    t_scan = cap_now();
    boot_map = boot_scanout_map(st->BootServices, p->fb_phys, p->fb_size);
    cap_ms("scanout map", t_scan);
    kputs("[ND] scanout ");
    kputs_hex(p->fb_phys);
    kputs((boot_map == BOOT_SCANOUT_PRESENT)
              ? " already mapped by the firmware\n"
              : (boot_map == BOOT_SCANOUT_MAPPED_WC)
                    ? " mapped write-combining for the boot stage\n"
                    : (boot_map == BOOT_SCANOUT_MAPPED)
                          ? " mapped uncached for the boot stage\n"
                          : " not reachable from the boot page tables\n");

    g_disp.available = 1;
    g_disp.bgr = p->bgr;
    g_disp.width = p->width;
    g_disp.height = p->height;
    g_disp.pitch = p->pitch;
    g_disp.bpp = 32;
    g_disp.fb_phys = p->fb_phys;
    g_disp.fb_size = p->fb_size;
    g_disp.fb_boot_usable = (boot_map != BOOT_SCANOUT_FAILED) ? 1u : 0u;
    g_disp.backend = (count > 1u) ? "GOP framebuffer, mirrored"
                                  : "GOP framebuffer";
  }
  novus_timeline("nd boot capture done");
  cap_ms("capture total", t_all);
  return 1;
}

/* ---- kernel stage ----------------------------------------------------- */

/* The other outputs: they show the same picture as the primary one. */
/* Bound physical surfaces for every reported output. Slot 0 is the primary
 * g_screen; slots 1.. are mapped lazily the first time the topology enables
 * them. A secondary scanout that never gets enabled is never touched, so the
 * old "don't map the second HP framebuffer during boot" safety survives. */
static nd_surface_t g_out_surf[ND_MAX_OUTPUTS];
static UINT8        g_out_bound[ND_MAX_OUTPUTS];

/* Legacy mirror counter kept for log lines; mirrors are now driven by the
 * multi-monitor topology rather than a fixed array. */
static nd_surface_t g_mirror[ND_MAX_OUTPUTS - 1u];
static UINT32       g_mirror_count;

/* What the settings page shows: one entry per framebuffer, because
 * firmware often lists a second head that points at the very same memory
 * and calling that a display would be a lie. */
static nd_output_t g_reported[ND_MAX_OUTPUTS];
static UINT32      g_reported_count;

static nd_surface_t *output_surface(UINT32 index) {
  if (index == 0u) {
    return g_screen_ready ? &g_screen : 0;
  }
  if (index >= ND_MAX_OUTPUTS || index >= g_reported_count ||
      !g_out_bound[index]) {
    return 0;
  }
  return &g_out_surf[index];
}

static int bind_output_surface(UINT32 index) {
  nd_output_t *out;
  nd_surface_t *s;
  void         *fb;

  if (index == 0u) {
    return (g_screen.px != 0) ? 0 : -1;
  }
  if (index >= ND_MAX_OUTPUTS || index >= g_reported_count) {
    return -1;
  }
  if (g_out_bound[index]) {
    return 0;
  }
  out = &g_reported[index];
  fb = nd_map_framebuffer(out->fb_phys, out->fb_size);
  if (fb == 0) {
    return -1;
  }
  s = &g_out_surf[index];
  memset(s, 0, sizeof(*s));
  s->px = (UINT32 *)fb;
  s->w = (INT32)out->width;
  s->h = (INT32)out->height;
  s->stride = out->pitch;
  s->fb = 1;
  s->bgr = out->bgr;
  s->clip = nd_rect(0, 0, s->w, s->h);
  g_out_bound[index] = 1u;
  return 0;
}

/* Start from the hardware truth: primary enabled, extra heads available but
 * unbound until the user enables them, clone mode, native modes. */
static void topology_load_defaults(void) {
  UINT32 i;

  nd_mm_reset();
  for (i = 0u; i < g_reported_count && i < ND_MAX_OUTPUTS; i++) {
    const nd_output_t *o = &g_reported[i];
    int idx = nd_mm_add_output(o->width, o->height, o->digital, o->primary,
                               o->width, o->height, o->refresh_mhz,
                               o->pref_width, o->pref_height,
                               o->pref_refresh_mhz);
    UINT32 k;

    if (idx < 0) {
      continue;
    }
    for (k = 0u; k < o->mode_count && k < ND_MM_MAX_MODES; k++) {
      (void)nd_mm_add_mode((UINT32)idx, o->modes[k].width,
                           o->modes[k].height, o->modes[k].refresh_mhz);
    }
  }
}

int nd_init(void) {
  UINT32 i;
  novus_timeline("nd init start");

  g_screen_ready = 0;
  g_frame_ok = 0;
  memset(&g_screen, 0, sizeof(g_screen));
  memset(&g_frame, 0, sizeof(g_frame));
  memset(g_mirror, 0, sizeof(g_mirror));
  memset(g_out_surf, 0, sizeof(g_out_surf));
  memset(g_out_bound, 0, sizeof(g_out_bound));
  g_mirror_count = 0;
  g_cursor_visible = 0;
  g_cursor_under_valid = 0;

  if (!g_disp.available) {
    kputs("[ND] no linear framebuffer captured, VGA text stays active\n");
    return 0;
  }
  /* The surface uses pixel-word addressing, while GOP pitch may exceed the
   * visible width; retaining PixelsPerScanLine is necessary to land each
   * scanline at its actual hardware offset.
   *
   * The framebuffer is device memory and must be accessed uncacheable: a
   * cacheable alias lets the CPU hold present writes in its cache while the
   * display reads the same pages uncached, so the screen shows stale or
   * torn pixels. QEMU (TCG) ignores PAT/PCD and looks fine either way, which
   * is exactly why this bug is invisible in the emulator and only shows on
   * real hardware. Map it through mm_map_phys() unconditionally - it works
   * for both low and high addresses - and flush any stale cache lines the
   * firmware/early splash left behind. */
  {
    void   *fb = nd_map_framebuffer(g_disp.fb_phys, g_disp.fb_size);

    if (fb == NULL) {
      kputs("[ND] primary framebuffer unmapable\n");
      g_disp.available = 0;
      return 0;
    }
    g_screen.px = (UINT32 *)fb;
    kputs("[ND] framebuffer mapped at ");
    kputs_hex((UINT64)(UINTN)fb);
    kputs(", ");
    kputs_hex(g_disp.fb_size);
    kputs(" bytes\n");
    kputs("[ND] cache flush start\n");
    cpu_wbinvd(); /* drop WB data the boot splash wrote through the identity map */
    kputs("[ND] cache flush done\n");
  }
  g_screen.w = (INT32)g_disp.width;
  g_screen.h = (INT32)g_disp.height;
  g_screen.stride = g_disp.pitch;
  g_screen.fb = 1;
  g_screen.bgr = g_disp.bgr;
  g_screen.clip = nd_rect(0, 0, g_screen.w, g_screen.h);

  /* Every further output mirrors the primary one, and the reported list
   * keeps one entry per framebuffer: a second head over the same memory is
   * not a display, it is a duplicate the firmware felt like listing. */
  g_reported_count = 0;
  for (i = 0; i < g_output_count && i < ND_MAX_OUTPUTS; i++) {
    UINT32 k;
    int    duplicate = 0;

    for (k = 0; k < g_reported_count; k++) {
      if (g_reported[k].fb_phys == g_outputs[i].fb_phys) {
        duplicate = 1;
        break;
      }
    }
    if (duplicate) {
      continue;
    }
    g_reported[g_reported_count++] = g_outputs[i];
  }

  /* Multi-monitor topology: every reported scanout gets its mode table, but
   * only the primary is enabled and bound during boot. Secondary heads are
   * mapped lazily when the user enables them from display settings, so a
   * firmware with a flaky second framebuffer cannot hang boot. */
  g_out_bound[0] = 1u;
  topology_load_defaults();
  for (i = 0; i < g_reported_count; i++) {
    kputs("[ND] reported ");
    kputs_hex((UINT64)i);
    kputs(" phys=");
    kputs_hex(g_reported[i].fb_phys);
    kputs(" size=");
    kputs_hex(g_reported[i].fb_size);
    kputs(" ");
    kputs_hex(g_reported[i].width);
    kputs("x");
    kputs_hex(g_reported[i].height);
    if (g_reported[i].mode_count != 0u) {
      kputs(" modes=");
      kputs_hex(g_reported[i].mode_count);
    }
    kputs("\n");
  }
  kputs("[ND] topology: clone, primary head enabled, secondary heads on demand\n");

  kputs("[ND] display state commit\n");
  g_screen_ready = 1;
  g_cx = g_screen.w / 2;
  g_cy = g_screen.h / 2;
  kputs("[ND] outputs prepared: ");
  kputs_hex(g_reported_count);
  kputs(" reported, ");
  kputs_hex(g_mirror_count);
  kputs(" mirrored\n");
  kputs("[ND] compositor buffer alloc start\n");

  /* One compositor buffer for the whole display stack. Everything below
   * this line - the shell, the WM, client windows - draws into it and
   * reaches the glass only through nd_present(). A failed allocation is
   * not fatal: the stack falls back to the old direct path. */
  g_frame_ok = (nd_surface_create(&g_frame, g_screen.w, g_screen.h) == 0);
  kputs("[ND] compositor buffer ");
  kputs(g_frame_ok ? "ready\n" : "unavailable, direct scanout\n");

  kputs("[ND] NovusDisplay: ");
  kputs(g_disp.backend);
  kputs(" ");
  kputs_hex(g_disp.width);
  kputs("x");
  kputs_hex(g_disp.height);
  kputs(", pitch ");
  kputs_hex(g_disp.pitch);
  kputs(", base ");
  kputs_hex(g_disp.fb_phys);
  kputs(g_disp.bgr ? ", BGR\n" : ", RGB\n");

  /* One line per output: what it is, how big, and what it would prefer. */
  for (i = 0; i < g_reported_count; i++) {
    kputs("[ND] output ");
    kputs_hex((UINT64)i);
    kputs(g_reported[i].primary ? " primary" : " mirror");
    kputs(" ");
    kputs_hex(g_reported[i].width);
    kputs("x");
    kputs_hex(g_reported[i].height);
    kputs(g_reported[i].digital ? " digital" : " analog");
    if (g_reported[i].pref_width != 0u) {
      kputs(", preferred ");
      kputs_hex(g_reported[i].pref_width);
      kputs("x");
      kputs_hex(g_reported[i].pref_height);
    }
    kputs("\n");
  }

  /* Probe the retrace source once. Firmware that drives a VGA-compatible
   * CRTC toggles the bit within a frame; one that does not leaves it
   * constant, which is exactly the answer we need to decide whether to
   * phase presents at all. */
  present_probe();

  /* Read one pixel from each end of both surfaces before anything is
   * copied. A fault inside a pixel copy reports an address and nothing
   * else; one probe per surface end turns that address into "the canvas is
   * not mapped" or "the scanout is not mapped" without a second boot. */
  {
    nd_surface_t *cv = nd_canvas();

    if (cv != 0 && cv->px != 0 && cv->w > 0 && cv->h > 0) {
      kputs("[ND] probe canvas first=");
      kputs_hex((UINT64)cv->px[0]);
      kputs(" last=");
      kputs_hex((UINT64)cv->px[(UINT32)(cv->h - 1) * cv->stride +
                              (UINT32)(cv->w - 1)]);
      kputs("\n");
    }
    kputs("[ND] probe scanout first=");
    kputs_hex((UINT64)*(volatile UINT32 *)g_screen.px);
    kputs("\n");
  }

  kputs("[ND] compositor: ");
  kputs(g_frame_ok ? "off-screen buffer" : "direct to framebuffer");  kputs(", vsync ");
  kputs(g_retrace == 1u ? "available" : "unavailable");
  /* B-31: the probe's own cost, so a machine where the port is trapped shows
   * it here instead of inside an unexplained gap before the first frame. */
  kputs(" (probe ");
  hal_dec(g_retrace_probe_reads);
  kputs(" reads, ");
  hal_dec(g_retrace_probe_us);
  kputs(" us)\n");

  if (nd_boot_splash_active()) {
    /* The boot progress bar is on the glass; leave it there until the
     * desktop has a finished first frame. */
    kputs("[ND] boot splash kept until the desktop presents\n");
  } else {
    /* The first full-screen paint of the session: clear the off-screen
     * canvas, then copy it to the panel. Both halves walk the whole frame
     * (8 MiB at 1920x1080), and one of them is the first code in the boot
     * to touch the framebuffer as a drawing surface - so each half says
     * when it starts and when it ends. A machine that goes quiet inside
     * this bracket is stuck writing pixels, not stuck in a driver. */
    kputs("[ND] clearing canvas ");
    kputs_hex((UINT64)g_screen.w);
    kputs("x");
    kputs_hex((UINT64)g_screen.h);
    kputs("\n");
    nd_clear(nd_canvas(), ND_RGB(0x10, 0x14, 0x1C));
    kputs("[ND] canvas cleared, presenting\n");
    nd_present(nd_rect(0, 0, g_screen.w, g_screen.h));
    kputs("[ND] first frame presented\n");
  }
  return 1;
}

const nd_display_t *nd_display(void) { return &g_disp; }

nd_surface_t *nd_canvas(void) { return g_frame_ok ? &g_frame : &g_screen; }

int nd_canvas_buffered(void) { return g_frame_ok; }

int nd_present_vsync(void) { return g_retrace == 1u; }

/* ---- presentation ----------------------------------------------------- */

/* Does this surface store red and blue swapped relative to 0xAARRGGBB?
 * Only a framebuffer can: off-screen surfaces always hold the canonical
 * word, which is what lets them be copied with memcpy. */
static int surface_swapped(const nd_surface_t *s) {
  return s->fb != 0 && s->bgr == 0;
}

static UINT32 swap_rb(UINT32 px) {
  return (px & 0xFF00FF00u) | ((px & 0x000000FFu) << 16) |
         ((px & 0x00FF0000u) >> 16);
}

/* The same exchange on two pixels carried in one 64-bit word: each 32-bit
 * lane keeps its green byte and swaps the red and blue ones. */
#define SWAP_RB64(v) ((((v) & 0x000000FF000000FFull) << 16) |               \
                      (((v) & 0x00FF000000FF0000ull) >> 16) |               \
                      ((v) & 0xFF00FF00FF00FF00ull))

/* One 16-byte store to the framebuffer. Wide, in-order stores still form
 * whole-line bursts on write-combining memory, so this keeps the B-12 win
 * without `movntdq`: a non-temporal store into a UC-mapped GOP framebuffer
 * raises #GP(0) (QEMU's firmware maps it UC), which used to kill every boot
 * on the first partial present. */
static void nt_copy16(void *d, const void *s) {
  __asm__ volatile("movdqu (%1), %%xmm0\n\t"
                   "movdqu %%xmm0, (%0)"
                   :
                   : "r"(d), "r"(s)
                   : "xmm0", "memory");
}

/* The same, with red and blue exchanged on the way out. */
static void nt_copy16_swap(void *d, UINT64 lo, UINT64 hi) {
  __asm__ volatile("movq %1, %%xmm0\n\t"
                   "movq %2, %%xmm1\n\t"
                   "punpcklqdq %%xmm1, %%xmm0\n\t"
                   "movdqu %%xmm0, (%0)"
                   :
                   : "r"(d), "r"(lo), "r"(hi)
                   : "xmm0", "xmm1", "memory");
}

static void nt_fence(void) { __asm__ volatile("sfence" ::: "memory"); }

/* Copy `r` between two surfaces that share a coordinate system, one whole
 * row at a time. The row copy is a memcpy whenever the byte orders agree,
 * which is every GOP mode that names BGR - the common case, and the
 * difference between a present that fits inside the blank and one that
 * does not. A framebuffer destination always takes the 16-byte non-temporal
 * path instead: that is the only copy in this system that lands in device
 * memory. */
static void __attribute__((unused))
surface_copy(nd_surface_t *dst, const nd_surface_t *src, nd_rect_t r) {
  INT32  y;
  UINT64 bytes = (UINT64)r.w * 4u;
  int    swap = (surface_swapped(dst) != surface_swapped(src));
  /* The first two copies of a boot say where they read and where they
   * write: a fault inside the copy has no meaningful RIP, only a faulting
   * address, and this is the only way to tell which side of the copy it came
   * from. B-18 dropped the per-128-row echo that went with it - nine log
   * lines per full-screen present, each of them a splash-panel repaint over
   * an uncached scanout, which is itself a large part of the 586 ms that
   * present was measured at. */
  static UINT32 copies;
  int    noisy = (copies < 2u);
  int    nt = (dst->fb != 0) ? 1 : 0;

  if (noisy) {
    kputs("[ND] copy ");
    kputs_hex((UINT64)r.w);
    kputs("x");
    kputs_hex((UINT64)r.h);
    kputs(" src=");
    kputs_hex((UINT64)(UINTN)src->px);
    kputs(" dst=");
    kputs_hex((UINT64)(UINTN)dst->px);
    kputs(swap ? " swap" : " direct");
    kputs(nt ? " nt\n" : "\n");
    noisy = 0;
  }
  for (y = 0; y < r.h; y++) {
    const UINT32 *s = src->px + (UINT32)(r.y + y) * src->stride + (UINT32)r.x;
    UINT32       *d = dst->px + (UINT32)(r.y + y) * dst->stride + (UINT32)r.x;

    if (nt && !swap) {
      UINT64 i = 0u;

      for (; i + 16u <= bytes; i += 16u) {
        nt_copy16((UINT8 *)(void *)d + i, (const UINT8 *)(const void *)s + i);
      }
      if (i < bytes) {
        /* Same ordering requirement as the swap path: cached byte stores
         * must not retire before the non-temporal lines ahead of them. */
        nt_fence();
        memcpy((UINT8 *)(void *)d + i, (const UINT8 *)(const void *)s + i,
               bytes - i);
      }
    } else if (nt && swap) {
      UINT32 x = 0u;

      for (; x + 4u <= (UINT32)r.w; x += 4u) {
        UINT64 lo = SWAP_RB64(*(const UINT64 *)(const void *)(s + x));
        UINT64 hi = SWAP_RB64(*(const UINT64 *)(const void *)(s + x + 2));

        nt_copy16_swap((UINT8 *)(void *)(d + x), lo, hi);
      }
      /* The tail has to be fenced off before the byte stores: they go
       * through the cache, and without the fence the processor may retire
       * them before the non-temporal lines ahead of them land. */
      nt_fence();
      for (; x < (UINT32)r.w; x++) {
        d[x] = swap_rb(s[x]);
      }
    } else if (!swap) {
      memcpy(d, s, bytes);
    } else {
      /* Reorder two pixels per 64-bit load. The per-pixel version this
       * replaces cost four masked shifts and a store for every pixel, and
       * on a 1872x1080 panel that is the difference between a present that
       * lands inside one blank and a full-screen copy the eye can watch
       * crawling down the glass. */
      UINT32 x = 0u;

      for (; x + 4u <= (UINT32)r.w; x += 4u) {
        UINT64 lo = SWAP_RB64(*(const UINT64 *)(const void *)(s + x));
        UINT64 hi = SWAP_RB64(*(const UINT64 *)(const void *)(s + x + 2));

        *(UINT64 *)(void *)(d + x) = lo;
        *(UINT64 *)(void *)(d + x + 2) = hi;
      }
      for (; x < (UINT32)r.w; x++) {
        d[x] = swap_rb(s[x]);
      }
    }
  }
  if (nt) {
    /* One fence for the whole rectangle, not one per row: the stores are
     * already in order, the fence only has to come before anything reads
     * the scanout back (the cursor save/restore path does). */
    nt_fence();
  }
  copies++;
}

/* B-18: what the scanout's memory type resolves to, and how fast a pixel
 * store into it really is. Both go to the log once, after the first frame,
 * because the log medium loses the head of the boot - the earlier "present
 * ... us=" numbers are measured but the PAT verdict that explains them is
 * printed at +700 ms, where nobody can read it. */
void nd_report_scanout(void) {
  mm_report_scanout(g_disp.fb_phys, (UINT64)g_disp.fb_size);
}

void nd_fb_bench(void) {
  UINT8   pattern[16];
  UINT8  *dst;
  UINT64  bytes;
  UINT64  i;
  UINT64  t0;
  UINT64  cyc;
  UINT32  k;

  if (g_screen.px == 0 || g_screen.stride <= 0 || g_screen.h <= 0 ||
      g_screen.w <= 0) {
    return;
  }
  for (k = 0; k < 16u; k++) {
    pattern[k] = (UINT8)(0x40u + k);
  }
  /* The last visible row, not the middle of the desktop: the bench overwrites
   * what it touches and one row below the taskbar is the cheapest thing on
   * the glass to lose. */
  dst = (UINT8 *)(void *)g_screen.px +
        (UINT64)(UINT32)(g_screen.h - 1) * (UINT64)(UINT32)g_screen.stride * 4u;
  bytes = (UINT64)(UINT32)g_screen.w * 4u;
  bytes &= ~15ULL;

  t0 = nd_tsc();
  for (i = 0; i + 16u <= bytes; i += 16u) {
    nt_copy16(dst + i, pattern);
  }
  nt_fence();
  cyc = nd_tsc() - t0;
  if (bytes == 0u) {
    return;
  }
  kputs("[ND] fb bench ");
  kputs_hex(bytes);
  kputs(" B in ");
  kputs_hex(cyc);
  kputs(" cycles, ");
  kputs_hex(cyc / bytes);
  kputs(" cycles/byte\n");
  /* Put the row back. The canvas still holds the composed frame, so this is
   * one row of copy rather than a repaint; when there is no canvas the glass
   * keeps the pattern until the next present, which is a single dirty row. */
  nd_present(nd_rect(0, g_screen.h - 1, g_screen.w, 1));
}

static void present_probe(void) {
  if (g_retrace != 0u) {
    return;
  }
  {
    UINT32 i;
    UINT8  seen = 0;
    UINT64 t0 = nd_tsc();
    /* B-31: bounded by count and by time. Both bounds exist because the two
     * machines this has to survive are opposite: an emulator answers each read
     * in a few dozen cycles and needs many reads to span a frame, a laptop with
     * a firmware-trapped 0x3DA answers in a millisecond and needs almost none.
     * The clock check runs once every 256 reads so it cannot itself become the
     * cost. */
    for (i = 0; i < 20000u && seen != 3u; i++) {
      seen |= (UINT8)(1u << ((io_in8(ND_VGA_STATUS) & ND_VGA_VRETRACE) ? 1u
                                                                     : 0u));
      if ((i & 255u) == 255u && (nd_tsc() - t0) > ND_PROBE_CYCLES) {
        break;
      }
    }
    g_retrace = (seen == 3u) ? 1u : 2u;
    g_retrace_probe_us = (UINT32)((nd_tsc() - t0) / 1000u);
    g_retrace_probe_reads = i;
  }
}

/* Enter the blanking interval if it is about to start. Bounded on purpose:
 * the alternative - sleeping until the next frame - would stall everything
 * that runs off the same timer for up to 16 ms. */
static void present_wait_blank(nd_rect_t r) {
  UINT32 spins;
  UINT64 t0;

  if (g_retrace != 1u) {
    return;
  }
  /* A present this large cannot finish inside the blank interval, so
   * waiting for it only adds latency: the copy would start visible anyway.
   * Wait for small updates, where the copy really can hide in the blank. */
  if ((INT64)r.w * (INT64)r.h >= ND_BLANK_MIN_AREA) {
    return;
  }
  if ((io_in8(ND_VGA_STATUS) & ND_VGA_VRETRACE) != 0u) {
    return;
  }
  t0 = nd_tsc();
  for (spins = 0; spins < ND_BLANK_SPINS; spins++) {
    if ((io_in8(ND_VGA_STATUS) & ND_VGA_VRETRACE) != 0u) {
      return;
    }
    if ((spins & 7u) == 7u && (nd_tsc() - t0) > ND_BLANK_CYCLES) {
      return;
    }
    __asm__ volatile("pause");
  }
}

/* One pixel straight into a framebuffer, ignoring the scissor: the pointer
 * overlay has to be paintable on any output, and its coordinates were
 * clamped before it got here. */
static void fb_pixel(nd_surface_t *s, INT32 x, INT32 y, nd_color_t c) {
  if (x < 0 || y < 0 || x >= s->w || y >= s->h) {
    return;
  }
  s->px[(UINT32)y * s->stride + (UINT32)x] = nd_hw_pixel(s, c);
}

/* Where a rectangle of `src` lands on `dst`: 1:1 with no offset when the
 * two agree, otherwise scaled to fit (aspect preserved) and centred, with
 * letterbox margins. Shared by output present and pointer overlay. */
typedef struct {
  INT64 scale; /* 1000 = one destination pixel per source pixel */
  INT32 off_x;
  INT32 off_y;
} nd_map_t;

/* Copy a rectangle between two surfaces at independent origins. The primary
 * fast path used to be surface_copy() with identical source/destination
 * coordinates; extend mode needs the output viewport's source origin to
 * differ from the physical scanout origin. */
static void surface_copy_at(nd_surface_t *dst, INT32 dx, INT32 dy,
                            const nd_surface_t *src, INT32 sx, INT32 sy,
                            INT32 w, INT32 h) {
  INT32 y;
  UINT64 bytes = (UINT64)w * 4u;
  int   swap = (surface_swapped(dst) != surface_swapped(src));
  int   nt = (dst->fb != 0) ? 1 : 0;

  if (w <= 0 || h <= 0) {
    return;
  }
  for (y = 0; y < h; y++) {
    const UINT32 *s = src->px + (UINT32)(sy + y) * src->stride + (UINT32)sx;
    UINT32       *d = dst->px + (UINT32)(dy + y) * dst->stride + (UINT32)dx;

    if (nt && !swap) {
      UINT64 i = 0u;

      for (; i + 16u <= bytes; i += 16u) {
        nt_copy16((UINT8 *)(void *)d + i, (const UINT8 *)(const void *)s + i);
      }
      if (i < bytes) {
        nt_fence();
        memcpy((UINT8 *)(void *)d + i, (const UINT8 *)(const void *)s + i,
               bytes - i);
      }
    } else if (nt && swap) {
      UINT32 x = 0u;

      for (; x + 4u <= (UINT32)w; x += 4u) {
        UINT64 lo = SWAP_RB64(*(const UINT64 *)(const void *)(s + x));
        UINT64 hi = SWAP_RB64(*(const UINT64 *)(const void *)(s + x + 2));

        nt_copy16_swap((UINT8 *)(void *)(d + x), lo, hi);
      }
      nt_fence();
      for (; x < (UINT32)w; x++) {
        d[x] = swap_rb(s[x]);
      }
    } else if (!swap) {
      memcpy(d, s, bytes);
    } else {
      UINT32 x = 0u;

      for (; x + 4u <= (UINT32)w; x += 4u) {
        UINT64 lo = SWAP_RB64(*(const UINT64 *)(const void *)(s + x));
        UINT64 hi = SWAP_RB64(*(const UINT64 *)(const void *)(s + x + 2));

        *(UINT64 *)(void *)(d + x) = lo;
        *(UINT64 *)(void *)(d + x + 2) = hi;
      }
      for (; x < (UINT32)w; x++) {
        d[x] = swap_rb(s[x]);
      }
    }
  }
  if (nt) {
    nt_fence();
  }
}

/* Map a logical output view (view_w x view_h) into a physical scanout with
 * aspect preserved and centred. Shared by scaled present and pointer. */
static nd_map_t view_map(UINT32 view_w, UINT32 view_h, const nd_surface_t *dst) {
  nd_map_t m;

  m.scale = 1000;
  m.off_x = 0;
  m.off_y = 0;
  if (view_w == 0u || view_h == 0u) {
    return m;
  }
  if (dst->w != (INT32)view_w || dst->h != (INT32)view_h) {
    if ((INT64)dst->h * (INT64)view_w < (INT64)dst->w * (INT64)view_h) {
      m.scale = (INT64)dst->h * 1000 / (INT64)view_h;
    } else {
      m.scale = (INT64)dst->w * 1000 / (INT64)view_w;
    }
    if (m.scale < 1) {
      m.scale = 1;
    }
    m.off_x = (INT32)(((INT64)dst->w - (INT64)view_w * m.scale / 1000) / 2);
    m.off_y = (INT32)(((INT64)dst->h - (INT64)view_h * m.scale / 1000) / 2);
  }
  return m;
}

static void clear_output(nd_surface_t *dst) {
  UINT32 x, y;
  nd_color_t bg = ND_RGB(0x10, 0x14, 0x1C);

  for (y = 0u; y < (UINT32)dst->h; y++) {
    for (x = 0u; x < (UINT32)dst->w; x++) {
      fb_pixel(dst, (INT32)x, (INT32)y, bg);
    }
  }
}

/* Blit one damage rectangle (canvas coordinates) through an output viewport
 * into that output's physical scanout. Exact-size views use the fast row
 * copy; scaled views sample nearest-neighbour so a 1920x1080 logical desktop
 * fills a 2560x1440 panel, or a 720p desktop fills a 4K panel, without
 * needing a hardware mode change after ExitBootServices. */
static void blit_view_rect(nd_surface_t *dst, const nd_surface_t *src,
                           INT32 vx, INT32 vy, UINT32 vw, UINT32 vh,
                           nd_rect_t r) {
  nd_rect_t   view = nd_rect(vx, vy, (INT32)vw, (INT32)vh);
  nd_rect_t   lr = nd_rect_intersect(r, view);
  nd_map_t    m;
  INT32       dx0, dx1, dy0, dy1, x, y;
  INT64       img_x1, img_y1;

  if (nd_rect_empty(lr) || dst->px == 0 || src->px == 0) {
    return;
  }
  lr.x -= vx;
  lr.y -= vy;
  if (dst->w == (INT32)vw && dst->h == (INT32)vh) {
    surface_copy_at(dst, lr.x, lr.y, src, lr.x + vx, lr.y + vy, lr.w, lr.h);
    return;
  }
  m = view_map(vw, vh, dst);
  img_x1 = (INT64)m.off_x + (INT64)vw * m.scale / 1000;
  img_y1 = (INT64)m.off_y + (INT64)vh * m.scale / 1000;
  dx0 = m.off_x + (INT32)((INT64)lr.x * m.scale / 1000);
  dx1 = m.off_x + (INT32)(((INT64)(lr.x + lr.w) * m.scale + 999) / 1000);
  dy0 = m.off_y + (INT32)((INT64)lr.y * m.scale / 1000);
  dy1 = m.off_y + (INT32)(((INT64)(lr.y + lr.h) * m.scale + 999) / 1000);
  if (dx0 < m.off_x) dx0 = m.off_x;
  if (dy0 < m.off_y) dy0 = m.off_y;
  if ((INT64)dx0 < 0) dx0 = 0;
  if ((INT64)dy0 < 0) dy0 = 0;
  if ((INT64)dx1 > dst->w) dx1 = dst->w;
  if ((INT64)dy1 > dst->h) dy1 = dst->h;
  if ((INT64)dx1 > img_x1) dx1 = (INT32)img_x1;
  if ((INT64)dy1 > img_y1) dy1 = (INT32)img_y1;
  for (y = dy0; y < dy1; y++) {
    INT32 sy = (INT32)((INT64)(y - m.off_y) * 1000 / m.scale);

    if (sy < 0) sy = 0;
    if (sy >= (INT32)vh) sy = (INT32)vh - 1;
    for (x = dx0; x < dx1; x++) {
      INT32 sx = (INT32)((INT64)(x - m.off_x) * 1000 / m.scale);

      if (sx < 0) sx = 0;
      if (sx >= (INT32)vw) sx = (INT32)vw - 1;
      fb_pixel(dst, x, y, nd_get_pixel(src, vx + sx, vy + sy));
    }
  }
}

static void present_outputs_rect(const nd_damage_t *vis, int clear_margins) {
  const nd_surface_t *src = &g_frame;
  UINT32              i;
  UINT32              n;

  if (!g_frame_ok || src->px == 0) {
    return;
  }
  n = nd_mm_count();
  if (n == 0u) {
    surface_copy_at(&g_screen, 0, 0, src, 0, 0, src->w, src->h);
    return;
  }
  for (i = 0u; i < n; i++) {
    const nd_mm_output_t *mo = nd_mm_output(i);
    nd_surface_t         *dst;
    nd_map_t              m;
    INT32                 vx, vy;
    UINT32                vw, vh, k;

    if (mo == 0 || !mo->present || !mo->enabled) {
      continue;
    }
    dst = output_surface(i);
    if (dst == 0 || dst->px == 0) {
      continue;
    }
    if (nd_mm_view(i, &vx, &vy, &vw, &vh) != 0) {
      continue;
    }
    m = view_map(vw, vh, dst);
    if (clear_margins &&
        (dst->w != (INT32)vw || dst->h != (INT32)vh ||
         m.off_x != 0 || m.off_y != 0)) {
      clear_output(dst);
    }
    for (k = 0u; k < vis->n; k++) {
      blit_view_rect(dst, src, vx, vy, vw, vh, vis->r[k]);
    }
  }
}

/* Save-under for the software pointer. The old design composited the arrow
 * on the glass and asked the compositor to repaint its rectangle on every
 * move; that made a 12x20 pointer expand the WM damage union, sometimes to
 * the whole screen, and any present path that did not consume the damage
 * left a ghost. Keeping the pixels under the arrow makes pointer movement
 * independent of scene damage and keeps present rectangles small. */
static void cursor_mark_damage(INT32 x, INT32 y) {
  nd_rect_t r = nd_rect(x, y, ND_CURSOR_W, ND_CURSOR_H);

  g_cursor_damage_rect = g_cursor_damage_valid
                             ? nd_rect_union(g_cursor_damage_rect, r)
                             : r;
  g_cursor_damage_valid = 1;
}

static void cursor_restore(void) {
  INT32 row;
  INT32 col;

  if (!g_cursor_under_valid) {
    return;
  }
  /* Fill the hole from the compositor's buffer, not from the snapshot taken
   * when the arrow was drawn. The scene under the pointer changes - a
   * window moves, the clock ticks, the wallpaper is repainted - and
   * replaying a stale snapshot paints a 12x20 ghost of the old scene onto
   * the glass that nothing ever repaints. The canvas is the authority for
   * what the screen shows, so the hole is filled from it. */
  if (g_frame_ok) {
    nd_damage_t d;

    nd_damage_reset(&d);
    nd_damage_add(&d, nd_rect(g_cursor_under_x, g_cursor_under_y, ND_CURSOR_W,
                              ND_CURSOR_H));
    present_outputs_rect(&d, 0);
  } else {
    /* No canvas: the scanout is the scene, and the snapshot is the only
     * copy of it that exists. */
    for (row = 0; row < ND_CURSOR_H; row++) {
      for (col = 0; col < ND_CURSOR_W; col++) {
        fb_pixel(&g_screen, g_cursor_under_x + col, g_cursor_under_y + row,
                 g_cursor_under[row * ND_CURSOR_W + col]);
      }
    }
  }
  g_cursor_under_valid = 0;
}

static void cursor_save_under(void) {
  INT32 row;
  INT32 col;

  for (row = 0; row < ND_CURSOR_H; row++) {
    for (col = 0; col < ND_CURSOR_W; col++) {
      g_cursor_under[row * ND_CURSOR_W + col] =
          g_frame_ok ? nd_get_pixel(&g_frame, g_cx + col, g_cy + row)
                     : nd_get_pixel(&g_screen, g_cx + col, g_cy + row);
    }
  }
  g_cursor_under_x = g_cx;
  g_cursor_under_y = g_cy;
  g_cursor_under_valid = 1;
}

static nd_map_t __attribute__((unused))
map_of(const nd_surface_t *src, const nd_surface_t *dst) {
  nd_map_t m;

  m.scale = 1000;
  m.off_x = 0;
  m.off_y = 0;
  if (dst->w != src->w || dst->h != src->h) {
    if ((INT64)dst->h * (INT64)src->w < (INT64)dst->w * (INT64)src->h) {
      m.scale = (INT64)dst->h * 1000 / (INT64)src->h;
    } else {
      m.scale = (INT64)dst->w * 1000 / (INT64)src->w;
    }
    m.off_x = (INT32)(((INT64)dst->w - (INT64)src->w * m.scale / 1000) / 2);
    m.off_y = (INT32)(((INT64)dst->h - (INT64)src->h * m.scale / 1000) / 2);
  }
  return m;
}

static void cursor_paint(nd_surface_t *dst, INT32 x, INT32 y) {
  INT32 row;

  for (row = 0; row < ND_CURSOR_H; row++) {
    const char *line = g_cursor_shape[row];
    INT32       col;

    for (col = 0; col < ND_CURSOR_W; col++) {
      if (line[col] == 'X') {
        fb_pixel(dst, x + col, y + row, ND_RGB(0, 0, 0));
      } else if (line[col] == 'W') {
        fb_pixel(dst, x + col, y + row, ND_RGB(0xE8, 0xEC, 0xF2));
      }
    }
  }
}

/* The pointer rides on top of every present, on every output. Drawing it
 * here rather than at the end of an input handler is what removes the
 * blink: the arrow is part of the frame, not a patch that has to be
 * removed and reapplied around it. */
static void cursor_overlay(void) {
  UINT32 i;

  if (!g_cursor_visible) {
    return;
  }
  if (g_cursor_under_valid &&
      (g_cursor_under_x != g_cx || g_cursor_under_y != g_cy)) {
    cursor_restore();
  }
  if (!g_cursor_under_valid) {
    cursor_save_under();
  }
  cursor_paint(&g_screen, g_cx, g_cy);
  {
    UINT32 n = nd_mm_count();

    for (i = 0; i < n; i++) {
      const nd_mm_output_t *mo = nd_mm_output(i);
      nd_surface_t         *dst;
      nd_map_t              m;
      INT32                 vx, vy, lx, ly;
      UINT32                vw, vh;

      if (mo == 0 || !mo->present || !mo->enabled) {
        continue;
      }
      dst = output_surface(i);
      if (dst == 0 || dst->px == 0) {
        continue;
      }
      if (nd_mm_view(i, &vx, &vy, &vw, &vh) != 0) {
        continue;
      }
      lx = g_cx - vx;
      ly = g_cy - vy;
      /* In extend mode the pointer is drawn only on the output whose
       * viewport contains the hotspot; in clone mode every viewport is the
       * whole canvas, so every enabled output gets it. */
      if (lx < 0 || ly < 0 || (UINT32)lx >= vw || (UINT32)ly >= vh) {
        continue;
      }
      m = view_map(vw, vh, dst);
      cursor_paint(dst, m.off_x + (INT32)((INT64)lx * m.scale / 1000),
                   m.off_y + (INT32)((INT64)ly * m.scale / 1000));
    }
  }
}

/* Forward declarations for the pointer diagnostics, which nd_present()
 * reports but whose state lives with the cursor code below. */
static int        nd_diag_rate(UINT32 n, UINT32 period);
static void       hal_dec(UINT32 v);
static UINT32     g_diag_present_diag;

/* The first present and the first one after an external writer must cover
 * the whole glass. A damage-only copy leaves every pixel outside its
 * rectangle at whatever the previous owner put there - black after the
 * framebuffer was cleared, or a stale boot/splash band. */
static int g_present_full = 1;
static int g_presented_once;

void nd_present_invalidate(void) {
  g_present_full = 1;
}

void nd_present_region(const nd_damage_t *d) {
  nd_damage_t vis;
  nd_rect_t   area;
  UINT64      t0;
  UINT64      t1;
  UINT64      t2;
  UINT64      cycles;
  UINT32      i;
  INT32       cv_w, cv_h;
  int         full;
  int         full_redraw = 0;
  int         first_full = 0;

  if (!g_screen_ready || g_screen.px == 0 || d == 0 || d->n == 0u) {
    return;
  }
  cv_w = g_frame_ok ? g_frame.w : g_screen.w;
  cv_h = g_frame_ok ? g_frame.h : g_screen.h;
  /* Clip once, up front: the copy loop is the hot path of the whole system
   * and must not repeat work the caller already did. Coordinates are logical
   * desktop coordinates, so the canvas (not the primary scanout) is the clip
   * rectangle in extend mode and when a logical mode differs from scanout. */
  vis.n = 0u;
  for (i = 0u; i < d->n && i < ND_DAMAGE_MAX; i++) {
    nd_rect_t r = nd_rect_intersect(d->r[i], nd_rect(0, 0, cv_w, cv_h));

    if (!nd_rect_empty(r)) {
      vis.r[vis.n] = r;
      vis.n++;
    }
  }
  /* The pointer's own damage belongs to this frame too. Without it, a move
   * over an otherwise idle desktop would wait for scene damage that never
   * comes - with it, the arrow still advances once per frame. */
  if (g_cursor_damage_valid) {
    nd_rect_t r = nd_rect_intersect(g_cursor_damage_rect,
                                    nd_rect(0, 0, cv_w, cv_h));

    g_cursor_damage_valid = 0;
    if (!nd_rect_empty(r)) {
      if (vis.n < ND_DAMAGE_MAX) {
        vis.r[vis.n] = r;
        vis.n++;
      } else {
        vis.r[0] = nd_rect_union(vis.r[0], r);
      }
    }
  }
  if (vis.n == 0u) {
    return;
  }
  if (g_frame_ok && (g_present_full || !g_presented_once)) {
    /* The canvas is authoritative and this is the first (or first after a
     * mode change) commit: do not trust any caller-supplied rectangle. */
    vis.n = 1u;
    vis.r[0] = nd_rect(0, 0, cv_w, cv_h);
    full_redraw = 1;
    g_present_full = 0;
    g_presented_once = 1;
  }
  area = nd_damage_bounds(&vis);
  /* Start before the blank wait: on a machine whose CRTC has no usable
   * retrace bit that wait is a bounded spin, and it is part of what the
   * caller experiences as a frame. The serial line is written after the
   * final TSC read, so logging is never inside the measured interval. */
  t0 = nd_tsc();
  /* Take the pointer out of the glass before the copy, otherwise the old
   * arrow is either baked into the new frame or left behind when the
   * rectangle does not cover it. */
  if (g_cursor_visible) {
    cursor_restore();
  }
  present_wait_blank(area);
  t1 = nd_tsc();
  if (g_frame_ok) {
    /* One logical canvas, one mapped rectangle per enabled output: clone
     * shows the whole canvas on each head, extend slices it by the layout
     * viewport. Scaled modes clear letterbox margins on a full frame. */
    present_outputs_rect(&vis, full_redraw);
  }
  t2 = nd_tsc();
  /* Mirrors are refreshed from the composed buffer, not from the primary:
   * reading the primary back would mean reading uncached MMIO a pixel at a
   * time, and it would copy whatever the scanout happens to hold halfway
   * through the blit above. */
  cursor_overlay();
  /* A write-combining framebuffer keeps stores in a buffer until a fence
   * or another serialising event. Without this the scanout can read old
   * pixels after a small present, and a following UC reader (the text
   * console before it stands down) can disagree with what was just drawn. */
  __asm__ volatile("sfence" : : : "memory");
  cycles = nd_tsc() - t0;

  full = (vis.n == 1u && area.w == cv_w && area.h == cv_h);
  g_present_stats.frames++;
  g_present_stats.cycles += cycles;
  g_present_stats.pixels += nd_damage_area(&vis);
  if (cycles > g_present_stats.max_cycles) {
    g_present_stats.max_cycles = cycles;
  }
  if (full && g_present_stats.frames <= 3u) {
    first_full = 1;
  }
  /* B-28: split the first whole-screen presents into the three things they
   * actually do - wait for blank, copy, everything else - and say what the
   * scanout's memory type is at that moment. Measured on the EliteBook the
   * first two whole-screen presents cost 586 ms and 707 ms while the third
   * onward cost 1.4 ms; only a breakdown taken on the machine can say
   * whether that was an uncached mapping (fixable) or something that
   * resolves itself (not). */
  if (first_full) {
    kputs("[NDP] full present#");
    hal_dec((UINT32)g_present_stats.frames);
    kputs(" wait=");
    hal_dec((UINT32)(t1 - t0));
    kputs(" copy=");
    hal_dec((UINT32)(t2 - t1));
    kputs(" rest=");
    hal_dec((UINT32)(cycles - (t2 - t0)));
    kputs(" wc=");
    hal_dec((UINT32)nd_framebuffer_is_wc());
    kputs("\n");
  }
  g_present_seq++;
  /* (d) Paint/present geometry. The arrow is composited only where this
   * present covers it, so `cur_in=0` on a pointer move is the difference
   * between "damage was eaten by the clip" and "the pointer was never
   * composited". Full-screen presents and the first few partials are logged
   * one by one; steady state every 60th. The rectangle count is part of the
   * line because that is what a region present is for: one 32x32 rect and
   * the pointer's two are cheap, eight means the frame really moved. */
  {
    nd_rect_t cur = nd_rect(g_cx, g_cy, ND_CURSOR_W, ND_CURSOR_H);
    int in = !nd_rect_empty(nd_rect_intersect(area, cur));

    g_diag_present_diag++;
    /* B-34: same reason as the scheduler beacon - a per-sixtieth-frame line
     * has no business outbidding a real diagnostic once the console is down
     * to a trickle. The first four presents (the ones that prove the pipeline
     * came up) still go out. */
    if ((full || nd_diag_rate(g_diag_present_diag, 60u)) &&
        (g_diag_present_diag <= 4u || !serial_is_quiet())) {
      kputs("[NDP] present#");
      hal_dec(g_diag_present_diag);
      kputs(" area=");
      hal_dec((UINT32)area.w);
      kputs("x");
      hal_dec((UINT32)area.h);
      kputs(" rects=");
      hal_dec(vis.n);
      kputs(" px=");
      hal_dec((UINT32)nd_damage_area(&vis));
      kputs(" cur=");
      hal_dec((UINT32)g_cx);
      kputs(",");
      hal_dec((UINT32)g_cy);
      kputs(" cur_in=");
      hal_dec((UINT32)in);
      kputs(" visible=");
      hal_dec((UINT32)g_cursor_visible);
      kputs("\n");
    }
  }
  /* Whole-screen presents are the expensive ones (boot handover, theme
   * change, language change) and are logged one by one. Steady-state damage
   * presents are summarised every 60 frames instead of flooding COM1. */
  if (full || (g_present_seq % 60u) == 0u) {
    nd_frame_timing("present", t0, t0 + cycles,
                    (UINT32)area.w, (UINT32)area.h);
  }
}

void nd_present(nd_rect_t r) {
  nd_damage_t d;

  nd_damage_reset(&d);
  nd_damage_add(&d, r);
  nd_present_region(&d);
}

static int canvas_resize(UINT32 w, UINT32 h) {
  nd_surface_t ns;
  INT32        cw, ch, y;

  if (w < 320u || h < 200u || w > 16384u || h > 8192u) {
    return -1;
  }
  if (!g_frame_ok) {
    return -1;
  }
  if (g_frame.w == (INT32)w && g_frame.h == (INT32)h) {
    return 0;
  }
  if (nd_surface_create(&ns, (INT32)w, (INT32)h) != 0) {
    return -1;
  }
  nd_clear(&ns, ND_RGB(0x10, 0x14, 0x1C));
  /* Preserve the overlapping top-left region so switching mode/layout does
   * not flash a blank frame before the shell repaints; new area is desktop
   * background until the compositor draws into it. */
  cw = (g_frame.w < ns.w) ? g_frame.w : ns.w;
  ch = (g_frame.h < ns.h) ? g_frame.h : ns.h;
  for (y = 0; y < ch; y++) {
    memcpy(ns.px + (UINT32)y * ns.stride,
           g_frame.px + (UINT32)y * g_frame.stride, (UINT64)cw * 4u);
  }
  nd_surface_destroy(&g_frame);
  g_frame = ns;
  g_frame_ok = 1;
  nd_surface_reset_clip(&g_frame);
  return 0;
}

int nd_display_apply(void) {
  UINT32 w = 0u, h = 0u;
  UINT32 i, n;
  int    rc = 0;

  if (!g_screen_ready || !g_frame_ok) {
    return -1;
  }
  n = nd_mm_count();
  for (i = 0u; i < n; i++) {
    const nd_mm_output_t *mo = nd_mm_output(i);

    if (mo == 0 || !mo->present || !mo->enabled) {
      continue;
    }
    if (bind_output_surface(i) != 0) {
      kputs("[ND] output ");
      kputs_hex((UINT64)i);
      kputs(" framebuffer map failed\n");
      if (i != 0u) {
        (void)nd_mm_enable(i, 0);
      }
      rc = -1;
    }
  }
  if (nd_mm_canvas_size(&w, &h) != 0) {
    return -1;
  }
  if (canvas_resize(w, h) != 0) {
    kputs("[ND] canvas resize failed\n");
    return -1;
  }
  if (g_cx > g_frame.w - ND_CURSOR_W) {
    g_cx = (g_frame.w > ND_CURSOR_W) ? g_frame.w - ND_CURSOR_W : 0;
  }
  if (g_cy > g_frame.h - ND_CURSOR_H) {
    g_cy = (g_frame.h > ND_CURSOR_H) ? g_frame.h - ND_CURSOR_H : 0;
  }
  nd_present_invalidate();
  nd_present(nd_rect(0, 0, g_frame.w, g_frame.h));
  return rc;
}

int nd_display_set_topology(UINT32 mode) {
  if (nd_mm_set_topology(mode) != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_enable_output(UINT32 index, int enabled) {
  if (nd_mm_enable(index, enabled) != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_set_primary(UINT32 index) {
  if (nd_mm_set_primary(index) != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_set_resolution(UINT32 index, UINT32 w, UINT32 h,
                              UINT32 refresh_mhz) {
  if (nd_mm_set_resolution(index, w, h, refresh_mhz) != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_set_position(UINT32 index, INT32 x, INT32 y) {
  if (nd_mm_set_position(index, x, y) != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_place_output(UINT32 index, UINT32 rel) {
  if (nd_mm_place_relative(index, rel) != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_auto_layout(void) {
  if (nd_mm_auto_layout() != 0) {
    return -1;
  }
  return nd_display_apply();
}

int nd_display_reset_topology(void) {
  topology_load_defaults();
  if (!g_screen_ready || !g_frame_ok) {
    return -1;
  }
  return nd_display_apply();
}

const nd_output_t *nd_outputs(UINT32 *count) {
  if (count != 0) {
    *count = g_reported_count;
  }
  return g_reported;
}

nd_surface_t *nd_screen(void) { return g_screen_ready ? &g_screen : 0; }

int nd_wait_vsync(void) {
  present_probe();
  if (g_retrace != 1u) {
    return 0;
  }
  if ((io_in8(ND_VGA_STATUS) & ND_VGA_VRETRACE) != 0u) {
    return 1;
  }
  present_wait_blank(nd_rect(0, 0, g_screen.w, g_screen.h));
  return 1;
}

void nd_crtc_blit(UINT32 index, const UINT32 *src, UINT32 src_stride,
                  INT32 x, INT32 y, UINT32 w, UINT32 h) {
  nd_surface_t *dst;
  nd_rect_t     r;
  INT32         row;

  if (src == 0 || w == 0u || h == 0u || src_stride < w) {
    return;
  }
  dst = output_surface(index);
  if (!g_screen_ready || dst == 0 || dst->px == 0) {
    return;
  }
  r = nd_rect_intersect(nd_rect(x, y, (INT32)w, (INT32)h),
                        nd_rect(0, 0, dst->w, dst->h));
  if (nd_rect_empty(r)) {
    return;
  }
  {
    int swap = surface_swapped(dst); /* source is canonical ARGB, not fb */
    UINT32 sx0 = (UINT32)(r.x - x);  /* source offsets that clipping removed */
    UINT32 sy0 = (UINT32)(r.y - y);

    for (row = 0; row < r.h; row++) {
      const UINT32 *s = src + (UINT32)(sy0 + (UINT32)row) * src_stride + sx0;
      UINT32       *d = dst->px + (UINT32)(r.y + row) * dst->stride +
                        (UINT32)r.x;
      UINT32        col;

      if (!swap) {
        memcpy(d, s, (UINT64)r.w * 4u);
      } else {
        for (col = 0; col < (UINT32)r.w; col++) {
          d[col] = swap_rb(s[col]);
        }
      }
    }
  }
}

/* Present a rectangle of the composed canvas through the live multi-monitor
 * topology. Kept as a public entry for callers that still refresh mirrors
 * by rectangle; the real work is the same output-view blit nd_present uses. */
void nd_mirror_rect(nd_rect_t r) {
  nd_damage_t d;

  if (!g_frame_ok || g_frame.px == 0) {
    return;
  }
  nd_damage_reset(&d);
  nd_damage_add(&d, r);
  present_outputs_rect(&d, 0);
}

/* ---- software pointer ------------------------------------------------- */

/* ---- permanent pointer diagnostics -------------------------------------
 * "The cursor does not move" has three distinct causes that look identical
 * on the glass: nobody calls nd_cursor_set, the damage is consumed but the
 * presented rectangle does not contain the arrow, or the arrow is not
 * composited because it is still hidden. One line each time the pointer
 * moves (throttled), plus a take-damage line, tells them apart without a
 * rebuild. Quiet by construction: nothing is printed while the mouse is
 * idle. */
static UINT32 g_diag_cur_set;

static int nd_diag_rate(UINT32 n, UINT32 period) {
  return n <= 4u || (n % period) == 0u;
}

/* Decimal, because cursor coordinates and areas are read as numbers. */
static void hal_dec(UINT32 v) {
  char buf[12];
  int  i = 11;

  buf[i] = 0;
  if (v == 0u) {
    buf[--i] = '0';
  }
  while (v != 0u && i > 0) {
    buf[--i] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  kputs(&buf[i]);
}

void nd_cursor_hide(void) {
  if (!g_screen_ready || !g_cursor_visible) {
    return;
  }
  cursor_restore();
  g_cursor_visible = 0;
  /* The arrow is gone from the glass right now; a pending move must not
   * bring it back on the next present. */
  g_cursor_damage_valid = 0;
}

void nd_cursor_set(INT32 x, INT32 y) {
  INT32 cw, ch;

  if (!g_screen_ready) {
    return;
  }
  /* Pointer coordinates live in logical desktop space, which is the canvas:
   * in extend mode it spans every monitor, not just the primary scanout. */
  cw = g_frame_ok ? g_frame.w : g_screen.w;
  ch = g_frame_ok ? g_frame.h : g_screen.h;
  if (x < 0) {
    x = 0;
  }
  if (y < 0) {
    y = 0;
  }
  if (cw > ND_CURSOR_W && x > cw - ND_CURSOR_W) {
    x = cw - ND_CURSOR_W;
  }
  if (ch > ND_CURSOR_H && y > ch - ND_CURSOR_H) {
    y = ch - ND_CURSOR_H;
  }
  if (x == g_cx && y == g_cy) {
    return;
  }
  g_diag_cur_set++;
  /* Collect, do not paint. Every point the pointer passed through in this
   * frame belongs to the same visible movement, and the present at the end of
   * the frame restores once from the old spot and overlays once at the final
   * one. Painting here would do that pair per sample, and with a 1 kHz tablet
   * that is dozens of full save/restore passes for one frame on the glass. */
  if (g_cursor_visible) {
    cursor_mark_damage(g_cx, g_cy);
    cursor_mark_damage(x, y);
  }
  g_cx = x;
  g_cy = y;
  if (nd_diag_rate(g_diag_cur_set, 200u)) {
    kputs("[NDC] cursor set#");
    hal_dec(g_diag_cur_set);
    kputs(" to ");
    hal_dec((UINT32)x);
    kputs(",");
    hal_dec((UINT32)y);
    kputs(" visible=");
    hal_dec((UINT32)g_cursor_visible);
    kputs("\n");
  }
}

void nd_cursor_get(INT32 *x, INT32 *y) {
  if (x != 0) {
    *x = g_cx;
  }
  if (y != 0) {
    *y = g_cy;
  }
}

void nd_cursor_draw(void) {
  if (!g_screen_ready || g_cursor_visible) {
    return;
  }
  g_cursor_visible = 1;
  cursor_overlay();
  g_cursor_damage_valid = 0;
}

int nd_cursor_take_damage(nd_rect_t *out) {
  /* The union of every position the pointer occupied since the last call:
   * the caller adds it to its own damage list so one present covers the
   * movement. The compositor also drains it inside nd_present_region(), so a
   * desktop that never asks still shows the pointer. */
  if (!g_cursor_damage_valid) {
    return 0;
  }
  if (out != 0) {
    *out = g_cursor_damage_rect;
  }
  g_cursor_damage_valid = 0;
  return 1;
}
