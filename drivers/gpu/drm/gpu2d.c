/**
 * Novus OS - the 2D engine seam. See gpu2d.h.
 */

#include "kernel.h"
#include "gpu2d.h"
#include "novus/drm.h"
#include "gpu_intel.h"

#define GPU2D_ENODEV (-19)

typedef struct {
  const char *name;
  /* Bring-up. Returns 0 when this backend can actually drive the engine it
   * names, non-zero otherwise; a backend is only selected on 0. */
  int (*init)(void);
  void (*fill_span)(UINT32 *row, UINT32 count, UINT32 hw);
  void (*copy_row)(UINT32 *dst, const UINT32 *src, UINT32 count);
  void (*blit)(UINT32 *dst, UINT32 dstride, const UINT32 *src, UINT32 sstride,
               UINT32 w, UINT32 h);
} gpu2d_ops_t;

static const gpu2d_ops_t *g_ops;
static UINT64             g_spans;
static UINT64             g_blits;
static int                g_intel_blit_logged;

/* ------------------------------------------------------------------ CPU ---
 *
 * The software backend. Two things matter here and nothing else:
 *
 * 1. Write the widest word the destination can take. A framebuffer row that
 *    starts on an 8-byte boundary takes two pixels per store; over uncached
 *    memory (the framebuffer is mapped UC) that halves the number of writes
 *    that leave the CPU, which is the actual cost.
 * 2. Never branch per pixel. The tail is handled once, after the body.
 */
static void soft_fill_span(UINT32 *row, UINT32 count, UINT32 hw) {
  UINT64 pair = ((UINT64)hw << 32) | (UINT64)hw;
  UINT32 n;

  if (count == 0u) {
    return;
  }
  /* An unaligned 64-bit store to UC memory is split by the CPU into two
   * accesses, so it buys nothing; fall back to words. */
  if (((UINTN)row & 7u) == 0u && count >= 2u) {
    UINT64 *p = (UINT64 *)row;
    UINT32  pairs = count >> 1;

    n = pairs;
    while (n >= 4u) {
      p[0] = pair;
      p[1] = pair;
      p[2] = pair;
      p[3] = pair;
      p += 4;
      n -= 4u;
    }
    while (n-- > 0u) {
      *p++ = pair;
    }
    if ((count & 1u) != 0u) {
      *row = hw;                      /* the odd tail pixel, one store */
      return;
    }
    return;
  }
  n = count;
  while (n-- > 0u) {
    *row++ = hw;
  }
}

static void soft_copy_row(UINT32 *dst, const UINT32 *src, UINT32 count) {
  UINT64       *d;
  const UINT64 *s;
  UINT32        n;

  if (count == 0u) {
    return;
  }
  if ((((UINTN)dst | (UINTN)src) & 7u) == 0u && count >= 2u) {
    d = (UINT64 *)dst;
    s = (const UINT64 *)src;
    n = count >> 1;
    while (n >= 4u) {
      d[0] = s[0];
      d[1] = s[1];
      d[2] = s[2];
      d[3] = s[3];
      d += 4;
      s += 4;
      n -= 4u;
    }
    while (n-- > 0u) {
      *d++ = *s++;
    }
    if ((count & 1u) != 0u) {
      dst += count - 1u;
      src += count - 1u;
      *dst = *src;
    }
    return;
  }
  while (count-- > 0u) {
    *dst++ = *src++;
  }
}

static void soft_blit(UINT32 *dst, UINT32 dstride, const UINT32 *src,
                      UINT32 sstride, UINT32 w, UINT32 h) {
  UINT32 y;

  for (y = 0; y < h; y++) {
    soft_copy_row(dst + (UINTN)y * dstride, src + (UINTN)y * sstride, w);
  }
}

static int soft_init(void) { return 0; }

static const gpu2d_ops_t g_backend_soft = {
  "software",
  soft_init,
  soft_fill_span,
  soft_copy_row,
  soft_blit,
};

/* -------------------------------------------------------------- vendors ---
 *
 * Each entry below is a place a real driver will land, and each
 * returns ENODEV today: the controller's registers may be reachable, but a
 * 2D engine is driven through a command stream (AMD: ring + DCN,
 * NVIDIA: pushbuffer + a GSP-negotiated
 * channel), and none of those exist yet. Reporting "no device" keeps the
 * compositor on the software path instead of writing garbage into the
 * framebuffer.
 */

/* Intel Gen9..Xe: needs the graphics ring, the GTT and the display engine
 * programmed by us rather than by the firmware. Not started. */
