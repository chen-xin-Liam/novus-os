/**
 * Novus OS - NE2000 and RTL8168/8111/8169 driver regression (host build).
 *
 * Both drivers are compiled as shipped and talk to small hardware models:
 * the NE2000 model implements the 8390 register pages, reset/PROM sequence,
 * remote-DMA read/write ports and ring/CURR/BNRY bookkeeping; the RTL8168
 * model implements the MMIO register file, PHYAR indirect PHY reads, the
 * 16-entry descriptor rings and TX/RX ownership handshakes. The tests drive
 * probe, poll, send, truncation, error and ring-wrap paths through the real
 * netdev_t callbacks.
 *
 * Build/run: scripts/eth-driver-selftest.sh
 */
#include "../drivers/net/net_ne2k.c"
#include "../drivers/net/net_rtl8168.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static UINT32 checks;
static UINT32 failures;

#define CHECK(condition) do { \
  checks++; \
  if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
    failures++; \
  } \
} while (0)

/* ---- shared stubs ------------------------------------------------------- */

static netdev_t g_reg[4];
static int      g_reg_n;

void net_register(netdev_t *d) {
  if (g_reg_n < 4) {
    g_reg[g_reg_n++] = *d;
  }
}
int net_count(void) { return g_reg_n; }

UINT8 net_id_family(UINT16 vendor, UINT16 device) {
  if (vendor == 0x10ECu && device == 0x8029u) return NET_FAMILY_NE2K;
  if (vendor == 0x10ECu && device == 0x8168u) return NET_FAMILY_RTL8168;
  return NET_FAMILY_NONE;
}
const char *net_id_name(UINT16 vendor, UINT16 device) {
  if (vendor == 0x10ECu && device == 0x8029u) return "Test NE2000";
  if (vendor == 0x10ECu && device == 0x8168u) return "Test RTL8168";
  return 0;
}
const char *net_vendor_name(UINT16 vendor) { (void)vendor; return "Test Vendor"; }
void net_strcpy(char *dst, UINT32 cap, const char *s) {
  UINT32 i = 0;
  if (dst == 0 || cap == 0u) return;
  while (s != 0 && s[i] != '\0' && i + 1u < cap) {
    dst[i] = s[i];
    i++;
  }
  dst[i] = '\0';
}
void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

static pci_dev_t g_scan_dev;
static int       g_scan_n;
static UINT32    g_cfg_bar0;
static UINT32    g_cfg_cmd;

int pci_scan(pci_dev_t *out, int max) {
  if (out == 0 || max <= 0 || g_scan_n == 0) return 0;
  out[0] = g_scan_dev;
  return 1;
}
UINT32 pci_read32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off) {
  (void)bus; (void)dev; (void)func;
  if (off == 0x10u) return g_cfg_bar0;
  if (off == 0x04u) return g_cfg_cmd;
  return 0u;
}
void pci_write32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off, UINT32 val) {
  (void)bus; (void)dev; (void)func;
  if (off == 0x04u) g_cfg_cmd = val;
}
void pci_enable_device(const pci_dev_t *d) {
  (void)d;
  g_cfg_cmd |= 0x6u;
}

static UINT8  g_arena[512u * 1024u] __attribute__((aligned(4096)));
static UINT32 g_arena_used;
void *pmm_alloc_contig(UINT32 count) {
  UINT32 bytes = count * 4096u;

  if (g_arena_used + bytes > sizeof(g_arena)) return NULL;
  {
    void *p = g_arena + g_arena_used;
    memset(p, 0xCC, bytes);
    g_arena_used += bytes;
    return p;
  }
}
void *phys_to_virt(UINT64 phys) { return (void *)(UINTN)phys; }

static void pci_setup(UINT16 vendor, UINT16 device, UINT32 bar0) {
  memset(&g_scan_dev, 0, sizeof(g_scan_dev));
  g_scan_dev.vendor = vendor;
  g_scan_dev.device = device;
  g_scan_dev.class_code = 0x02u;
  g_scan_dev.bar[0] = bar0;
  g_scan_dev.bar64[0] = bar0;
  g_scan_n = 1;
  g_cfg_bar0 = bar0;
  g_cfg_cmd = 0u;
  g_reg_n = 0;
}

/* ---- NE2000 hardware model --------------------------------------------- */

#define NE_TEST_BASE 0x3000u
#define NE_TEST_MAC0  0x52u
#define NE_TEST_MAC1  0x54u
#define NE_TEST_MAC2  0x00u
#define NE_TEST_MAC3  0x11u
#define NE_TEST_MAC4  0x22u
#define NE_TEST_MAC5  0x33u

typedef struct {
  UINT8  cmd;
  UINT8  isr;
  UINT8  imr;
  UINT8  pstart;
  UINT8  pstop;
  UINT8  bnry;
  UINT8  tpsr;
  UINT16 tcnt;
  UINT16 rsar;
  UINT16 rcnt;
  UINT8  dcr;
  UINT8  rxcr;
  UINT8  tcr;
  UINT8  tsr;
  UINT8  curr;
  UINT8  par[6];
  UINT8  mar[8];
  UINT8  mem[0x10000];
  UINT8  ring_started;
  UINT8  reset_stuck;
  UINT8  reset_no_ack;
  UINT8  tx_hold;
  UINT8  pending_tx;
  UINT8  fail_next_tx;
  UINT8  txbuf[1600];
  UINT16 txlen;
  UINT8  dma_mode;
  UINT16 dma_addr;
  UINT16 dma_rem;
  /* captured transmit frames */
  UINT8  cap[32][1600];
  UINT32 caplen[32];
  UINT32 cap_n;
  UINT32 reset_count;
} fake_ne_t;

static fake_ne_t nef;

