/**
 * Novus OS - Realtek RTL8168/8111/8169 gigabit Ethernet driver.
 *
 * The RTL8168 family uses the "r8169" register model: a 16-byte descriptor
 * ring (64-bit buffer addresses), one 16-byte TX descriptor per frame and one
 * 16-byte RX descriptor per receive buffer. The MAC exposes 256 bytes of MMIO
 * in BAR0; PHY registers are reached through the indirect PHYAR port at 0x60.
 *
 * This is a polled, single-queue driver: interrupts stay masked, TX is
 * reclaimed when the OWN bit clears, and RX descriptors are handed back to
 * the card as soon as a frame has been copied out. It intentionally keeps the
 * hardware setup to the generic register set shared by RTL8168/8111/8169 so
 * the same path covers PCI and PCIe cards; vendor-specific PHY firmware
 * patches and checksum/segmentation offloads are left to a later driver.
 */

#include "kernel.h"
#include "pmm.h"
#include "mm.h"
#include "pci.h"
#include "net.h"

#if CONFIG_NOVUS_NET

/* Register offsets (r8169 register model). */
#define RTL_IDR0     0x00u
#define RTL_TNPDS    0x20u
#define RTL_THPDS    0x28u
#define RTL_CMD      0x37u
#define RTL_TPPOLL   0x38u
#define RTL_IM       0x3Cu
#define RTL_ISR      0x3Eu
#define RTL_TXCFG    0x40u
#define RTL_RXCFG    0x44u
#define RTL_PHYAR    0x60u
#define RTL_RXMAX    0xDAu
#define RTL_CPLUS    0xE0u
#define RTL_RDSAR    0xE4u

#define RTL_CMD_TE  0x04u
#define RTL_CMD_RE  0x08u
#define RTL_CMD_RST 0x10u

#define RTL_TPPOLL_NPQ 0x40u

#define RTL_DESC_OWN 0x80000000u
#define RTL_DESC_EOR 0x40000000u
#define RTL_DESC_FS  0x20000000u
#define RTL_DESC_LS  0x10000000u

#define RTL_RX_COUNT    16u
#define RTL_TX_COUNT    16u
#define RTL_RX_BUF_SIZE 2048u
#define RTL_TX_BUF_SIZE 2048u
#define RTL_MAX_FRAME   1514u
#define RTL_MIN_FRAME   60u

typedef struct {
  UINT32 opts1;
  UINT32 opts2;
  UINT64 addr;
} rtl_desc_t;

/* Host regression hooks (only linked under -DNOVUS_HOSTED_BUILD). */
#if defined(NOVUS_HOSTED_BUILD)
UINT8  net_rtl8168_test_read8(UINT64 base, UINT32 off);
UINT16 net_rtl8168_test_read16(UINT64 base, UINT32 off);
UINT32 net_rtl8168_test_read32(UINT64 base, UINT32 off);
void   net_rtl8168_test_write8(UINT64 base, UINT32 off, UINT8 v);
void   net_rtl8168_test_write16(UINT64 base, UINT32 off, UINT16 v);
void   net_rtl8168_test_write32(UINT64 base, UINT32 off, UINT32 v);
#endif

typedef struct {
  UINT64                     base;
  volatile rtl_desc_t       *rx_desc;
  volatile rtl_desc_t       *tx_desc;
  UINT64                     rx_desc_phys;
  UINT64                     tx_desc_phys;
  UINT64                     rx_buf_phys;
  UINT64                     tx_buf_phys;
  UINT8                     *rx_buf;
  UINT8                     *tx_buf;
  UINT32                     rx_cur;
  UINT32                     tx_cur;
  UINT32                     tx_dirty;
  UINT32                     tx_used;
  UINT32                     link_ticks;
  UINT32                     rx_logged;
} rtl8168_t;

static rtl8168_t g_rtl8168;

static UINT8 rtl_r8(const rtl8168_t *c, UINT32 off) {
#if defined(NOVUS_HOSTED_BUILD)
  return net_rtl8168_test_read8(c->base, off);
#else
  return *(volatile UINT8 *)(UINTN)(c->base + off);
#endif
}

static UINT32 rtl_r32(const rtl8168_t *c, UINT32 off) {
#if defined(NOVUS_HOSTED_BUILD)
  return net_rtl8168_test_read32(c->base, off);
#else
  return *(volatile UINT32 *)(UINTN)(c->base + off);
#endif
}

static void rtl_w8(const rtl8168_t *c, UINT32 off, UINT8 v) {
#if defined(NOVUS_HOSTED_BUILD)
  net_rtl8168_test_write8(c->base, off, v);
#else
  *(volatile UINT8 *)(UINTN)(c->base + off) = v;
#endif
}

