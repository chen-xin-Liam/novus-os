/**
 * Novus OS - Intel integrated graphics bring-up. See gpu_intel.h.
 *
 * The controller is already displaying the UEFI GOP framebuffer when the
 * kernel starts. This driver therefore claims the device rather than
 * re-timing the panel: memory decoding and bus mastering are enabled, both
 * PCI windows are mapped into kernel virtual space, and the generation is
 * identified from the device id. Nothing writes to the display pipeline or
 * the render ring until a command stream exists, so a claim failure can
 * never leave the machine with a black screen.
 */

#include "kernel.h"
#include "novus/drm.h"
#include "gpu_intel.h"
#include "pci.h"
#include "mm.h"
#include "vidmem.h"
#include "cpu.h"

/* BDW PRM Vol. 5 and i915 gen8 GGTT / GFX_FLSH_CNTL_GEN6. */
#define INTEL_GGC                  0x50u     /* PCI GGC / SNB_GMCH_CTRL */
#define INTEL_GGC_GGMS_SHIFT       6u
#define INTEL_GGC_GGMS_MASK        3u
#define INTEL_GFX_FLSH_CNTL_GEN6   0x101008u /* GGTT TLB invalidate */
#define INTEL_GFX_FLSH_CNTL_EN     1u
#define INTEL_APERTURE_MAP_BYTES   (64u * 1024u * 1024u)
#define INTEL_GGTT_PRESENT         (1ULL << 0)
#define INTEL_GGTT_RW              (1ULL << 1)
#define INTEL_GGTT_ADDR            0x0000007FFFFFF000ULL /* low 39-bit DMA */
#define INTEL_GGTT_WINDOW          ((MM_PAGE_SIZE / sizeof(UINT64)) * MM_PAGE_SIZE)
#define INTEL_VIDMEM_OWNER         0u        /* kernel-owned surfaces */

/* Broadwell legacy BCS ring, i915_reg.h and Intel PRM Vol. 2c. */
#define INTEL_BLT_RING_BASE        0x22000u
#define INTEL_BCS_TAIL             (INTEL_BLT_RING_BASE + 0x30u) /* RING_TAIL */
#define INTEL_BCS_HEAD             (INTEL_BLT_RING_BASE + 0x34u) /* RING_HEAD */
#define INTEL_BCS_START            (INTEL_BLT_RING_BASE + 0x38u) /* RING_START */
#define INTEL_BCS_CTL              (INTEL_BLT_RING_BASE + 0x3cu) /* RING_CTL */
#define INTEL_BCS_HWS_PGA          (INTEL_BLT_RING_BASE + 0x80u) /* RING_HWS_PGA */
#define INTEL_BCS_MI_MODE          (INTEL_BLT_RING_BASE + 0x9cu) /* RING_MI_MODE */
#define INTEL_BCS_MODE             (INTEL_BLT_RING_BASE + 0x29cu) /* RING_MODE_GEN7 */
#define INTEL_GFX_RUN_LIST_ENABLE  (1u << 15)
#define INTEL_GFX_PPGTT_ENABLE     (1u << 9)
#define INTEL_BCS_IDLE             (1u << 9) /* MODE_IDLE in RING_MI_MODE */
#define INTEL_BCS_STOP             (1u << 8) /* STOP_RING in RING_MI_MODE */
#define INTEL_RING_RB_SIZE         0x001ff000u /* RING_NR_PAGES */
#define INTEL_RING_VALID           1u
#define INTEL_RING_HEAD_ADDR       0x001ffffcu
#define INTEL_RING_BYTES           4096u
#define INTEL_RING_SCRATCH         0x800u /* software area of private HWS page */
#define INTEL_RING_TIMEOUT_US      10000u
#define INTEL_RING_POLL_LIMIT      100000u
#define INTEL_FORCEWAKE_MT         0xa188u
#define INTEL_FORCEWAKE_ACK_HSW    0x130044u
#define INTEL_GEN6_GT_THREAD_STATUS_REG 0x13805cu /* WaRsForcewakeWaitTC0 */
#define INTEL_GT_THREAD_CORE_MASK  7u
#define INTEL_FORCEWAKE_KERNEL     1u

/* Broadwell PRM MI_STORE_DATA_IMM, called MI_STORE_DWORD_IMM_GEN4 by i915. */
#define INTEL_MI_NOOP              0u
#define INTEL_MI_STORE_DWORD_IMM   ((0x20u << 23) | (1u << 22) | 2u)

