/* Host-side regression for the physical-hardware additions to the xHCI
 * driver: DMA coherency handoffs, MSI/MSI-X configuration and the control
 * transfer retry budget.
 *
 * The test links the real drivers/usb/xhci/usb.c as its translation unit so the
 * functions under test are the ones that ship. Hardware-facing helpers are
 * replaced with RAM models; a byte-addressed fake PCI configuration space
 * and a fake MSI-X table let the code take the same branches it takes on
 * metal without needing a motherboard.
 *
 * Build/run: scripts/xhci-physical-selftest.sh
 */
#include "../drivers/usb/xhci/usb.c"

#include <stdio.h>
#include <string.h>

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static UINT32 checks;
static UINT32 failures;

/* ---- fake PCI configuration space (byte addressed) --------------------- */
static UINT8  g_cfg[256];
static UINT32 g_writes;

static UINT32 cfg_get(UINT32 off, UINT32 size) {
  UINT32 v = 0;

  for (UINT32 i = 0u; i < size; i++) {
    v |= ((UINT32)g_cfg[off + i]) << (8u * i);
  }
  return v;
}

static void cfg_set(UINT32 off, UINT32 size, UINT32 v) {
  for (UINT32 i = 0u; i < size; i++) {
    g_cfg[off + i] = (UINT8)(v >> (8u * i));
  }
  g_writes++;
}

UINT32 pci_read32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off) {
  (void)bus; (void)dev; (void)func;
  return cfg_get(off, 4u);
}
UINT16 pci_read16(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off) {
  (void)bus; (void)dev; (void)func;
  return (UINT16)cfg_get(off, 2u);
}
UINT8 pci_read8(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off) {
  (void)bus; (void)dev; (void)func;
  return g_cfg[off];
}
void pci_write32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off, UINT32 val) {
  (void)bus; (void)dev; (void)func;
  cfg_set(off, 4u, val);
}

/* ---- fake local APIC and MMIO mapper ----------------------------------- */
static UINT64 g_lapic;
static UINT32 g_msix[8];

UINT64 lapic_base(void) { return g_lapic; }
UINT32 lapic_read(UINT64 base, UINT32 off) {
  (void)base;
  return off == 0x20u ? (0xAu << 24) : 0u; /* BSP APIC ID 10 */
}
void *mm_map_phys(UINT64 phys, UINT64 len, UINT32 attr) {
  (void)phys; (void)len; (void)attr;
  return g_msix;
}

static UINT32 g_msi_reg_result;

int irq_msi_register(UINT32 *vector_out, irq_handler_t handler, void *ctx,
                     const char *name) {
  (void)handler; (void)ctx; (void)name;
  if (g_msi_reg_result == 0) {
    *vector_out = 0x51u;
  }
  return g_msi_reg_result;
}
int irq_msi_set_mask(UINT32 vector, irq_handler_t mask) {
  return vector == 0x51u && mask == xhci_irq_mask ? 0 : -1;
}
int irq_msi_unregister(UINT32 vector) { (void)vector; return 0; }

/* ---- tests ------------------------------------------------------------- */
static void reset_cfg(void) {
  memset(g_cfg, 0, sizeof(g_cfg));
  memset(g_msix, 0, sizeof(g_msix));
  g_writes = 0;
  g_msi_reg_result = 0;
}

static void test_msix(xhci_t *hc) {
  /* Status CAPS bit at 0x06, capability pointer 0x40. MSI-X at 0x40 with
   * one table entry in BAR0 at offset 0x100. */
  cfg_set(0x06u, 2u, 1u << 4);
  cfg_set(0x34u, 4u, 0x40u);
  cfg_set(0x40u, 4u, 0x11u);       /* id MSI-X, next 0 */
  cfg_set(0x42u, 2u, 0x0000u);     /* message control */
  cfg_set(0x44u, 4u, 0x00000100u); /* BIR 0, offset 0x100 */
  hc->pci_bar[0] = 0xE0000000ULL;
  hc->msi_mode = 0u;

  CHECK(xhci_msi_program(hc) == 0);
  CHECK(hc->msi_mode == 2u);
  CHECK(hc->msi_vector == 0x51u);
  /* Message address 0xFEE00000 | APIC 10 << 12, data = vector. */
  CHECK(g_msix[0] == 0xFEE0A000u);
  CHECK(g_msix[1] == 0u);
  CHECK(g_msix[2] == 0x51u);
  CHECK(g_msix[3] == 0u);
  CHECK((cfg_get(0x42u, 2u) & (1u << 15)) != 0u); /* MSI-X enable */
  CHECK((cfg_get(0x04u, 4u) & (1u << 10)) != 0u); /* INTx disable */
  CHECK(g_writes >= 3u);
}