static void rtl_w16(const rtl8168_t *c, UINT32 off, UINT16 v) {
#if defined(NOVUS_HOSTED_BUILD)
  net_rtl8168_test_write16(c->base, off, v);
#else
  *(volatile UINT16 *)(UINTN)(c->base + off) = v;
#endif
}

static void rtl_w32(const rtl8168_t *c, UINT32 off, UINT32 v) {
#if defined(NOVUS_HOSTED_BUILD)
  net_rtl8168_test_write32(c->base, off, v);
#else
  *(volatile UINT32 *)(UINTN)(c->base + off) = v;
#endif
}

/* Indirect PHY read through PHYAR: write flag|reg, poll flag clear, data in
 * bits 15:0. Returns -1 on timeout so callers can fall back safely. */
static int rtl_phy_read(const rtl8168_t *c, UINT8 reg, UINT16 *out) {
  UINT32 spins;
  UINT32 v;

  rtl_w32(c, RTL_PHYAR, 0x80000000u | ((UINT32)(reg & 0x1Fu) << 16));
  for (spins = 0; spins < 100000u; spins++) {
    v = rtl_r32(c, RTL_PHYAR);
    if ((v & 0x80000000u) == 0u) {
      if (out != 0) {
        *out = (UINT16)(v & 0xFFFFu);
      }
      return 0;
    }
  }
  return -1;
}

/* 1 = link up, 0 = link down, -1 = PHY did not answer. */
static int rtl_link_state(const rtl8168_t *c) {
  UINT16 bmsr = 0;

  if (rtl_phy_read(c, 1u, &bmsr) != 0) {
    return -1;
  }
  return ((bmsr & 0x0004u) != 0u) ? 1 : 0;
}

static void rtl_update_link(rtl8168_t *c, netdev_t *d) {
  int st = rtl_link_state(c);

  if (st >= 0) {
    d->state = (st != 0) ? NET_STATE_UP : NET_STATE_DOWN;
  }
}

static void rtl_tx_reap(rtl8168_t *c) {
  while (c->tx_used > 0u) {
    volatile rtl_desc_t *desc = &c->tx_desc[c->tx_dirty];

    if ((desc->opts1 & RTL_DESC_OWN) != 0u) {
      break;
    }
    desc->opts1 = 0u;
    desc->opts2 = 0u;
    desc->addr = 0u;
    c->tx_dirty = (c->tx_dirty + 1u) % RTL_TX_COUNT;
    c->tx_used--;
  }
}

static int rtl8168_send(netdev_t *d, const UINT8 *frame, UINT32 len) {
  rtl8168_t *c = (rtl8168_t *)d->priv;
  volatile rtl_desc_t *desc;
  UINT32 slot;
  UINT32 padded;
  UINT32 i;
  UINT32 opts;

  if (frame == 0 || len == 0u || len > RTL_MAX_FRAME) {
    return -1;
  }
  rtl_tx_reap(c);
  if (c->tx_used >= RTL_TX_COUNT) {
    return -1;
  }
  slot = c->tx_cur;
  padded = (len < RTL_MIN_FRAME) ? RTL_MIN_FRAME : len;
  memcpy(c->tx_buf + slot * RTL_TX_BUF_SIZE, frame, len);
  for (i = len; i < padded; i++) {
    c->tx_buf[slot * RTL_TX_BUF_SIZE + i] = 0u;
  }

  desc = &c->tx_desc[slot];
  desc->opts2 = 0u;
  desc->addr = c->tx_buf_phys + (UINT64)slot * RTL_TX_BUF_SIZE;
  __sync_synchronize();
  opts = RTL_DESC_OWN | RTL_DESC_FS | RTL_DESC_LS | padded;
  if (slot == RTL_TX_COUNT - 1u) {
    opts |= RTL_DESC_EOR;
  }
  desc->opts1 = opts;
  __sync_synchronize();
  rtl_w8(c, RTL_TPPOLL, RTL_TPPOLL_NPQ);

  c->tx_cur = (slot + 1u) % RTL_TX_COUNT;
  c->tx_used++;
  return 0;
}

static void rtl_recycle_rx(rtl8168_t *c, UINT32 slot) {
  volatile rtl_desc_t *desc = &c->rx_desc[slot];
  UINT32 opts = RTL_DESC_OWN | RTL_RX_BUF_SIZE;

  if (slot == RTL_RX_COUNT - 1u) {
    opts |= RTL_DESC_EOR;
  }
  desc->opts2 = 0u;
  desc->addr = c->rx_buf_phys + (UINT64)slot * RTL_RX_BUF_SIZE;
  __sync_synchronize();
  desc->opts1 = opts;
  __sync_synchronize();
}