/* Broadwell PRM XY_SRC_COPY_BLT / MI_FLUSH_DW; 64-bit operand addresses. */
#define INTEL_XY_SRC_COPY_BLT      ((2u << 29) | (0x53u << 22) | 8u)
#define INTEL_BLT_WRITE_RGBA       (3u << 20)
#define INTEL_BLT_DEPTH_32         (3u << 24)
#define INTEL_BLT_ROP_SRC_COPY     (0xccu << 16)
#define INTEL_MI_FLUSH_DW          ((0x26u << 23) | 2u)
#define INTEL_MI_FLUSH_DW_STOREDW  (1u << 14)
#define INTEL_MI_FLUSH_DW_USE_GTT  (1u << 2)
#define INTEL_BLT_SIDE             64u
#define INTEL_BLT_PITCH            (INTEL_BLT_SIDE * sizeof(UINT32))
#define INTEL_BLT_BYTES            (INTEL_BLT_SIDE * INTEL_BLT_PITCH)

typedef struct {
  UINT16    id;
  UINT32    gen;
  const char *name;
} intel_id_t;

/* Common i5/UHD/Iris parts. An unknown Intel id still gets a family name
 * and generation 0: the resources are usable even when the name is not. */
static const intel_id_t g_ids[] = {
  /* Sandy Bridge (Gen6). The L430 was sold with i3-2370M / i5-2520M too, whose
   * HD 3000 is 0x0102 / 0x0116 / 0x0126. Unknown ids left g_gen at 0, which
   * reads as a failed probe; nothing here enables a command stream, because
   * both the ring and the GGTT require Gen8/Gen9. */
  {0x0102u, INTEL_GEN6,  "Intel HD Graphics 3000 (Sandy Bridge)"},
  {0x0116u, INTEL_GEN6,  "Intel HD Graphics 3000 (Sandy Bridge)"},
  {0x0126u, INTEL_GEN6,  "Intel HD Graphics 3000 (Sandy Bridge)"},
  /* Ivy Bridge (Gen7). 0x0166 is the mobile GT2 part, the HD 4000 in a 2012
   * ThinkPad L430; without it the generation stayed 0 and the log said
   * "gen=0", which reads like a broken probe rather than "recognised, and the
   * render ring is intentionally not driven on this generation". Both the
   * ring and the GGTT paths require Gen8/Gen9, so listing the part here only
   * fixes the name and the reported generation. */
  {0x0162u, INTEL_GEN7,  "Intel HD Graphics 4000 (Ivy Bridge)"},
  {0x0166u, INTEL_GEN7,  "Intel HD Graphics 4000 (Ivy Bridge)"},
  {0x016Au, INTEL_GEN7,  "Intel HD Graphics (Ivy Bridge GT1)"},
  /* Haswell is Gen7.5; the table has always called it GEN7. 0x0412 is the
   * desktop GT2 part, so it is a 4600, not the Ivy Bridge 4000 the old label
   * claimed - two different chips were sharing one name. */
  {0x0412u, INTEL_GEN7,  "Intel HD Graphics 4600 (Haswell)"},
  {0x041Eu, INTEL_GEN7,  "Intel HD Graphics 4600 (Haswell)"},
  {0x1612u, INTEL_GEN8,  "Intel HD Graphics 5600"},
  {0x161Eu, INTEL_GEN8,  "Intel HD Graphics 6200"},
  {0x1622u, INTEL_GEN8,  "Intel Iris Pro Graphics 6200"},
  {0x1902u, INTEL_GEN9,  "Intel HD Graphics 530"},
  {0x1912u, INTEL_GEN9,  "Intel HD Graphics 530"},
  {0x1932u, INTEL_GEN9,  "Intel HD Graphics 530"},
  {0x1942u, INTEL_GEN9,  "Intel HD Graphics 510"},
  {0x5912u, INTEL_GEN9,  "Intel HD Graphics 630"},
  {0x5917u, INTEL_GEN9,  "Intel UHD Graphics 620"},
  {0x5926u, INTEL_GEN9,  "Intel HD Graphics 630"},
  {0x3E92u, INTEL_GEN9,  "Intel UHD Graphics 630"},
  {0x3E9Bu, INTEL_GEN9,  "Intel UHD Graphics 630"},
  {0x9B41u, INTEL_GEN9,  "Intel UHD Graphics 630"},
  {0x9BC5u, INTEL_GEN9,  "Intel UHD Graphics 630"},
  {0x8A56u, INTEL_GEN11, "Intel UHD Graphics (Ice Lake)"},
  {0x8A5Au, INTEL_GEN11, "Intel Iris Plus Graphics (Ice Lake)"},
  {0x8A71u, INTEL_GEN11, "Intel Iris Plus Graphics G7"},
  {0x9A49u, INTEL_GEN12, "Intel Iris Xe Graphics"},
  {0x9A60u, INTEL_GEN12, "Intel UHD Graphics (Tiger Lake)"},
  {0x4680u, INTEL_GEN12, "Intel UHD Graphics (Alder Lake)"},
  {0x46A6u, INTEL_GEN12, "Intel UHD Graphics 770"},
  {0x46D0u, INTEL_GEN12, "Intel UHD Graphics 770"},
  {0xA780u, INTEL_GEN12, "Intel Iris Xe Graphics (Raptor Lake)"},
  {0xA7A0u, INTEL_GEN12, "Intel UHD Graphics 710"},
  {0x7D40u, INTEL_GEN13, "Intel Iris Xe Graphics (Meteor Lake)"},
  {0x7D55u, INTEL_GEN13, "Intel Arc Graphics (Meteor Lake)"},
  {0x7D67u, INTEL_GEN14, "Intel Graphics (Arrow Lake)"},
};