static void fake_ne_prom_dup(const UINT8 *mac) {
  UINT8 raw[16];
  UINT32 i;

  memset(raw, 0, sizeof(raw));
  memcpy(raw, mac, 6);
  raw[14] = 0x57u;
  raw[15] = 0x57u;
  for (i = 0; i < 16u; i++) {
    nef.mem[2u * i] = raw[i];
    nef.mem[2u * i + 1u] = raw[i];
  }
  for (i = 32u; i < 64u; i++) {
    nef.mem[i] = 0u;
  }
}

static void fake_ne_reset_state(const UINT8 *mac) {
  static const UINT8 m[6] = {NE_TEST_MAC0, NE_TEST_MAC1, NE_TEST_MAC2,
                             NE_TEST_MAC3, NE_TEST_MAC4, NE_TEST_MAC5};
  memset(&nef, 0, sizeof(nef));
  fake_ne_prom_dup(mac != NULL ? mac : m);
}

static void fake_ne_reset_from_port(void) {
  nef.reset_count++;
  nef.cmd = 0u;
  nef.dma_mode = 0u;
  nef.ring_started = 0u;
  nef.tsr = 0u;
  nef.pending_tx = 0u;
  if (!nef.reset_no_ack) {
    nef.isr = 0x80u; /* ENISR_RESET */
  }
}

static void fake_ne_complete_tx(void) {
  if (!nef.pending_tx) return;
  nef.pending_tx = 0u;
  if (nef.fail_next_tx) {
    nef.fail_next_tx = 0u;
    nef.tsr = 0x08u; /* ABT */
    nef.isr |= 0x0Au; /* TX | TXERR */
    return;
  }
  nef.tsr = 0x01u; /* PTX */
  nef.isr |= 0x02u; /* TX */
  if (nef.cap_n < 32u && nef.txlen <= sizeof(nef.txbuf)) {
    memcpy(nef.cap[nef.cap_n], nef.txbuf, nef.txlen);
    nef.caplen[nef.cap_n] = nef.txlen;
    nef.cap_n++;
  }
}

static void fake_ne_start_dma(UINT8 cmd) {
  nef.dma_addr = nef.rsar;
  nef.dma_rem = nef.rcnt;
  if ((cmd & 0x08u) != 0u) {
    nef.dma_mode = 1u; /* remote read */
  } else if ((cmd & 0x10u) != 0u) {
    nef.dma_mode = 2u; /* remote write */
  } else {
    nef.dma_mode = 0u;
  }
  if (nef.dma_mode != 0u && nef.dma_rem == 0u) {
    nef.dma_mode = 0u;
    nef.isr |= 0x40u; /* RDC */
  }
}

static void fake_ne_dma_done(UINT32 n) {
  if (nef.dma_rem > n) {
    nef.dma_rem = (UINT16)(nef.dma_rem - n);
  } else {
    nef.dma_rem = 0u;
  }
  if (nef.dma_rem == 0u) {
    nef.dma_mode = 0u;
    nef.isr |= 0x40u;
  }
}

static UINT8 fake_ne_data_in8(void) {
  UINT8 ret = 0xFFu;

  if (nef.dma_mode == 1u) {
    if ((nef.dcr & 0x01u) != 0u) {
      UINT16 w = (UINT16)((UINT16)nef.mem[nef.dma_addr] |
                          ((UINT16)nef.mem[(UINT16)(nef.dma_addr + 1u)] << 8));
      ret = (UINT8)(w & 0xFFu);
      nef.dma_addr = (UINT16)(nef.dma_addr + 2u);
      fake_ne_dma_done(2u);
    } else {
      ret = nef.mem[nef.dma_addr];
      nef.dma_addr = (UINT16)(nef.dma_addr + 1u);
      fake_ne_dma_done(1u);
    }
  }
  return ret;
}

static UINT16 fake_ne_data_in16(void) {
  UINT16 ret = 0xFFFFu;

  if (nef.dma_mode == 1u) {
    if ((nef.dcr & 0x01u) != 0u) {
      ret = (UINT16)((UINT16)nef.mem[nef.dma_addr] |
                     ((UINT16)nef.mem[(UINT16)(nef.dma_addr + 1u)] << 8));
      nef.dma_addr = (UINT16)(nef.dma_addr + 2u);
      fake_ne_dma_done(2u);
    } else {
      ret = (UINT16)((UINT16)nef.mem[nef.dma_addr] |
                     ((UINT16)nef.mem[(UINT16)(nef.dma_addr + 1u)] << 8));
      nef.dma_addr = (UINT16)(nef.dma_addr + 2u);
      fake_ne_dma_done(2u);
    }
  }
  return ret;
}

static void fake_ne_data_out16(UINT16 w) {
  if (nef.dma_mode == 2u) {
    if ((nef.dcr & 0x01u) != 0u) {
      nef.mem[nef.dma_addr] = (UINT8)(w & 0xFFu);
      nef.mem[(UINT16)(nef.dma_addr + 1u)] = (UINT8)(w >> 8);
      nef.dma_addr = (UINT16)(nef.dma_addr + 2u);
      fake_ne_dma_done(2u);
    } else {
      nef.mem[nef.dma_addr] = (UINT8)(w & 0xFFu);
      nef.dma_addr = (UINT16)(nef.dma_addr + 1u);
      fake_ne_dma_done(1u);
    }
  }
}

UINT8 net_ne2k_test_in8(UINT16 port) {
  UINT16 off;

  if (port < NE_TEST_BASE || port >= NE_TEST_BASE + 0x20u) return 0xFFu;
  off = (UINT16)(port - NE_TEST_BASE);
  if (off == 0x1Fu) {
    fake_ne_reset_from_port();
    return 0u;
  }
  if (off == 0x00u) return nef.cmd;
  if (off >= 0x10u && off < 0x18u) return fake_ne_data_in8();
  if (off >= 0x10u) return 0xFFu;
  {
    UINT8 page = (UINT8)(nef.cmd >> 6);
    if (page == 0u) {
      if (off == 0x03u) return nef.bnry;
      if (off == 0x04u) return nef.tsr;
      if (off == 0x07u) return nef.isr;
      if (off == 0x0Cu) return 0u;
      return 0u;
    }
    if (page == 1u) {
      if (off >= 0x01u && off <= 0x06u) return nef.par[off - 1u];
      if (off == 0x07u) return nef.curr;
      if (off >= 0x08u && off <= 0x0Fu) return nef.mar[off - 0x08u];
    }
  }
  return 0u;
}