static int rtl_rx_drain(rtl8168_t *c, netdev_t *d, UINT8 *buf, UINT32 cap,
                        UINT32 *out_len) {
  UINT32 tries = 0;

  while (tries < RTL_RX_COUNT) {
    volatile rtl_desc_t *desc = &c->rx_desc[c->rx_cur];
    UINT32 opts1;
    UINT32 len;
    UINT32 pkt_len;
    UINT32 n;
    UINT32 slot = c->rx_cur;

    __sync_synchronize();
    opts1 = desc->opts1;
    if ((opts1 & RTL_DESC_OWN) != 0u) {
      break; /* nothing completed */
    }
    len = opts1 & 0x3FFFu;
    if ((opts1 & (RTL_DESC_FS | RTL_DESC_LS)) != (RTL_DESC_FS | RTL_DESC_LS) ||
        len < 4u || len > RTL_RX_BUF_SIZE) {
      d->rx_err++;
      rtl_recycle_rx(c, slot);
      c->rx_cur = (slot + 1u) % RTL_RX_COUNT;
      tries++;
      continue;
    }
    pkt_len = len - 4u; /* strip the Ethernet CRC appended by the card */
    n = (pkt_len < cap) ? pkt_len : cap;
    if (n > 0u && buf != 0) {
      memcpy(buf, c->rx_buf + slot * RTL_RX_BUF_SIZE, n);
    }
    if (out_len != 0) {
      *out_len = n;
    }
    if (pkt_len > cap) {
      d->rx_drop++;
    }
    rtl_recycle_rx(c, slot);
    c->rx_cur = (slot + 1u) % RTL_RX_COUNT;
    if (!c->rx_logged) {
      c->rx_logged = 1u;
      kputs("[NET] rtl8168 RX up\n");
    }
    return 1;
  }
  return 0;
}

static int rtl8168_poll(netdev_t *d, UINT8 *buf, UINT32 cap, UINT32 *out_len) {
  rtl8168_t *c = (rtl8168_t *)d->priv;

  rtl_tx_reap(c);
  c->link_ticks++;
  if ((c->link_ticks & 63u) == 0u) {
    rtl_update_link(c, d);
  }
  return rtl_rx_drain(c, d, buf, cap, out_len);
}

static UINT64 rtl_alloc_contig(UINT32 pages) {
  return (UINT64)(UINTN)pmm_alloc_contig(pages);
}