static int        g_ready;
static UINT32     g_gen;
static UINT16     g_device;
static const char *g_name = "Intel 显示控制器";
static UINT64     g_mmio_va;
static UINT64     g_aperture_va;
static UINT64     g_stolen_phys;
static UINT64     g_stolen_bytes;
static volatile UINT64 *g_ggtt_page;
static UINT64     g_ggtt_base;
static int        g_ggtt_result = -1;
static int        g_ggtt_attempted;
static volatile UINT32 *g_ring;
static UINT32     g_ring_tail;
static int        g_ring_ready;
static int        g_ring_attempted;
static int        g_ring_busy;
static int        g_blit_attempted;
static int        g_blit_ready;
static int        g_blit_busy;

static const intel_id_t *lookup(UINT16 id) {
  UINT32 i;

  for (i = 0; i < sizeof(g_ids) / sizeof(g_ids[0]); i++) {
    if (g_ids[i].id == id) {
      return &g_ids[i];
    }
  }
  return 0;
}

/* GGC lives in PCI configuration space at 0x52; bits 0..2 are the stolen
 * memory size code, and BDSM at 0x5C holds its base. Reading 0x108040
 * through the BAR0 mapping is wrong on Gen8+: that offset belongs to the
 * separate GGTT MMIO window and is often outside the 16 KiB BAR0. On a real
 * i5 that read faults while starting the kernel, so use config space only. */
static void read_stolen(const pci_dev_t *dev) {
  UINT8 gcc;
  UINT32 mb;

  if (dev == 0) {
    return;
  }
  gcc = pci_read8(dev->bus, dev->dev, dev->func, 0x52u);
  switch (gcc & 7u) {
  case 1u: mb = 32u;  break;
  case 2u: mb = 64u;  break;
  case 3u: mb = 128u; break;
  case 4u: mb = 256u; break;
  case 5u: mb = 512u; break;
  default: mb = 0u;   break;
  }
  if (mb != 0u) {
    g_stolen_bytes = (UINT64)mb * 1024u * 1024u;
    g_stolen_phys  = gpu_stolen_phys();
  }
}

void intel_gpu_init(void) {
  UINT64 mmio_phys;
  UINT64 mmio_bytes;
  UINT64 aper_phys;
  UINT64 aper_bytes;
  const intel_id_t *id;
  pci_dev_t dev;
  int found;
  UINT32 probe;

  if (g_ready || gpu_vendor() != GPU_VENDOR_INTEL) {
    return;
  }
  g_device = gpu_device();
  id = lookup(g_device);
  if (id != 0) {
    g_gen  = id->gen;
    g_name = id->name;
  }

  /* Claim the device. gpu_init() may have found it through the framebuffer
   * BAR instead of by id, so look it up by the id it reported. */
  found = (pci_find(GPU_VENDOR_INTEL, g_device, &dev) == 0);
  if (found) {
    pci_enable_device(&dev);
  }

  mmio_phys  = gpu_mmio_phys();
  mmio_bytes = gpu_mmio_bytes();
  if (mmio_bytes < 4096u) {
    mmio_bytes = 4096u;
  }
  if (mmio_phys != 0u) {
    g_mmio_va = (UINT64)(UINTN)mm_map_phys(mmio_phys, mmio_bytes, MM_MAP_UC);
  }

  /* A BAR that reads back all ones is unassigned or not decoded. Never
   * announce a driver on such a window: a later command submission would
   * write into whatever happens to live at that address. */
  if (g_mmio_va != 0u) {
    probe = *(volatile UINT32 *)(UINTN)g_mmio_va;
    if (probe != 0xFFFFFFFFu) {
      g_ready = 1;
    }
  }

  aper_phys  = gpu_aperture_phys();
  aper_bytes = gpu_aperture_bytes();
  if (g_ready && aper_phys != 0u && aper_bytes >= 4096u) {
    /* Only the first 64 MiB is mapped: that is more than enough for a GTT
     * plus a few frame buffers, and keeps the devmap window bounded. */
    if (aper_bytes > INTEL_APERTURE_MAP_BYTES) {
      aper_bytes = INTEL_APERTURE_MAP_BYTES;
    }
    g_aperture_va = (UINT64)(UINTN)mm_map_phys(aper_phys, aper_bytes,
                                               MM_MAP_WC);
  }
  read_stolen(found ? &dev : 0);

  kputs("[INTEL-GPU] ");
  kputs(g_name);
  kputs(" device=0x");
  kputs_hex(g_device);
  kputs(" gen=");
  kputs_hex(g_gen);
  kputs(" ready=");
  kputs_hex((UINT64)g_ready);
  kputs("\n");
  if (g_ready) {
    kputs("[INTEL-GPU] MMIO=0x");
    kputs_hex(g_mmio_va);
    kputs(" aperture=0x");
    kputs_hex(g_aperture_va);
    kputs(" stolen=0x");
    kputs_hex(g_stolen_phys);
    kputs(" bytes=");
    kputs_hex(g_stolen_bytes);
    kputs("\n");
  }
  kputs("[INTEL-GPU] scanout remains on the GOP framebuffer; the 3D engine "
        "renders into scanout memory\n");
}

