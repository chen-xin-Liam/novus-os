/**
 * Host unit tests for the Novus reference PCI and IO APIC drivers.
 */

#include <stdio.h>
#include <string.h>
#include "pci.h"
#include "ioapic.h"

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

#define FAKE_ECAM 0x80000000ULL
#define FAKE_IOAPIC 0xFEC00000ULL
#define FAKE_LAPIC 0xFEE00000ULL

typedef struct {
  UINT8  bus, slot, func;
  UINT32 cfg[64];
  UINT32 bar_mask[6]; /* read-only low bits of each BAR */
} fake_pci_fn_t;

typedef struct {
  fake_pci_fn_t fns[4];
  UINT32        count;
  UINT32        cfg_addr;
  UINT32        ioregsel;
  UINT32        redir[REF_IOAPIC_MAX_ENTRIES * 2u];
  UINT32        version;
  UINT32        eoi_count;
} fake_hw_t;

static fake_hw_t g_hw;

static fake_pci_fn_t *find_fn(UINT8 b, UINT8 d, UINT8 f) {
  UINT32 i;
  for (i = 0; i < g_hw.count; ++i) {
    if (g_hw.fns[i].bus == b && g_hw.fns[i].slot == d &&
        g_hw.fns[i].func == f) {
      return &g_hw.fns[i];
    }
  }
  return NULL;
}

static UINT32 *find_cfg(UINT8 b, UINT8 d, UINT8 f) {
  fake_pci_fn_t *fn = find_fn(b, d, f);
  return fn ? fn->cfg : NULL;
}

static UINT32 *cfg_from_ecam(UINT64 addr) {
  UINT64  off = addr - FAKE_ECAM;
  UINT8   b   = (UINT8)((off >> 20) & 0xFFu);
  UINT8   d   = (UINT8)((off >> 15) & 0x1Fu);
  UINT8   f   = (UINT8)((off >> 12) & 0x07u);
  UINT8   reg = (UINT8)((off & 0xFFFu) / 4u);
  UINT32 *cfg = find_cfg(b, d, f);
  return cfg ? &cfg[reg] : NULL;
}

static UINT32 *cfg_from_port(void) {
  UINT32 addr = g_hw.cfg_addr;
  if ((addr & 0x80000000u) == 0u)
    return NULL;
  {
    UINT8   b   = (UINT8)((addr >> 16) & 0xFFu);
    UINT8   d   = (UINT8)((addr >> 11) & 0x1Fu);
    UINT8   f   = (UINT8)((addr >> 8) & 0x07u);
    UINT8   reg = (UINT8)((addr & 0xFCu) / 4u);
    UINT32 *cfg = find_cfg(b, d, f);
    return cfg ? &cfg[reg] : NULL;
  }
}

static UINT32 hw_mmio_read32(UINT64 addr, VOID *ctx) {
  UINT32 *p;
  (VOID) ctx;
  if (addr >= FAKE_ECAM && addr < FAKE_ECAM + 0x1000000ULL) {
    p = cfg_from_ecam(addr);
    return p ? *p : 0xFFFFFFFFu;
  }
  if (addr == FAKE_IOAPIC + REF_IOAPIC_WINDOW) {
    if (g_hw.ioregsel == REF_IOAPIC_REG_VER)
      return g_hw.version;
    if (g_hw.ioregsel < 0x10u)
      return 0u;
    return g_hw.redir[g_hw.ioregsel - 0x10u];
  }
  return 0xFFFFFFFFu;
}

static VOID hw_mmio_write32(UINT64 addr, UINT32 value, VOID *ctx) {
  UINT32 *p;
  (VOID) ctx;
  if (addr >= FAKE_ECAM && addr < FAKE_ECAM + 0x1000000ULL) {
    p = cfg_from_ecam(addr);
    if (p) {
      UINT64 off = addr - FAKE_ECAM;
      UINT8  reg = (UINT8)((off & 0xFFFu) / 4u);
      if (reg >= 4u && reg < 10u) {
        fake_pci_fn_t *fn = find_fn((UINT8)((off >> 20) & 0xFFu),
                                    (UINT8)((off >> 15) & 0x1Fu),
                                    (UINT8)((off >> 12) & 0x07u));
        if (fn)
          value = (value & fn->bar_mask[reg - 4u]) |
                  (fn->cfg[reg] & ~fn->bar_mask[reg - 4u]);
      }
      *p = value;
    }
    return;
  }
  if (addr == FAKE_IOAPIC + REF_IOAPIC_REGSEL) {
    g_hw.ioregsel = value & 0x3Fu;
    return;
  }
  if (addr == FAKE_IOAPIC + REF_IOAPIC_WINDOW) {
    if (g_hw.ioregsel == REF_IOAPIC_REG_VER) {
    }
    if (g_hw.ioregsel >= 0x10u) {
      g_hw.redir[g_hw.ioregsel - 0x10u] = value;
    }
    return;
  }
  if (addr == FAKE_LAPIC + REF_LAPIC_EOI)
    g_hw.eoi_count++;
}

static UINT32 hw_in32(UINT16 port, VOID *ctx) {
  UINT32 *p;
  (VOID) ctx;
  if (port == REF_PCI_CONFIG_DATA) {
    p = cfg_from_port();
    return p ? *p : 0xFFFFFFFFu;
  }
  return 0xFFFFFFFFu;
}