int net_rtl8168_probe(void) {
  pci_dev_t   list[PCI_MAX_DEVICES];
  pci_dev_t   pci;
  netdev_t    dev;
  rtl8168_t  *c = &g_rtl8168;
  const char *model;
  UINT64      base;
  UINT32      i;
  UINT32      spins;
  UINT8       mac[6];
  int         n;
  int         found = 0;

  n = pci_scan(list, PCI_MAX_DEVICES);
  for (i = 0; i < (UINT32)n; i++) {
    if (list[i].class_code == 0x02u &&
        net_id_family(list[i].vendor, list[i].device) == NET_FAMILY_RTL8168) {
      pci = list[i];
      found = 1;
      break;
    }
  }
  if (!found) {
    return -1;
  }
  model = net_id_name(pci.vendor, pci.device);
  memset(c, 0, sizeof(*c));
  base = pci.bar64[0];
  if (base == 0u) {
    base = (UINT64)pci.bar[0];
  }
  if (base < 0x1000ULL || base >= 0x100000000ULL) {
    kputs("[NET] rtl8168: no MMIO window\n");
    return -1;
  }
  c->base = base;
  pci_enable_device(&pci);

  /* Software reset: self-clearing once the controller has stopped DMA. */
  rtl_w8(c, RTL_CMD, RTL_CMD_RST);
  for (spins = 0; spins < 200000u; spins++) {
    if ((rtl_r8(c, RTL_CMD) & RTL_CMD_RST) == 0u) {
      break;
    }
  }
  if ((rtl_r8(c, RTL_CMD) & RTL_CMD_RST) != 0u) {
    kputs("[NET] rtl8168: reset timeout\n");
    return -1;
  }

  for (i = 0; i < 6u; i++) {
    mac[i] = rtl_r8(c, RTL_IDR0 + i);
  }
  if ((mac[0] == 0x00u && mac[1] == 0x00u && mac[2] == 0x00u &&
       mac[3] == 0x00u && mac[4] == 0x00u && mac[5] == 0x00u) ||
      (mac[0] == 0xFFu && mac[1] == 0xFFu && mac[2] == 0xFFu &&
       mac[3] == 0xFFu && mac[4] == 0xFFu && mac[5] == 0xFFu)) {
    kputs("[NET] rtl8168: invalid station address\n");
    return -1;
  }

  rtl_w16(c, RTL_IM, 0x0000u);   /* polled: no interrupt sources */
  rtl_w16(c, RTL_ISR, 0xFFFFu);  /* acknowledge anything left over */

  c->rx_desc_phys = rtl_alloc_contig(1u);
  c->tx_desc_phys = rtl_alloc_contig(1u);
  c->rx_buf_phys = rtl_alloc_contig((RTL_RX_COUNT * RTL_RX_BUF_SIZE) / 4096u);
  c->tx_buf_phys = rtl_alloc_contig((RTL_TX_COUNT * RTL_TX_BUF_SIZE) / 4096u);
  if (c->rx_desc_phys == 0u || c->tx_desc_phys == 0u ||
      c->rx_buf_phys == 0u || c->tx_buf_phys == 0u) {
    kputs("[NET] rtl8168: no memory for descriptor rings\n");
    return -1;
  }
  c->rx_desc = (volatile rtl_desc_t *)phys_to_virt(c->rx_desc_phys);
  c->tx_desc = (volatile rtl_desc_t *)phys_to_virt(c->tx_desc_phys);
  c->rx_buf = (UINT8 *)phys_to_virt(c->rx_buf_phys);
  c->tx_buf = (UINT8 *)phys_to_virt(c->tx_buf_phys);

  for (i = 0; i < RTL_RX_COUNT; i++) {
    UINT32 opts = RTL_DESC_OWN | RTL_RX_BUF_SIZE;

    if (i == RTL_RX_COUNT - 1u) {
      opts |= RTL_DESC_EOR;
    }
    c->rx_desc[i].opts1 = opts;
    c->rx_desc[i].opts2 = 0u;
    c->rx_desc[i].addr = c->rx_buf_phys + (UINT64)i * RTL_RX_BUF_SIZE;
    c->tx_desc[i].opts1 = 0u;
    c->tx_desc[i].opts2 = 0u;
    c->tx_desc[i].addr = 0u;
  }
  __sync_synchronize();

  /* Descriptor base addresses: high dword first, low dword second. */
  rtl_w32(c, RTL_TNPDS + 4u, (UINT32)(c->tx_desc_phys >> 32));
  rtl_w32(c, RTL_TNPDS, (UINT32)(c->tx_desc_phys & 0xFFFFFFFFu));
  rtl_w32(c, RTL_RDSAR + 4u, (UINT32)(c->rx_desc_phys >> 32));
  rtl_w32(c, RTL_RDSAR, (UINT32)(c->rx_desc_phys & 0xFFFFFFFFu));
  rtl_w32(c, RTL_TXCFG, 0x03000700u);
  rtl_w32(c, RTL_RXCFG, 0x0000000Fu); /* accept all, broadcast, multicast */
  rtl_w16(c, RTL_RXMAX, (UINT16)RTL_RX_BUF_SIZE);
  rtl_w16(c, RTL_CPLUS, 0x0000u);
  rtl_w8(c, RTL_CMD, RTL_CMD_RE | RTL_CMD_TE);

  memset(&dev, 0, sizeof(dev));
  memcpy(dev.name, "eth0", 5u);
  dev.name[3] = (char)('0' + (net_count() % 10));
  net_strcpy(dev.model, sizeof(dev.model),
             (model != 0) ? model : net_vendor_name(pci.vendor));
  dev.link = NET_LINK_ETHER;
  dev.state = (rtl_link_state(c) == 0) ? NET_STATE_DOWN : NET_STATE_UP;
  dev.mtu = 1500;
  dev.speed_mbps = 1000;
  for (i = 0; i < 6u; i++) {
    dev.mac[i] = mac[i];
  }
  dev.send = rtl8168_send;
  dev.poll = rtl8168_poll;
  dev.priv = c;
  net_register(&dev);

  kputs("[NET] rtl8168 up, ");
  kputs(dev.model);
  kputs(", MAC ");
  for (i = 0; i < 6u; i++) {
    kputs_hex((UINT64)dev.mac[i]);
    if (i != 5u) {
      kputs(":");
    }
  }
  kputs("\n");
  return 0;
}

#else

int net_rtl8168_probe(void) { return -1; }

#endif