void net_ne2k_test_out8(UINT16 port, UINT8 value) {
  UINT16 off;

  if (port < NE_TEST_BASE || port >= NE_TEST_BASE + 0x20u) return;
  off = (UINT16)(port - NE_TEST_BASE);
  if (off == 0x1Fu) return;
  if (off == 0x00u) {
    UINT8 page;
    nef.cmd = value;
    if ((value & 0x01u) != 0u) {
      nef.ring_started = 0u;
    } else {
      nef.isr &= (UINT8)~0x80u;
    }
    if ((value & 0x02u) != 0u &&
        (value & (0x04u | 0x08u | 0x10u)) == 0u && !nef.ring_started) {
      nef.curr = (UINT8)(nef.pstart + 1u);
      nef.ring_started = 1u;
    }
    if ((value & 0x04u) != 0u) {
      nef.txlen = nef.tcnt;
      if (nef.txlen <= sizeof(nef.txbuf)) {
        memcpy(nef.txbuf, nef.mem + ((UINT32)nef.tpsr << 8), nef.txlen);
        nef.pending_tx = 1u;
        if (!nef.tx_hold) {
          fake_ne_complete_tx();
        }
      }
      nef.cmd &= (UINT8)~0x04u;
    } else if ((value & 0x18u) != 0u) {
      fake_ne_start_dma(value);
    }
    /* page may have been changed by the same write; nothing else to do */
    page = (UINT8)(nef.cmd >> 6);
    (void)page;
    return;
  }
  if (off >= 0x10u) {
    if (off == 0x10u || off == 0x11u) {
      /* byte writes are not used by the driver */
    }
    return;
  }
  {
    UINT8 page = (UINT8)(nef.cmd >> 6);
    if (page == 0u) {
      switch (off) {
      case 0x01u: nef.pstart = value; break;
      case 0x02u: nef.pstop = value; break;
      case 0x03u: nef.bnry = value; break;
      case 0x04u: nef.tpsr = value; break;
      case 0x05u: nef.tcnt = (UINT16)((nef.tcnt & 0xFF00u) | value); break;
      case 0x06u: nef.tcnt = (UINT16)((nef.tcnt & 0x00FFu) | ((UINT16)value << 8)); break;
      case 0x07u: nef.isr &= (UINT8)~(value & 0x7Fu); break;
      case 0x08u: nef.rsar = (UINT16)((nef.rsar & 0xFF00u) | value); break;
      case 0x09u: nef.rsar = (UINT16)((nef.rsar & 0x00FFu) | ((UINT16)value << 8)); break;
      case 0x0Au: nef.rcnt = (UINT16)((nef.rcnt & 0xFF00u) | value); break;
      case 0x0Bu: nef.rcnt = (UINT16)((nef.rcnt & 0x00FFu) | ((UINT16)value << 8)); break;
      case 0x0Cu: nef.rxcr = value; break;
      case 0x0Du: nef.tcr = value; break;
      case 0x0Eu: nef.dcr = value; break;
      case 0x0Fu: nef.imr = value; break;
      default: break;
      }
    } else if (page == 1u) {
      if (off >= 0x01u && off <= 0x06u) nef.par[off - 1u] = value;
      else if (off == 0x07u) nef.curr = value;
      else if (off >= 0x08u && off <= 0x0Fu) nef.mar[off - 0x08u] = value;
    }
  }
}

UINT16 net_ne2k_test_in16(UINT16 port) {
  UINT16 off;

  if (port < NE_TEST_BASE || port >= NE_TEST_BASE + 0x20u) return 0xFFFFu;
  off = (UINT16)(port - NE_TEST_BASE);
  if (off == 0x10u) return fake_ne_data_in16();
  return 0xFFu;
}

void net_ne2k_test_out16(UINT16 port, UINT16 value) {
  UINT16 off;

  if (port < NE_TEST_BASE || port >= NE_TEST_BASE + 0x20u) return;
  off = (UINT16)(port - NE_TEST_BASE);
  if (off == 0x10u) fake_ne_data_out16(value);
}

/* Write a packet the card would have received into its SRAM and advance
 * CURR. Only single-page payloads are used here so the copy stays linear. */
static void fake_ne_inject_raw(UINT8 status, UINT8 next_page, UINT32 count,
                               const UINT8 *frame, UINT32 len) {
  UINT32 at = (UINT32)nef.curr << 8;

  nef.mem[at + 0u] = status;
  nef.mem[at + 1u] = next_page;
  nef.mem[at + 2u] = (UINT8)(count & 0xFFu);
  nef.mem[at + 3u] = (UINT8)((count >> 8) & 0xFFu);
  if (frame != NULL && len > 0u) {
    memcpy(nef.mem + at + 4u, frame, len);
  }
  nef.curr = next_page;
  nef.isr |= 0x01u;
}

static UINT8 fake_ne_next_page_for(UINT32 frame_len) {
  UINT32 total = frame_len + 4u;
  UINT32 pages = (total + 255u) / 256u;
  UINT32 p = (UINT32)nef.curr + pages;

  if (p >= nef.pstop) {
    p = nef.pstart + (p - nef.pstop);
  }
  return (UINT8)p;
}

static void fake_ne_inject(const UINT8 *frame, UINT32 len) {
  UINT8 next = fake_ne_next_page_for(len);

  fake_ne_inject_raw(0x01u, next, len + 4u, frame, len);
}

/* ---- RTL8168 hardware model -------------------------------------------- */

#define RTL_TEST_BASE 0xFE000000ULL