int intel_gpu_ready(void) { return g_ready; }
UINT32 intel_gpu_generation(void) { return g_gen; }
UINT16 intel_gpu_device_id(void) { return g_device; }
const char *intel_gpu_name(void) { return g_name; }
UINT64 intel_gpu_mmio(void) { return g_mmio_va; }
UINT64 intel_gpu_aperture(void) { return g_aperture_va; }
UINT64 intel_gpu_stolen_phys(void) { return g_stolen_phys; }
UINT64 intel_gpu_stolen_bytes(void) { return g_stolen_bytes; }

static volatile UINT32 *intel_reg(UINT32 offset) {
  return (volatile UINT32 *)(UINTN)(g_mmio_va + offset);
}

static int ggtt_range(UINT64 vaddr, UINT64 len) {
  return g_ggtt_page != 0 && vaddr >= g_ggtt_base && len != 0u &&
         ((vaddr | len) & (MM_PAGE_SIZE - 1u)) == 0u &&
         len <= INTEL_GGTT_WINDOW &&
         vaddr - g_ggtt_base <= INTEL_GGTT_WINDOW - len;
}

static void ggtt_invalidate(volatile UINT64 *last) {
  volatile UINT32 *flush = intel_reg(INTEL_GFX_FLSH_CNTL_GEN6);

  (void)*last;                 /* post the PTE writes before invalidation */
  *flush = INTEL_GFX_FLSH_CNTL_EN;
  (void)*flush;
}

int gpu_ggtt_map(UINT64 vaddr, UINT64 phys, UINT64 len) {
  volatile UINT64 *ptes;
  UINT64 i, count;

  if (!ggtt_range(vaddr, len) || phys == 0u || (phys & ~INTEL_GGTT_ADDR) != 0u ||
      len - MM_PAGE_SIZE > INTEL_GGTT_ADDR - phys) {
    return -1;
  }
  ptes = g_ggtt_page + (vaddr - g_ggtt_base) / MM_PAGE_SIZE;
  count = len / MM_PAGE_SIZE;
  for (i = 0; i < count; i++) {
    if (ptes[i] != 0u) {
      return -1;
    }
  }
  for (i = 0; i < count; i++) {
    ptes[i] = (phys + i * MM_PAGE_SIZE) | INTEL_GGTT_PRESENT | INTEL_GGTT_RW;
  }
  ggtt_invalidate(&ptes[count - 1u]);
  for (i = 0; i < count; i++) {
    if ((ptes[i] & (INTEL_GGTT_ADDR | INTEL_GGTT_PRESENT)) !=
        ((phys + i * MM_PAGE_SIZE) | INTEL_GGTT_PRESENT)) {
      (void)gpu_ggtt_unmap(vaddr, len);
      return -1;
    }
  }
  return 0;
}

int gpu_ggtt_unmap(UINT64 vaddr, UINT64 len) {
  volatile UINT64 *ptes;
  UINT64 i, count;

  if (!ggtt_range(vaddr, len)) {
    return -1;
  }
  ptes = g_ggtt_page + (vaddr - g_ggtt_base) / MM_PAGE_SIZE;
  count = len / MM_PAGE_SIZE;
  for (i = 0; i < count; i++) {
    ptes[i] = 0u;
  }
  ggtt_invalidate(&ptes[count - 1u]);
  for (i = 0; i < count; i++) {
    if ((ptes[i] & INTEL_GGTT_PRESENT) != 0u) {
      return -1;
    }
  }
  return 0;
}