static int intel_init(void) {
  if (gpu_vendor() != GPU_VENDOR_INTEL || gpu_mmio_phys() == 0u) {
    return GPU2D_ENODEV;
  }
  kputs("[GPU2D] Intel 2D engine: registers reachable, command stream not "
        "written yet (needs ring + GTT)\n");
  return GPU2D_ENODEV;
}

/* AMD GCN..RDNA: needs the ring, the IH and, on APUs, the DCN block. */
static int amd_init(void) {
  if (gpu_vendor() != GPU_VENDOR_AMD || gpu_mmio_phys() == 0u) {
    return GPU2D_ENODEV;
  }
  kputs("[GPU2D] AMD 2D engine: registers reachable, command stream not "
        "written yet (needs ring + IH)\n");
  return GPU2D_ENODEV;
}

/* NVIDIA Turing..Blackwell: the display engine cannot be driven at all
 * before the GSP firmware has been booted and a channel negotiated, and
 * that firmware is signed vendor code we do not ship. Until then a
 * GeForce behaves exactly like the firmware framebuffer: the CPU draws.
 * This is the 5070 case, and it is the honest answer for any 50-series
 * card today. */
static int nvidia_init(void) {
  if (gpu_vendor() != GPU_VENDOR_NVIDIA) {
    return GPU2D_ENODEV;
  }
  kputs("[GPU2D] NVIDIA 2D engine: needs GSP firmware + a negotiated channel; "
        "falling back to the CPU over the firmware framebuffer\n");
  return GPU2D_ENODEV;
}

typedef struct {
  const char *name;
  int (*init)(void);
  const gpu2d_ops_t *ops;   /* non-NULL only for a working hardware backend */
} gpu2d_vendor_t;

static const gpu2d_vendor_t g_vendors[] = {
  {"intel", intel_init, 0},
  {"amd", amd_init, 0},
  {"nvidia", nvidia_init, 0},
};

void gpu2d_init(void) {
  UINT32 i;

  if (g_ops != 0) {
    return;
  }
  /* Install the CPU backend before probing anything. Vendor bring-up prints,
   * and kputs() reaches fbcon_puts(), which draws glyphs through
   * gpu2d_fill_span(); with g_ops still NULL that call re-enters gpu2d_lazy()
   * forever and the machine hangs while reporting "registers reachable".
   * The soft backend is also the answer when no vendor probe succeeds. */
  g_ops = &g_backend_soft;
  /* Intel becomes available after its boot-time blit selftest passes. */
  for (i = 0; i < sizeof(g_vendors) / sizeof(g_vendors[0]); i++) {
    int rc = g_vendors[i].init();

    if (rc == 0 && g_vendors[i].ops != 0) {
      g_ops = g_vendors[i].ops;
      break;
    }
  }
  kputs("[GPU2D] backend=");
  kputs(g_ops->name);
  kputs("\n");
}

const char *gpu2d_backend(void) {
  if (gpu2d_hardware()) {
    return "intel-bcs";
  }
  return (g_ops != 0) ? g_ops->name : "none";
}

int gpu2d_hardware(void) {
  return intel_gpu_blit_ready();
}

/* Lazy bring-up: the first span, row or blit of a boot builds the backend.
 * Say which one did it, so a "[GPU2D] backend" line in a stopped log can be
 * placed: from a draw (the desktop is already painting) or from kmain's
 * explicit call much later in the sequence. */
static void gpu2d_lazy(const char *what) {
  kputs("[GPU2D] lazy init on the first ");
  kputs(what);
  kputs("\n");
  gpu2d_init();
}

void gpu2d_fill_span(UINT32 *row, UINT32 count, UINT32 hw) {
  if (g_ops == 0) {
    gpu2d_lazy("span");
  }
  g_spans++;
  g_ops->fill_span(row, count, hw);
}

void gpu2d_copy_row(UINT32 *dst, const UINT32 *src, UINT32 count) {
  if (g_ops == 0) {
    gpu2d_lazy("row copy");
  }
  g_ops->copy_row(dst, src, count);
}

void gpu2d_blit(UINT32 *dst, UINT32 dstride, const UINT32 *src, UINT32 sstride,
                UINT32 w, UINT32 h) {
  if (g_ops == 0) {
    gpu2d_lazy("blit");
  }
  g_blits++;
  if (gpu2d_hardware() && intel_gpu_try_blit(dst, dstride, src, sstride, w, h)) {
    if (!__atomic_exchange_n(&g_intel_blit_logged, 1, __ATOMIC_RELAXED)) {
      kputs("[GPU2D] backend=intel-bcs (first blit complete)\n");
    }
    return;
  }
  g_ops->blit(dst, dstride, src, sstride, w, h);
}

UINT64 gpu2d_span_count(void) { return g_spans; }
UINT64 gpu2d_blit_count(void) { return g_blits; }