typedef struct {
  UINT8  regs[0x100];
  UINT16 phy[32];
  UINT8  mac[6];
  UINT64 tx_ring;
  UINT64 rx_ring;
  UINT32 tx_next;
  UINT32 rx_inject_next;
  UINT8  reset_countdown;
  UINT8  reset_stuck;
  UINT8  phy_stuck;
  UINT8  tx_hold;
  UINT8  cap[64][1600];
  UINT32 caplen[64];
  UINT32 cap_n;
  UINT32 tx_seen;
  UINT32 reset_count;
} fake_rtl_t;

static fake_rtl_t rtl;

static UINT32 fake_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}
static UINT16 fake_le16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}
static void fake_put16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)(v >> 8);
}
static void fake_put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static void fake_rtl_process_tx(void) {
  UINT32 guard;

  if (rtl.tx_ring == 0u) return;
  for (guard = 0; guard < RTL_TX_COUNT; guard++) {
    volatile rtl_desc_t *desc =
        &((volatile rtl_desc_t *)(UINTN)rtl.tx_ring)[rtl.tx_next];
    UINT32 opts = desc->opts1;
    UINT32 len;

    if ((opts & RTL_DESC_OWN) == 0u) break;
    len = opts & 0x3FFFu;
    if (rtl.cap_n < 64u && len <= sizeof(rtl.cap[0])) {
      memcpy(rtl.cap[rtl.cap_n], (const void *)(UINTN)desc->addr, len);
      rtl.caplen[rtl.cap_n] = len;
      rtl.cap_n++;
    }
    rtl.tx_seen++;
    __sync_synchronize();
    desc->opts1 = opts & ~RTL_DESC_OWN;
    rtl.tx_next = (rtl.tx_next + 1u) % RTL_TX_COUNT;
  }
}

static void fake_rtl_reset_model(const UINT8 *mac) {
  static const UINT8 m[6] = {0x52u, 0x54u, 0x00u, 0xA1u, 0xB2u, 0xC3u};
  memset(&rtl, 0, sizeof(rtl));
  memcpy(rtl.mac, mac != NULL ? mac : m, 6);
  memcpy(rtl.regs, rtl.mac, 6);
  /* PHY reg 1 (BMSR): link up + autoneg complete, plus capability bits. */
  rtl.phy[1] = 0x782Du;
  rtl.phy[0] = 0x1140u;
}

UINT8 net_rtl8168_test_read8(UINT64 base, UINT32 off) {
  if (base != RTL_TEST_BASE || off >= 0x100u) return 0xFFu;
  if (off == RTL_CMD) {
    UINT8 v = rtl.regs[RTL_CMD];
    if (rtl.reset_stuck) return (UINT8)(v | RTL_CMD_RST);
    if (rtl.reset_countdown != 0u) {
      rtl.reset_countdown = 0u;
      return (UINT8)(v | RTL_CMD_RST);
    }
    return (UINT8)(v & ~RTL_CMD_RST);
  }
  return rtl.regs[off];
}

void net_rtl8168_test_write8(UINT64 base, UINT32 off, UINT8 v) {
  if (base != RTL_TEST_BASE || off >= 0x100u) return;
  if (off == RTL_CMD) {
    if ((v & RTL_CMD_RST) != 0u) {
      rtl.reset_count++;
      rtl.reset_countdown = 1u;
      rtl.regs[RTL_CMD] = (UINT8)(v & ~RTL_CMD_RST);
    } else {
      rtl.regs[RTL_CMD] = v;
    }
    return;
  }
  if (off == RTL_TPPOLL) {
    if ((v & RTL_TPPOLL_NPQ) != 0u && !rtl.tx_hold) {
      fake_rtl_process_tx();
    }
    return;
  }
  rtl.regs[off] = v;
}

UINT16 net_rtl8168_test_read16(UINT64 base, UINT32 off) {
  if (base != RTL_TEST_BASE || off + 1u >= 0x100u) return 0xFFFFu;
  return fake_le16(rtl.regs + off);
}

void net_rtl8168_test_write16(UINT64 base, UINT32 off, UINT16 v) {
  if (base != RTL_TEST_BASE || off + 1u >= 0x100u) return;
  if (off == RTL_ISR) {
    UINT16 cur = fake_le16(rtl.regs + off);
    fake_put16(rtl.regs + off, (UINT16)(cur & (UINT16)~v));
    return;
  }
  fake_put16(rtl.regs + off, v);
}

UINT32 net_rtl8168_test_read32(UINT64 base, UINT32 off) {
  if (base != RTL_TEST_BASE || off + 3u >= 0x100u) return 0xFFFFFFFFu;
  return fake_le32(rtl.regs + off);
}

void net_rtl8168_test_write32(UINT64 base, UINT32 off, UINT32 v) {
  if (base != RTL_TEST_BASE || off + 3u >= 0x100u) return;
  if (off == RTL_PHYAR) {
    if ((v & 0x80000000u) != 0u) {
      UINT32 reg = (v >> 16) & 0x1Fu;
      UINT32 data = (UINT32)rtl.phy[reg] & 0xFFFFu;

      if (rtl.phy_stuck) {
        fake_put32(rtl.regs + off, v);
      } else {
        fake_put32(rtl.regs + off, (v & 0x7FFF0000u) | data);
      }
    } else {
      fake_put32(rtl.regs + off, v);
    }
    return;
  }
  fake_put32(rtl.regs + off, v);
  if (off == RTL_TNPDS) {
    rtl.tx_ring = (UINT64)fake_le32(rtl.regs + RTL_TNPDS) |
                  ((UINT64)fake_le32(rtl.regs + RTL_TNPDS + 4u) << 32);
  } else if (off == RTL_TNPDS + 4u) {
    rtl.tx_ring = (UINT64)fake_le32(rtl.regs + RTL_TNPDS) |
                  ((UINT64)fake_le32(rtl.regs + RTL_TNPDS + 4u) << 32);
  } else if (off == RTL_RDSAR || off == RTL_RDSAR + 4u) {
    rtl.rx_ring = (UINT64)fake_le32(rtl.regs + RTL_RDSAR) |
                  ((UINT64)fake_le32(rtl.regs + RTL_RDSAR + 4u) << 32);
  }
}