static VOID hw_out32(UINT16 port, UINT32 value, VOID *ctx) {
  UINT32 *p;
  (VOID) ctx;
  if (port == REF_PCI_CONFIG_ADDR) {
    g_hw.cfg_addr = value;
    return;
  }
  if (port == REF_PCI_CONFIG_DATA) {
    p = cfg_from_port();
    if (p) {
      UINT32 addr = g_hw.cfg_addr;
      UINT8  reg  = (UINT8)((addr & 0xFCu) / 4u);
      if (reg >= 4u && reg < 10u) {
        fake_pci_fn_t *fn = find_fn((UINT8)((addr >> 16) & 0xFFu),
                                    (UINT8)((addr >> 11) & 0x1Fu),
                                    (UINT8)((addr >> 8) & 0x07u));
        if (fn)
          value = (value & fn->bar_mask[reg - 4u]) |
                  (fn->cfg[reg] & ~fn->bar_mask[reg - 4u]);
      }
      *p = value;
    }
  }
}

static VOID hw_no_delay(UINT32 us, VOID *ctx) {
  (VOID) us;
  (VOID) ctx;
}

static ref_io_t make_io(void) {
  ref_io_t io     = {0};
  io.in32         = hw_in32;
  io.out32        = hw_out32;
  io.mmio_read32  = hw_mmio_read32;
  io.mmio_write32 = hw_mmio_write32;
  io.delay_us     = hw_no_delay;
  return io;
}

static VOID build_pci(void) {
  fake_pci_fn_t *host = &g_hw.fns[0];
  fake_pci_fn_t *nic  = &g_hw.fns[1];
  memset(&g_hw, 0, sizeof(g_hw));
  g_hw.count = 2u;

  host->bus    = 0u;
  host->slot   = 0u;
  host->func   = 0u;
  host->cfg[0] = 0x12378086u; /* vendor 8086, device 1237 */
  host->cfg[2] = 0x00000006u; /* class 0x06, subclass 0x00 */
  host->cfg[3] = 0x00000000u;

  nic->bus         = 0u;
  nic->slot        = 3u;
  nic->func        = 0u;
  nic->cfg[0]      = 0x100E8086u; /* 82540EM */
  nic->cfg[1]      = 0x00100000u; /* command = IO|MEM|BM */
  nic->cfg[2]      = 0x02000000u; /* Ethernet controller */
  nic->cfg[3]      = 0x00000110u; /* status = CAP_LIST */
  nic->cfg[4]      = 0xFEBC0000u; /* BAR0: 128 KiB MMIO */
  nic->cfg[5]      = 0x00000000u;
  nic->cfg[13]     = 0x00000040u; /* capability pointer at 0x34 */
  nic->cfg[15]     = 0x0000010Bu; /* IRQ line 11, pin 1 at 0x3C */
  nic->cfg[16]     = 0x00000005u; /* MSI cap at 0x40 */
  nic->bar_mask[0] = 0xFFFE0000u; /* 128 KiB MMIO BAR */
}

static int test_pci(void) {
  ref_io_t             io = make_io();
  ref_pci_bus_t        bus;
  const ref_pci_dev_t *nic;

  build_pci();
  CHECK(ref_pci_probe(&bus, &io, 0u) == REF_OK); /* legacy CF8/CFC */
  CHECK(bus.count == 2u);
  nic = ref_pci_find(&bus, 0x8086u, 0x100Eu);
  CHECK(nic != NULL);
  CHECK(nic->class_code == 0x02u && nic->subclass == 0x00u);
  CHECK(nic->bar[0] == 0xFEBC0000u);
  CHECK(nic->bar_size[0] == 0x20000u); /* write-ones probe size */
  CHECK(nic->irq_line == 11u && nic->irq_pin == 1u);
  CHECK(nic->has_msi);
  CHECK(ref_pci_find_class(&bus, 0x02u, 0x00u) == nic);

  CHECK(ref_pci_probe(&bus, &io, FAKE_ECAM) == REF_OK); /* MMIO ECAM */
  CHECK(bus.count == 2u);
  CHECK(ref_pci_find(&bus, 0x8086u, 0x100Eu)->bar_size[0] == 0x20000u);
  printf("bus.pci: PASS\n");
  return 0;
}

static int test_ioapic(void) {
  ref_io_t     io = make_io();
  ref_ioapic_t apic;

  memset(&g_hw, 0, sizeof(g_hw));
  g_hw.version = 23u; /* 24 redirection entries */
  CHECK(ref_ioapic_init(&apic, &io, FAKE_IOAPIC, 0u) == REF_OK);
  CHECK(apic.entries == 24u);
  CHECK(ref_ioapic_route_isa(&apic, 11u, 0x2Bu, 0u) == REF_OK);
  CHECK((g_hw.redir[11u * 2u] & 0xFFu) == 0x2Bu);
  CHECK((g_hw.redir[11u * 2u + 1u] & 0x0F000000u) == 0u);
  CHECK(ref_ioapic_set_irq(&apic, 16u, 0x30u, 2u, TRUE, TRUE) == REF_OK);
  CHECK((g_hw.redir[16u * 2u] & REF_IOAPIC_TRIGGER_LEVEL) != 0u);
  CHECK((g_hw.redir[16u * 2u] & REF_IOAPIC_POLARITY_LOW) != 0u);
  CHECK(g_hw.redir[16u * 2u + 1u] == 0x02000000u);
  CHECK(ref_ioapic_mask_irq(&apic, 16u) == REF_OK);
  CHECK((g_hw.redir[16u * 2u] & REF_IOAPIC_MASKED) != 0u);
  CHECK(ref_ioapic_set_irq(&apic, 99u, 0x30u, 0u, FALSE, FALSE) ==
        REF_ERR_INVAL);
  ref_lapic_eoi(&io, FAKE_LAPIC);
  CHECK(g_hw.eoi_count == 1u);
  printf("irq.ioapic: PASS\n");
  return 0;
}

int main(void) {
  if (test_pci() || test_ioapic())
    return 1;
  printf("bus-irq: all reference tests passed\n");
  return 0;
}