static int ggtt_reserve(void) {
  pci_dev_t dev;
  UINT16 ggc;
  UINT32 ggms;
  UINT64 bar_bytes = gpu_mmio_bytes();
  UINT64 gtt_offset = bar_bytes / 2u; /* GTTADR in upper half of GTTMMADR */
  UINT64 limit = gpu_aperture_bytes();
  volatile UINT64 *table;

  if (!g_ready || (g_gen != INTEL_GEN8 && g_gen != INTEL_GEN9) ||
      g_aperture_va == 0u || gtt_offset < INTEL_GFX_FLSH_CNTL_GEN6 + 4u ||
      pci_find(GPU_VENDOR_INTEL, g_device, &dev) != 0 ||
      dev.bar64[0] != gpu_mmio_phys()) {
    return -1;
  }
  ggc = pci_read16(dev.bus, dev.dev, dev.func, INTEL_GGC);
  ggms = (ggc >> INTEL_GGC_GGMS_SHIFT) & INTEL_GGC_GGMS_MASK;
  if (ggc == 0xFFFFu || ggms == 0u || (1ULL << (20u + ggms)) > gtt_offset) {
    return -1;
  }
  if (limit > INTEL_APERTURE_MAP_BYTES) {
    limit = INTEL_APERTURE_MAP_BYTES;
  }
  /* Nonzero GGMS supplies at least 1 GiB of GPU VA, so the CPU aperture
   * cap above also bounds our search inside the actual GGTT. */
  table = (volatile UINT64 *)(UINTN)(g_mmio_va + gtt_offset);
  limit &= ~(INTEL_GGTT_WINDOW - 1u);
  while (limit > INTEL_GGTT_WINDOW) {
    UINT64 i;
    volatile UINT64 *page;

    limit -= INTEL_GGTT_WINDOW;
    page = table + limit / MM_PAGE_SIZE;
    for (i = 0; i < MM_PAGE_SIZE / sizeof(UINT64) && page[i] == 0u; i++) {
    }
    if (i == MM_PAGE_SIZE / sizeof(UINT64)) {
      g_ggtt_page = page;
      g_ggtt_base = limit;
      return 0;
    }
  }
  return -1;
}

int gpu_ggtt_init(void) {
  vidmem_handle_t scratch;
  const vidmem_obj_t *obj;
  int mapped, cleared;

  if (gpu_vendor() != GPU_VENDOR_INTEL || g_ggtt_attempted) {
    return g_ggtt_result;
  }
  g_ggtt_attempted = 1;
  if (ggtt_reserve() != 0) {
    kputs("[GPU] GGTT skipped: no supported empty window\n");
    return -1;
  }
  scratch = vidmem_alloc(INTEL_VIDMEM_OWNER, MM_PAGE_SIZE, 0);
  obj = vidmem_get(scratch);
  if (obj == 0) {
    g_ggtt_page = 0;
    kputs("[GPU] GGTT selftest failed: scratch allocation\n");
    return -1;
  }
  /* Map checks the read-back address and Present, unmap checks Present=0. */
  mapped = gpu_ggtt_map(g_ggtt_base, obj->phys, MM_PAGE_SIZE);
  cleared = gpu_ggtt_unmap(g_ggtt_base, MM_PAGE_SIZE);
  if (cleared == 0) {
    (void)vidmem_release(scratch, INTEL_VIDMEM_OWNER);
  }
  if (mapped != 0 || cleared != 0) {
    /* If the PTE could not be cleared, keep its backing pinned. */
    g_ggtt_page = 0;
    kputs("[GPU] GGTT selftest failed: PTE readback\n");
    return -1;
  }
  g_ggtt_result = 0;
  kputs("[GPU] GGTT selftest ok base=");
  kputs_hex(g_ggtt_base);
  kputs("\n");
  return 0;
}

static int gpu_wait32(volatile UINT32 *reg, UINT32 mask, UINT32 value,
                      UINT32 timeout_us) {
  UINT64 start = cpu_uptime_us();
  UINT32 polls;

  for (polls = 0; polls < INTEL_RING_POLL_LIMIT; polls++) {
    if ((*reg & mask) == value) {
      return 0;
    }
    if (cpu_uptime_us() - start >= timeout_us) {
      break;
    }
    __asm__ volatile("pause");
  }
  return -1;
}

static void bcs_release_wake(void) {
  *intel_reg(INTEL_FORCEWAKE_MT) = INTEL_FORCEWAKE_KERNEL << 16;
  (void)*intel_reg(INTEL_FORCEWAKE_ACK_HSW);
}

static int bcs_acquire_wake(void) {
  volatile UINT32 *ack = intel_reg(INTEL_FORCEWAKE_ACK_HSW);

  if (gpu_wait32(ack, INTEL_FORCEWAKE_KERNEL, 0, 1000u) != 0) {
    return -1;
  }
  *intel_reg(INTEL_FORCEWAKE_MT) =
      (INTEL_FORCEWAKE_KERNEL << 16) | INTEL_FORCEWAKE_KERNEL;
  if (gpu_wait32(ack, INTEL_FORCEWAKE_KERNEL, INTEL_FORCEWAKE_KERNEL, 1000u) != 0 ||
      gpu_wait32(intel_reg(INTEL_GEN6_GT_THREAD_STATUS_REG),
                 INTEL_GT_THREAD_CORE_MASK, 0, 500u) != 0) {
    bcs_release_wake();
    return -1;
  }
  return 0;
}