static void fake_rtl_inject(const UINT8 *frame, UINT32 len) {
  volatile rtl_desc_t *desc =
      &((volatile rtl_desc_t *)(UINTN)rtl.rx_ring)[rtl.rx_inject_next];
  UINT8 *dst = (UINT8 *)(UINTN)desc->addr;
  UINT32 eor = desc->opts1 & RTL_DESC_EOR;
  UINT32 i;

  memcpy(dst, frame, len);
  for (i = 0; i < 4u; i++) {
    dst[len + i] = (UINT8)(0xA5u ^ i);
  }
  __sync_synchronize();
  desc->opts2 = 0u;
  __sync_synchronize();
  desc->opts1 = eor | RTL_DESC_FS | RTL_DESC_LS | (len + 4u);
  rtl.rx_inject_next = (rtl.rx_inject_next + 1u) % RTL_RX_COUNT;
}

/* ---- tests -------------------------------------------------------------- */

static int setup_ne(void) {
  static const UINT8 mac[6] = {NE_TEST_MAC0, NE_TEST_MAC1, NE_TEST_MAC2,
                               NE_TEST_MAC3, NE_TEST_MAC4, NE_TEST_MAC5};

  fake_ne_reset_state(mac);
  pci_setup(0x10ECu, 0x8029u, NE_TEST_BASE | 1u);
  return net_ne2k_probe();
}

static int setup_rtl(void) {
  fake_rtl_reset_model(NULL);
  pci_setup(0x10ECu, 0x8168u, (UINT32)RTL_TEST_BASE);
  g_arena_used = 0u;
  return net_rtl8168_probe();
}

static void fill_pattern(UINT8 *p, UINT32 n, UINT8 seed) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    p[i] = (UINT8)(seed + i * 7u + (i >> 3));
  }
}

static void test_ne_probe_and_config(void) {
  netdev_t *d;
  UINT8 mac[6] = {NE_TEST_MAC0, NE_TEST_MAC1, NE_TEST_MAC2,
                  NE_TEST_MAC3, NE_TEST_MAC4, NE_TEST_MAC5};
  UINT32 i;

  CHECK(setup_ne() == 0);
  CHECK(g_reg_n == 1);
  d = &g_reg[0];
  CHECK(strcmp(d->name, "eth0") == 0);
  CHECK(strcmp(d->model, "Test NE2000") == 0);
  CHECK(d->link == NET_LINK_ETHER);
  CHECK(d->state == NET_STATE_UP);
  CHECK(d->mtu == 1500u);
  CHECK(d->speed_mbps == 10u);
  CHECK(memcmp(d->mac, mac, 6) == 0);
  CHECK(d->send != NULL && d->poll != NULL);
  CHECK(nef.reset_count >= 1u);
  CHECK(memcmp(nef.par, mac, 6) == 0);
  for (i = 0; i < 8u; i++) CHECK(nef.mar[i] == 0xFFu);
  CHECK(nef.pstart == NE_RX_START);
  CHECK(nef.pstop == NE_RX_STOP);
  CHECK(nef.bnry == NE_RX_START);
  CHECK(nef.curr == NE_RX_START + 1u);
  CHECK(nef.tpsr == NE_TX_PAGE);
  CHECK(nef.dcr == 0x49u);
  CHECK(nef.imr == 0u);
  CHECK(nef.rxcr == 0x0Eu);
  CHECK(nef.tcr == 0x00u);
  CHECK((nef.cmd & 0x63u) == 0x22u);
  CHECK((g_cfg_cmd & 0x7u) == 0x7u);

  /* Probe guards */
  pci_setup(0x10ECu, 0x8139u, NE_TEST_BASE | 1u);
  CHECK(net_ne2k_probe() == -1);
  pci_setup(0x10ECu, 0x8029u, NE_TEST_BASE); /* memory BAR, not I/O */
  CHECK(net_ne2k_probe() == -1);
  fake_ne_reset_state(mac);
  nef.reset_no_ack = 1u;
  pci_setup(0x10ECu, 0x8029u, NE_TEST_BASE | 1u);
  CHECK(net_ne2k_probe() == -1);
  {
    UINT8 badmac[6] = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    fake_ne_reset_state(badmac);
    pci_setup(0x10ECu, 0x8029u, NE_TEST_BASE | 1u);
    CHECK(net_ne2k_probe() == -1);
  }
}

static void test_ne_rx(void) {
  netdev_t *d;
  UINT8 frame[1600];
  UINT8 out[1600];
  UINT32 len;
  UINT32 i;
  UINT32 wraps = 0;
  UINT8 last_curr;

  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  len = 0xDEADu;
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);

  /* one small frame */
  fill_pattern(frame, 60u, 1u);
  fake_ne_inject(frame, 60u);
  len = 0u;
  CHECK(d->poll(d, out, sizeof(out), &len) == 1);
  CHECK(len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);
  CHECK(nef.bnry == 0x47u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);

  /* two frames in order */
  {
    UINT8 frame2[80];
    fill_pattern(frame, 64u, 2u);
    fake_ne_inject(frame, 64u);
    fill_pattern(frame2, 70u, 3u);
    fake_ne_inject(frame2, 70u);
    CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 64u);
    CHECK(memcmp(out, frame, 64u) == 0);
    CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 70u);
    CHECK(memcmp(out, frame2, 70u) == 0);
    CHECK(d->poll(d, out, sizeof(out), &len) == 0);
  }

  /* ring wrap with 60-byte frames (one page each) */
  last_curr = nef.curr;
  for (i = 0; i < 80u; i++) {
    fill_pattern(frame, 60u, (UINT8)(i * 3u + 5u));
    fake_ne_inject(frame, 60u);
    if (nef.curr < last_curr && nef.curr == NE_RX_START) wraps++;
    last_curr = nef.curr;
    len = 0u;
    CHECK(d->poll(d, out, sizeof(out), &len) == 1);
    CHECK(len == 60u);
    CHECK(memcmp(out, frame, 60u) == 0);
  }
  CHECK(wraps >= 2u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);

  /* 1514-byte frame */
  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 1514u, 9u);
  fake_ne_inject(frame, 1514u);
  len = 0u;
  CHECK(d->poll(d, out, sizeof(out), &len) == 1);
  CHECK(len == 1514u);
  CHECK(memcmp(out, frame, 1514u) == 0);
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);

  /* cap truncation still consumes the packet and counts a drop */
  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 100u, 11u);
  fake_ne_inject(frame, 100u);
  len = 0u;
  CHECK(d->poll(d, out, 40u, &len) == 1);
  CHECK(len == 40u);
  CHECK(memcmp(out, frame, 40u) == 0);
  CHECK(d->rx_drop == 1u);
  fill_pattern(frame, 60u, 12u);
  fake_ne_inject(frame, 60u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);
}