static void test_msi(xhci_t *hc) {
  reset_cfg();
  cfg_set(0x06u, 2u, 1u << 4);
  cfg_set(0x34u, 4u, 0x50u);
  cfg_set(0x50u, 4u, 0x05u);       /* id MSI, next 0 */
  cfg_set(0x52u, 2u, 1u << 7);     /* 64-bit address capable */
  hc->msi_mode = 0u;

  CHECK(xhci_msi_program(hc) == 0);
  CHECK(hc->msi_mode == 1u);
  CHECK(cfg_get(0x54u, 4u) == 0xFEE0A000u);
  CHECK(cfg_get(0x58u, 4u) == 0u);
  CHECK(cfg_get(0x5Cu, 4u) == 0x51u);
  CHECK((cfg_get(0x52u, 2u) & 1u) != 0u);
  CHECK((cfg_get(0x04u, 4u) & (1u << 10)) != 0u);
}

static void test_fallback(xhci_t *hc) {
  reset_cfg();
  hc->msi_mode = 0u;
  /* No capability list: INTx/polling is the only route. */
  CHECK(xhci_msi_program(hc) == -1);
  CHECK(hc->msi_mode == 0u);

  /* MSI-X whose BAR was never assigned must not be used. */
  reset_cfg();
  cfg_set(0x06u, 2u, 1u << 4);
  cfg_set(0x34u, 4u, 0x40u);
  cfg_set(0x40u, 4u, 0x11u);
  cfg_set(0x44u, 4u, 0x00000100u);
  hc->pci_bar[0] = 0u;
  hc->msi_mode = 0u;
  CHECK(xhci_msi_program(hc) == -1);
  CHECK(hc->msi_mode == 0u);

  /* Exhausted vector pool also falls back cleanly. */
  reset_cfg();
  cfg_set(0x06u, 2u, 1u << 4);
  cfg_set(0x34u, 4u, 0x50u);
  cfg_set(0x50u, 4u, 0x05u);
  cfg_set(0x52u, 2u, 1u << 7);
  g_msi_reg_result = -1;
  hc->msi_mode = 0u;
  CHECK(xhci_msi_program(hc) == -1);
  CHECK(hc->msi_mode == 0u);
}

static void test_dma_and_policy(void) {
  UINT8 buf[256];
  UINT32 before = usb_dma_flush_count();

  /* Every ownership handoff must actually flush. One 16-byte TRB is one
   * cache line; a 200-byte buffer spans four lines but is one handoff. */
  dma_flush_range(buf, 16u);
  CHECK(usb_dma_flush_count() == before + 1u);
  dma_flush_range(buf, 200u);
  CHECK(usb_dma_flush_count() == before + 2u);
  dma_flush_range(NULL, 16u);
  CHECK(usb_dma_flush_count() == before + 2u);

  /* Physical devices need more than the old single retry. */
  CHECK(USB_CTRL_RETRIES >= 3u);
  CHECK(USB_CTRL_RETRY_SETTLE_MS >= 1u);
}

int main(void) {
  static xhci_t hc;

  memset(&hc, 0, sizeof(hc));
  hc.pci_bus = 0u;
  hc.pci_dev = 0x14u;
  hc.pci_func = 0u;
  g_lapic = 0xFEE00000ULL;

  test_msix(&hc);
  test_msi(&hc);
  test_fallback(&hc);
  test_dma_and_policy();

  printf("xhci-physical: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