/* vidmem_alloc zeros through its WB alias. Evict those cache lines before
 * switching CPU access to the WC aperture for the lifetime of the mapping. */
static int gpu_bind_buffer(UINT64 va, UINT32 bytes) {
  UINT32 ebx, edx, line, offset;
  vidmem_handle_t handle;
  const vidmem_obj_t *obj;
  const UINT8 *wb;

  cpuid(1, 0, 0, &ebx, 0, &edx);
  line = ((ebx >> 8) & 0xffu) * 8u;
  if ((edx & (1u << 19)) == 0u || line == 0u) {
    return -1;
  }
  handle = vidmem_alloc(INTEL_VIDMEM_OWNER, bytes, VIDMEM_FLAG_WC);
  obj = vidmem_get(handle);
  if (obj == 0) {
    return -1;
  }
  wb = phys_to_virt(obj->phys);
  for (offset = 0; offset < bytes; offset += line) {
    __asm__ volatile("clflush (%0)" : : "r"(wb + offset) : "memory");
  }
  __asm__ volatile("mfence" ::: "memory");
  if (gpu_ggtt_map(va, obj->phys, bytes) != 0) {
    if (gpu_ggtt_unmap(va, bytes) == 0) {
      (void)vidmem_release(handle, INTEL_VIDMEM_OWNER);
    }
    return -1;
  }
  /* Pin for the boot lifetime, including after a GPU timeout. */
  return 0;
}

int gpu_ring_submit(UINT32 *cmds, UINT32 n_dwords) {
  UINT32 tail, bytes, i;
  int rc = -1;

  if (cmds == 0 || n_dwords == 0u ||
      n_dwords > INTEL_RING_BYTES / (2u * sizeof(UINT32)) ||
      __atomic_exchange_n(&g_ring_busy, 1, __ATOMIC_ACQUIRE) != 0) {
    return -1;
  }
  if (!g_ring_ready) {
    goto out;
  }
  if (bcs_acquire_wake() != 0) {
    g_ring_ready = 0;
    kputs("[GPU] ring timeout waiting for forcewake\n");
    goto out;
  }
  tail = g_ring_tail;
  bytes = ((n_dwords + 1u) & ~1u) * sizeof(UINT32);
  if (bytes > INTEL_RING_BYTES - tail) {
    /* Keep a command packet intact across wrap. The previous synchronous
     * submit consumed everything, and padding plus the new packet fit. */
    for (; tail < INTEL_RING_BYTES; tail += sizeof(UINT32)) {
      g_ring[tail / sizeof(UINT32)] = INTEL_MI_NOOP;
    }
    tail = 0u;
  }
  for (i = 0; i < n_dwords; i++) {
    g_ring[tail / sizeof(UINT32) + i] = cmds[i];
  }
  if ((n_dwords & 1u) != 0u) {
    g_ring[tail / sizeof(UINT32) + n_dwords] = INTEL_MI_NOOP;
  }
  g_ring_tail = (tail + bytes) & (INTEL_RING_BYTES - 1u);
  __asm__ volatile("sfence" ::: "memory");
  *intel_reg(INTEL_BCS_TAIL) = g_ring_tail;
  rc = gpu_wait32(intel_reg(INTEL_BCS_HEAD), INTEL_RING_HEAD_ADDR,
                  g_ring_tail, INTEL_RING_TIMEOUT_US);
  if (rc != 0) {
    UINT32 head = *intel_reg(INTEL_BCS_HEAD);

    /* Stop submitting and leave mapped buffers pinned in case BCS still
     * owns them. Resetting a firmware-owned GT would affect scanout. */
    g_ring_ready = 0;
    bcs_release_wake();
    kputs("[GPU] ring timeout head=");
    kputs_hex(head);
    kputs(" tail=");
    kputs_hex(g_ring_tail);
    kputs("\n");
    goto out;
  }
  bcs_release_wake();
out:
  __atomic_store_n(&g_ring_busy, 0, __ATOMIC_RELEASE);
  return rc;
}