static void test_ne_rx_errors(void) {
  netdev_t *d;
  UINT8 frame[80];
  UINT8 out[1600];
  UINT32 len;

  /* bad RXOK status */
  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 60u, 21u);
  fake_ne_inject_raw(0x04u, fake_ne_next_page_for(60u), 64u, frame, 60u);
  len = 0u;
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);
  CHECK(d->rx_err == 1u);
  CHECK(nef.bnry == 0x47u);
  /* the bad frame did not wedge the ring: the next frame is delivered */
  fill_pattern(frame, 60u, 22u);
  fake_ne_inject(frame, 60u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);

  /* count smaller than the 4-byte header */
  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 60u, 23u);
  fake_ne_inject_raw(0x01u, fake_ne_next_page_for(60u), 1u, frame, 60u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);
  CHECK(d->rx_err == 1u);
  fill_pattern(frame, 60u, 24u);
  fake_ne_inject(frame, 60u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);

  /* next_page outside the ring */
  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 60u, 25u);
  fake_ne_inject_raw(0x01u, 0x70u, 64u, frame, 60u);
  nef.curr = 0x48u; /* the card's write pointer stays on the ring */
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);
  CHECK(d->rx_err == 1u);
  CHECK(nef.curr == 0x48u);
  fill_pattern(frame, 60u, 26u);
  fake_ne_inject(frame, 60u);
  CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);
}

static void test_ne_tx(void) {
  netdev_t *d;
  UINT8 frame[1600];
  UINT32 i;

  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 42u, 31u);
  CHECK(d->send(d, frame, 42u) == 0);
  CHECK(nef.cap_n == 1u);
  CHECK(nef.caplen[0] == 60u);
  CHECK(memcmp(nef.cap[0], frame, 42u) == 0);
  for (i = 42u; i < 60u; i++) CHECK(nef.cap[0][i] == 0u);
  CHECK(nef.tsr == 0x01u);

  fill_pattern(frame, 60u, 32u);
  CHECK(d->send(d, frame, 60u) == 0);
  CHECK(nef.cap_n == 2u);
  CHECK(nef.caplen[1] == 60u);
  CHECK(memcmp(nef.cap[1], frame, 60u) == 0);

  fill_pattern(frame, 1514u, 33u);
  CHECK(d->send(d, frame, 1514u) == 0);
  CHECK(nef.cap_n == 3u);
  CHECK(nef.caplen[2] == 1514u);
  CHECK(memcmp(nef.cap[2], frame, 1514u) == 0);

  CHECK(d->send(d, frame, 1515u) == -1);
  CHECK(d->send(d, frame, 0u) == -1);
  CHECK(nef.cap_n == 3u);

  /* busy transmitter: second send fails until the first finishes */
  CHECK(setup_ne() == 0);
  d = &g_reg[0];
  {
    UINT8 first[60];
    fill_pattern(first, 60u, 41u);
    nef.tx_hold = 1u;
    CHECK(d->send(d, first, 60u) == 0);
    CHECK(nef.cap_n == 0u);
    fill_pattern(frame, 60u, 42u);
    CHECK(d->send(d, frame, 60u) == -1);
    fake_ne_complete_tx();
    CHECK(nef.cap_n == 1u);
    CHECK(nef.caplen[0] == 60u);
    CHECK(memcmp(nef.cap[0], first, 60u) == 0);
    nef.tx_hold = 0u;
    fill_pattern(frame, 60u, 43u);
    CHECK(d->send(d, frame, 60u) == 0);
    CHECK(nef.cap_n == 2u);
    CHECK(nef.caplen[1] == 60u);
    CHECK(memcmp(nef.cap[1], frame, 60u) == 0);
  }

  /* transmit error is counted and does not wedge later sends */
  nef.fail_next_tx = 1u;
  fill_pattern(frame, 60u, 44u);
  CHECK(d->send(d, frame, 60u) == 0);
  CHECK(d->tx_err == 0u);
  fill_pattern(frame, 60u, 45u);
  CHECK(d->send(d, frame, 60u) == 0);
  CHECK(d->tx_err == 1u);
  CHECK(nef.cap_n == 3u);
  CHECK(nef.caplen[2] == 60u);
  CHECK(memcmp(nef.cap[2], frame, 60u) == 0);
}