int gpu_ring_init(void) {
  UINT32 base, ctl, mode;

  if (gpu_vendor() != GPU_VENDOR_INTEL || g_ring_attempted) {
    return g_ring_ready ? 0 : -1;
  }
  g_ring_attempted = 1;
  if (g_gen != INTEL_GEN8 || g_ggtt_result != 0) {
    kputs("[GPU] ring skipped: Broadwell legacy GGTT required\n");
    return -1;
  }
  if (bcs_acquire_wake() != 0) {
    kputs("[GPU] ring timeout waiting for initial forcewake\n");
    return -1;
  }
  mode = *intel_reg(INTEL_BCS_MI_MODE);
  if ((mode & (INTEL_BCS_IDLE | INTEL_BCS_STOP)) != INTEL_BCS_IDLE ||
      (*intel_reg(INTEL_BCS_MODE) & (INTEL_GFX_RUN_LIST_ENABLE |
                                    INTEL_GFX_PPGTT_ENABLE)) != 0u ||
      (*intel_reg(INTEL_BCS_CTL) & INTEL_RING_VALID) != 0u) {
    bcs_release_wake();
    kputs("[GPU] ring skipped: firmware BCS is active or not in legacy mode\n");
    return -1;
  }
  base = (UINT32)g_ggtt_base;
  if (gpu_bind_buffer(base, INTEL_RING_BYTES + MM_PAGE_SIZE) != 0) {
    bcs_release_wake();
    kputs("[GPU] ring skipped: ring/status allocation\n");
    return -1;
  }
  g_ring = (volatile UINT32 *)(UINTN)(g_aperture_va + base);
  *intel_reg(INTEL_BCS_HWS_PGA) = base + INTEL_RING_BYTES;
  (void)*intel_reg(INTEL_BCS_HWS_PGA);
  *intel_reg(INTEL_BCS_TAIL) = 0;
  *intel_reg(INTEL_BCS_START) = base;
  *intel_reg(INTEL_BCS_HEAD) = 0;
  (void)*intel_reg(INTEL_BCS_HEAD);
  ctl = ((INTEL_RING_BYTES - MM_PAGE_SIZE) & INTEL_RING_RB_SIZE) |
        INTEL_RING_VALID;
  *intel_reg(INTEL_BCS_CTL) = ctl;
  g_ring_ready = (*intel_reg(INTEL_BCS_CTL) &
                 (INTEL_RING_RB_SIZE | INTEL_RING_VALID)) == ctl &&
                 *intel_reg(INTEL_BCS_START) == base &&
                 (*intel_reg(INTEL_BCS_HEAD) & INTEL_RING_HEAD_ADDR) == 0u;
  bcs_release_wake();
  if (!g_ring_ready) {
    kputs("[GPU] ring skipped: register readback\n");
    return -1;
  }
#if CONFIG_NOVUS_GPU_RING_SELFTEST
  {
    const UINT32 magic = 0x4e4f5655u;
    UINT32 scratch = base + INTEL_RING_BYTES + INTEL_RING_SCRATCH;
    UINT32 cmds[] = {INTEL_MI_NOOP, INTEL_MI_STORE_DWORD_IMM, scratch, 0u, magic};
    volatile UINT32 *cpu_scratch = (volatile UINT32 *)(UINTN)(g_aperture_va + scratch);

    if (gpu_ring_submit(cmds, sizeof(cmds) / sizeof(cmds[0])) != 0) {
      return -1;
    }
    if (gpu_wait32(cpu_scratch, ~0u, magic, INTEL_RING_TIMEOUT_US) != 0) {
      g_ring_ready = 0;
      kputs("[GPU] ring timeout waiting for scratch magic\n");
      return -1;
    }
    kputs("[GPU] ring selftest ok magic=");
    kputs_hex(magic);
    kputs("\n");
  }
#endif
  return 0;
}

static UINT32 blit_src_va(void) {
  return (UINT32)(g_ggtt_base + INTEL_RING_BYTES + MM_PAGE_SIZE);
}

static volatile UINT32 *gpu_aperture_ptr(UINT32 va) {
  return (volatile UINT32 *)(UINTN)(g_aperture_va + va);
}

static int blit_submit(UINT32 w, UINT32 h) {
  const UINT32 magic = 0x424c4954u;
  UINT32 scratch = (UINT32)(g_ggtt_base + INTEL_RING_BYTES + INTEL_RING_SCRATCH);
  volatile UINT32 *done = gpu_aperture_ptr(scratch);
  UINT32 src = blit_src_va();
  UINT32 cmds[] = {
    INTEL_XY_SRC_COPY_BLT | INTEL_BLT_WRITE_RGBA,
    INTEL_BLT_DEPTH_32 | INTEL_BLT_ROP_SRC_COPY | INTEL_BLT_PITCH,
    0u, (h << 16) | w,                    /* destination bounds */
    src + INTEL_BLT_BYTES, 0u,             /* destination GGTT address */
    0u, INTEL_BLT_PITCH,                   /* source origin and pitch */
    src, 0u,                              /* source GGTT address */
    INTEL_MI_FLUSH_DW | INTEL_MI_FLUSH_DW_STOREDW,
    scratch | INTEL_MI_FLUSH_DW_USE_GTT, 0u, magic
  };

  *done = 0;
  /* HEAD can reach TAIL before the writes are visible to the CPU. Wait
   * separately for the flush's post-sync write before reading the surface. */
  if (gpu_ring_submit(cmds, sizeof(cmds) / sizeof(cmds[0])) != 0) {
    return -1;
  }
  return gpu_wait32(done, ~0u, magic, INTEL_RING_TIMEOUT_US);
}