static void test_rtl_probe_and_rings(void) {
  netdev_t *d;
  UINT8 mac[6] = {0x52u, 0x54u, 0x00u, 0xA1u, 0xB2u, 0xC3u};
  UINT32 i;
  UINT64 prev_addr = 0;

  CHECK(setup_rtl() == 0);
  CHECK(g_reg_n == 1);
  d = &g_reg[0];
  CHECK(strcmp(d->name, "eth0") == 0);
  CHECK(strcmp(d->model, "Test RTL8168") == 0);
  CHECK(d->link == NET_LINK_ETHER);
  CHECK(d->state == NET_STATE_UP);
  CHECK(d->mtu == 1500u);
  CHECK(d->speed_mbps == 1000u);
  CHECK(memcmp(d->mac, mac, 6) == 0);
  CHECK(d->send != NULL && d->poll != NULL);
  CHECK(g_arena_used == (1u + 8u + 1u + 8u) * 4096u);
  CHECK(rtl.reset_count >= 1u);
  CHECK(fake_le32(rtl.regs + RTL_TXCFG) == 0x03000700u);
  CHECK(fake_le32(rtl.regs + RTL_RXCFG) == 0x0000000Fu);
  CHECK(fake_le16(rtl.regs + RTL_RXMAX) == RTL_RX_BUF_SIZE);
  CHECK(fake_le16(rtl.regs + RTL_CPLUS) == 0u);
  CHECK(fake_le16(rtl.regs + RTL_IM) == 0u);
  CHECK(fake_le16(rtl.regs + RTL_ISR) == 0u);
  CHECK((rtl.regs[RTL_CMD] & (RTL_CMD_RE | RTL_CMD_TE)) ==
        (RTL_CMD_RE | RTL_CMD_TE));
  CHECK((g_cfg_cmd & 0x6u) == 0x6u);
  CHECK(rtl.tx_ring == g_rtl8168.tx_desc_phys);
  CHECK(rtl.rx_ring == g_rtl8168.rx_desc_phys);
  CHECK(rtl.tx_ring != 0u && rtl.rx_ring != 0u);

  for (i = 0; i < RTL_RX_COUNT; i++) {
    CHECK(g_rtl8168.rx_desc[i].opts1 & RTL_DESC_OWN);
    CHECK((g_rtl8168.rx_desc[i].opts1 & 0x3FFFu) == RTL_RX_BUF_SIZE);
    CHECK((i == RTL_RX_COUNT - 1u)
              ? ((g_rtl8168.rx_desc[i].opts1 & RTL_DESC_EOR) != 0u)
              : ((g_rtl8168.rx_desc[i].opts1 & RTL_DESC_EOR) == 0u));
    CHECK(g_rtl8168.rx_desc[i].addr ==
          g_rtl8168.rx_buf_phys + (UINT64)i * RTL_RX_BUF_SIZE);
    CHECK(g_rtl8168.rx_desc[i].addr != prev_addr);
    prev_addr = g_rtl8168.rx_desc[i].addr;
    CHECK(g_rtl8168.tx_desc[i].opts1 == 0u);
    CHECK(g_rtl8168.tx_desc[i].opts2 == 0u);
    CHECK(g_rtl8168.tx_desc[i].addr == 0u);
  }

  /* Probe guards */
  pci_setup(0x10ECu, 0x8139u, (UINT32)RTL_TEST_BASE);
  CHECK(net_rtl8168_probe() == -1);
  fake_rtl_reset_model(NULL);
  pci_setup(0x10ECu, 0x8168u, 0x1000u); /* below valid MMIO range */
  CHECK(net_rtl8168_probe() == -1);
  fake_rtl_reset_model(NULL);
  rtl.reset_stuck = 1u;
  pci_setup(0x10ECu, 0x8168u, (UINT32)RTL_TEST_BASE);
  CHECK(net_rtl8168_probe() == -1);
  {
    UINT8 bad[6] = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    fake_rtl_reset_model(bad);
    pci_setup(0x10ECu, 0x8168u, (UINT32)RTL_TEST_BASE);
    CHECK(net_rtl8168_probe() == -1);
  }
}

static void test_rtl_rx(void) {
  netdev_t *d;
  UINT8 frame[1600];
  UINT8 out[1600];
  UINT32 len;
  UINT32 i;
  UINT32 wraps = 0;
  UINT32 last_cur;

  CHECK(setup_rtl() == 0);
  d = &g_reg[0];
  len = 0xDEADu;
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);

  fill_pattern(frame, 60u, 51u);
  fake_rtl_inject(frame, 60u);
  len = 0u;
  CHECK(d->poll(d, out, sizeof(out), &len) == 1);
  CHECK(len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);
  CHECK(g_rtl8168.rx_cur == 1u);
  CHECK((g_rtl8168.rx_desc[0].opts1 & RTL_DESC_OWN) != 0u);
  CHECK((g_rtl8168.rx_desc[0].opts1 & 0x3FFFu) == RTL_RX_BUF_SIZE);
  CHECK(d->poll(d, out, sizeof(out), &len) == 0);

  /* descriptor ring wrap */
  last_cur = g_rtl8168.rx_cur;
  for (i = 0; i < 48u; i++) {
    UINT32 flen = 60u + (i % 17u);
    fill_pattern(frame, flen, (UINT8)(i * 5u + 3u));
    fake_rtl_inject(frame, flen);
    len = 0u;
    CHECK(d->poll(d, out, sizeof(out), &len) == 1);
    CHECK(len == flen);
    CHECK(memcmp(out, frame, flen) == 0);
    if (g_rtl8168.rx_cur < last_cur) wraps++;
    last_cur = g_rtl8168.rx_cur;
  }
  CHECK(wraps >= 2u);
  CHECK(g_rtl8168.rx_cur == ((1u + 48u) % RTL_RX_COUNT));

  /* 1514-byte frame + cap truncation */
  fill_pattern(frame, 1514u, 77u);
  fake_rtl_inject(frame, 1514u);
  len = 0u;
  CHECK(d->poll(d, out, sizeof(out), &len) == 1);
  CHECK(len == 1514u);
  CHECK(memcmp(out, frame, 1514u) == 0);

  fill_pattern(frame, 100u, 78u);
  fake_rtl_inject(frame, 100u);
  len = 0u;
  CHECK(d->poll(d, out, 40u, &len) == 1);
  CHECK(len == 40u);
  CHECK(memcmp(out, frame, 40u) == 0);
  CHECK(d->rx_drop == 1u);

  /* malformed descriptor (no LastFrag) is dropped and recycled */
  {
    UINT32 slot = g_rtl8168.rx_cur;
    volatile rtl_desc_t *desc = &g_rtl8168.rx_desc[slot];
    UINT32 eor = desc->opts1 & RTL_DESC_EOR;
    __sync_synchronize();
    desc->opts2 = 0u;
    desc->opts1 = eor | RTL_DESC_FS | 20u; /* OWN clear, LS missing */
    rtl.rx_inject_next = (slot + 1u) % RTL_RX_COUNT;
    CHECK(d->poll(d, out, sizeof(out), &len) == 0);
    CHECK(d->rx_err == 1u);
    CHECK(g_rtl8168.rx_cur == ((slot + 1u) % RTL_RX_COUNT));
    CHECK((desc->opts1 & RTL_DESC_OWN) != 0u);
  }
  fill_pattern(frame, 60u, 79u);
  fake_rtl_inject(frame, 60u);
  len = 0u;
  CHECK(d->poll(d, out, sizeof(out), &len) == 1 && len == 60u);
  CHECK(memcmp(out, frame, 60u) == 0);
}

static void test_rtl_tx_and_link(void) {
  netdev_t *d;
  UINT8 frame[1600];
  UINT32 i;
  UINT32 base_cap;

  CHECK(setup_rtl() == 0);
  d = &g_reg[0];
  fill_pattern(frame, 42u, 81u);
  CHECK(d->send(d, frame, 42u) == 0);
  CHECK(rtl.cap_n == 1u);
  CHECK(rtl.caplen[0] == 60u);
  CHECK(memcmp(rtl.cap[0], frame, 42u) == 0);
  for (i = 42u; i < 60u; i++) CHECK(rtl.cap[0][i] == 0u);
  CHECK((g_rtl8168.tx_desc[0].opts1 & RTL_DESC_OWN) == 0u);

  fill_pattern(frame, 1514u, 82u);
  CHECK(d->send(d, frame, 1514u) == 0);
  CHECK(rtl.cap_n == 2u);
  CHECK(rtl.caplen[1] == 1514u);
  CHECK(memcmp(rtl.cap[1], frame, 1514u) == 0);
  CHECK(d->send(d, frame, 1515u) == -1);
  CHECK(d->send(d, frame, 0u) == -1);
  CHECK(rtl.cap_n == 2u);

  /* fill the whole TX ring while the model holds completion */
  CHECK(setup_rtl() == 0);
  d = &g_reg[0];
  rtl.tx_hold = 1u;
  for (i = 0; i < RTL_TX_COUNT; i++) {
    fill_pattern(frame, 60u, (UINT8)(100u + i));
    CHECK(d->send(d, frame, 60u) == 0);
  }
  CHECK(rtl.cap_n == 0u);
  fill_pattern(frame, 60u, 99u);
  CHECK(d->send(d, frame, 60u) == -1);
  fake_rtl_process_tx();
  CHECK(rtl.cap_n == RTL_TX_COUNT);
  for (i = 0; i < RTL_TX_COUNT; i++) {
    fill_pattern(frame, 60u, (UINT8)(100u + i));
    CHECK(rtl.caplen[i] == 60u);
    CHECK(memcmp(rtl.cap[i], frame, 60u) == 0);
  }
  rtl.tx_hold = 0u;
  base_cap = rtl.cap_n;
  fill_pattern(frame, 60u, 98u);
  CHECK(d->send(d, frame, 60u) == 0);
  CHECK(rtl.cap_n == base_cap + 1u);
  CHECK(memcmp(rtl.cap[base_cap], frame, 60u) == 0);

  /* link status sampled every 64 polls */
  CHECK(d->state == NET_STATE_UP);
  rtl.phy[1] = (UINT16)(rtl.phy[1] & ~0x0004u);
  for (i = 0; i < 64u; i++) {
    UINT8 tmp[1600];
    UINT32 len;
    CHECK(d->poll(d, tmp, sizeof(tmp), &len) == 0);
  }
  CHECK(d->state == NET_STATE_DOWN);
  rtl.phy[1] = (UINT16)(rtl.phy[1] | 0x0004u);
  for (i = 0; i < 64u; i++) {
    UINT8 tmp[1600];
    UINT32 len;
    CHECK(d->poll(d, tmp, sizeof(tmp), &len) == 0);
  }
  CHECK(d->state == NET_STATE_UP);

  /* probe-time link-down and PHY timeout fallback */
  fake_rtl_reset_model(NULL);
  rtl.phy[1] = (UINT16)(rtl.phy[1] & ~0x0004u);
  pci_setup(0x10ECu, 0x8168u, (UINT32)RTL_TEST_BASE);
  g_arena_used = 0u;
  CHECK(net_rtl8168_probe() == 0);
  CHECK(g_reg_n == 1 && g_reg[0].state == NET_STATE_DOWN);

  fake_rtl_reset_model(NULL);
  rtl.phy_stuck = 1u;
  pci_setup(0x10ECu, 0x8168u, (UINT32)RTL_TEST_BASE);
  g_arena_used = 0u;
  CHECK(net_rtl8168_probe() == 0);
  CHECK(g_reg_n == 1 && g_reg[0].state == NET_STATE_UP);
}

int main(void) {
  test_ne_probe_and_config();
  test_ne_rx();
  test_ne_rx_errors();
  test_ne_tx();
  test_rtl_probe_and_rings();
  test_rtl_rx();
  test_rtl_tx_and_link();

  if (failures == 0u) {
    printf("[ETH-DRV-TEST] %u checks passed\n", checks);
    return 0;
  }
  printf("[ETH-DRV-TEST] %u checks failed (%u total)\n", failures, checks);
  return 1;
}