static UINT32 blit_test_pixel(UINT32 i) {
  return (((i % INTEL_BLT_SIDE) / 8u) ^ ((i / INTEL_BLT_SIDE) / 8u)) & 1u
      ? 0xff2475b5u : 0xffe9923cu;
}

void intel_gpu_blit_init(void) {
  static const UINT32 samples[] = {0u, 9u, 32u * 64u + 33u, 4095u};
  volatile UINT32 *src, *dst;
  UINT32 i;

  if (gpu_vendor() != GPU_VENDOR_INTEL || g_blit_attempted) {
    return;
  }
  g_blit_attempted = 1;
  if (!g_ring_ready) {
    kputs("[GPU] 2d blit skipped: BCS ring unavailable\n");
    return;
  }
  if (gpu_bind_buffer(blit_src_va(), 2u * INTEL_BLT_BYTES) != 0) {
    kputs("[GPU] 2d blit skipped: surface allocation\n");
    return;
  }
  src = gpu_aperture_ptr(blit_src_va());
  dst = gpu_aperture_ptr(blit_src_va() + INTEL_BLT_BYTES);
  for (i = 0; i < INTEL_BLT_SIDE * INTEL_BLT_SIDE; i++) {
    src[i] = blit_test_pixel(i);
    dst[i] = 0;
  }
  if (blit_submit(INTEL_BLT_SIDE, INTEL_BLT_SIDE) != 0) {
    kputs("[GPU] 2d blit skipped: submission or completion failed\n");
    return;
  }
  for (i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
    if (dst[samples[i]] != blit_test_pixel(samples[i])) {
      kputs("[GPU] 2d blit skipped: pixel readback mismatch\n");
      return;
    }
  }
  __atomic_store_n(&g_blit_ready, 1, __ATOMIC_RELEASE);
  kputs("[GPU] 2d blit selftest ok 64x64\n");
}

int intel_gpu_blit_ready(void) {
  return __atomic_load_n(&g_blit_ready, __ATOMIC_ACQUIRE);
}

int intel_gpu_try_blit(UINT32 *dst, UINT32 dstride, const UINT32 *src,
                       UINT32 sstride, UINT32 w, UINT32 h) {
  UINTN src_addr = (UINTN)src;
  UINTN dst_addr = (UINTN)dst;
  volatile UINT32 *gpu_src, *gpu_dst;
  UINT32 x, y, last;
  UINT32 first_pixel, last_pixel;
  const char *failure = 0;
  int copied = 0;

  if (!intel_gpu_blit_ready() || w == 0u || h == 0u ||
      w > INTEL_BLT_SIDE || h > INTEL_BLT_SIDE || w > sstride || w > dstride) {
    return 0;
  }
  /* The original row-at-a-time copy defines the behavior for rectangles
   * whose aggregate address ranges overlap. Staging would change it. */
  if (dst_addr >= src_addr ?
      dst_addr - src_addr < ((UINT64)(h - 1u) * sstride + w) * sizeof(UINT32) :
      src_addr - dst_addr < ((UINT64)(h - 1u) * dstride + w) * sizeof(UINT32)) {
    return 0;
  }
  if (__atomic_exchange_n(&g_blit_busy, 1, __ATOMIC_ACQUIRE) != 0) {
    return 0;
  }
  if (!intel_gpu_blit_ready()) {
    goto out;
  }
  gpu_src = gpu_aperture_ptr(blit_src_va());
  gpu_dst = gpu_aperture_ptr(blit_src_va() + INTEL_BLT_BYTES);
  last = (h - 1u) * INTEL_BLT_SIDE + w - 1u;
  first_pixel = src[0];
  last_pixel = src[(UINTN)(h - 1u) * sstride + w - 1u];
  for (y = 0; y < h; y++) {
    for (x = 0; x < w; x++) {
      gpu_src[y * INTEL_BLT_SIDE + x] = src[(UINTN)y * sstride + x];
    }
  }
  /* Poison the sampled destinations so stale pixels cannot pass readback. */
  gpu_dst[0] = ~first_pixel;
  gpu_dst[last] = ~last_pixel;
  if (blit_submit(w, h) != 0) {
    failure = "submission or completion failed";
  } else if (gpu_dst[0] != first_pixel || gpu_dst[last] != last_pixel) {
    failure = "pixel readback mismatch";
  } else {
    for (y = 0; y < h; y++) {
      for (x = 0; x < w; x++) {
        dst[(UINTN)y * dstride + x] = gpu_dst[y * INTEL_BLT_SIDE + x];
      }
    }
    copied = 1;
  }
  if (failure != 0) {
    __atomic_store_n(&g_blit_ready, 0, __ATOMIC_RELEASE);
    kputs("[GPU] 2d blit disabled: ");
    kputs(failure);
    kputs("; using software\n");
  }
out:
  __atomic_store_n(&g_blit_busy, 0, __ATOMIC_RELEASE);
  return copied;
}
