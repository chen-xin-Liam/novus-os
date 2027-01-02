/**
 * Novus OS - NE2000 / DP8390 PCI Ethernet driver.
 *
 * Covers the Realtek RTL8029 and the classic NE2000 clones (Winbond 89C940,
 * VIA VT86C926, Compex RL2000, ...) that still show up in QEMU/KVM guests and
 * old x86 machines. The PCI function exposes a 32-byte I/O window: the 8390
 * register file at +0x00, a 16-bit remote-DMA data port at +0x10 and the
 * reset port at +0x1F. The card has its own 16 KiB SRAM (TX buffer at page
 * 0x40, RX ring at pages 0x46..0x5F); packets move through the data port,
 * not through bus-master DMA.
 *
 * Polled only: the interrupt mask is kept at zero and net_tick() drains the
 * ring through netdev_t::poll, like the RTL8139 driver.
 */

#include "kernel.h"
#include "pci.h"
#include "cpu.h"
#include "net.h"

#if CONFIG_NOVUS_NET

/* Register offsets inside the 32-byte I/O window. */
#define NE_CR       0x00u
#define NE_PSTART   0x01u
#define NE_PSTOP    0x02u
#define NE_BNRY     0x03u
#define NE_TPSR     0x04u
#define NE_TBCR0    0x05u
#define NE_TBCR1    0x06u
#define NE_ISR      0x07u
#define NE_RSAR0    0x08u
#define NE_RSAR1    0x09u
#define NE_RBCR0    0x0Au
#define NE_RBCR1    0x0Bu
#define NE_RCR      0x0Cu
#define NE_TCR      0x0Du
#define NE_DCR      0x0Eu
#define NE_IMR      0x0Fu
#define NE_DATA     0x10u
#define NE_RESET    0x1Fu

/* Page 0/1 read registers that share offsets with write registers. */
#define NE_TSR_RD   0x04u
#define NE_CURPAG   0x07u /* page 1 */

/* Command register bits. */
#define NE_CR_STP   0x01u
#define NE_CR_STA   0x02u
#define NE_CR_TXP   0x04u
#define NE_CR_RREAD 0x08u
#define NE_CR_RWRITE 0x10u
#define NE_CR_NODMA 0x20u
#define NE_CR_PAGE0 0x00u
#define NE_CR_PAGE1 0x40u
#define NE_CR_PAGE2 0x80u
#define NE_CR_PAGE3 0xC0u

/* Interrupt status bits. */
#define NE_ISR_RX    0x01u
#define NE_ISR_TX    0x02u
#define NE_ISR_RXERR 0x04u
#define NE_ISR_TXERR 0x08u
#define NE_ISR_RDC   0x40u
#define NE_ISR_RESET 0x80u

/* Transmit status bits (TSR). */
#define NE_TSR_PTX 0x01u
#define NE_TSR_ERR 0xDCu

/* Card SRAM layout, in 256-byte pages. */
#define NE_TX_PAGE  0x40u
#define NE_RX_START 0x46u
#define NE_RX_STOP  0x60u
#define NE_RX_PAGES (NE_RX_STOP - NE_RX_START)

#define NE_MAX_FRAME 1514u
#define NE_MIN_FRAME 60u

/* Host regression hooks (only linked under -DNOVUS_HOSTED_BUILD). */
#if defined(NOVUS_HOSTED_BUILD)
UINT8  net_ne2k_test_in8(UINT16 port);
void   net_ne2k_test_out8(UINT16 port, UINT8 value);
UINT16 net_ne2k_test_in16(UINT16 port);
void   net_ne2k_test_out16(UINT16 port, UINT16 value);
#endif

typedef struct {
  UINT16 io;
  UINT8  bnry;
  UINT8  tx_busy;
  UINT8  rx_logged;
  UINT8  probe_ok;
  UINT8  txbuf[1600];
  UINT8  rxbuf[1600];
} ne2k_t;

static ne2k_t g_ne2k;

static UINT8 ne_in8(const ne2k_t *c, UINT16 off) {
  UINT16 port = (UINT16)(c->io + off);
#if defined(NOVUS_HOSTED_BUILD)
  return net_ne2k_test_in8(port);
#else
  return io_in8(port);
#endif
}

static void ne_out8(const ne2k_t *c, UINT16 off, UINT8 v) {
  UINT16 port = (UINT16)(c->io + off);
#if defined(NOVUS_HOSTED_BUILD)
  net_ne2k_test_out8(port, v);
#else
  io_out8(port, v);
#endif
}

static UINT16 ne_in16(const ne2k_t *c, UINT16 off) {
  UINT16 port = (UINT16)(c->io + off);
#if defined(NOVUS_HOSTED_BUILD)
  return net_ne2k_test_in16(port);
#else
  return io_in16(port);
#endif
}

static void ne_out16(const ne2k_t *c, UINT16 off, UINT16 v) {
  UINT16 port = (UINT16)(c->io + off);
#if defined(NOVUS_HOSTED_BUILD)
  net_ne2k_test_out16(port, v);
#else
  io_out16(port, v);
#endif
}

static UINT8 ne_prev_page(UINT8 page) {
  return (page == NE_RX_START) ? (UINT8)(NE_RX_STOP - 1u)
                               : (UINT8)(page - 1u);
}

/* A remote-DMA half is complete when the card raises ISR.RDC. */
static int ne_wait_rdc(const ne2k_t *c) {
  UINT32 spins;

  for (spins = 0; spins < 200000u; spins++) {
    if ((ne_in8(c, NE_ISR) & NE_ISR_RDC) != 0u) {
      ne_out8(c, NE_ISR, NE_ISR_RDC);
      return 0;
    }
  }
  return -1;
}

/* Remote-read `len` bytes (len must be even) from card SRAM address `addr`
 * into `dst`. The data port is accessed as 16-bit words (DCR=0x49). */
static int ne_read_mem(const ne2k_t *c, UINT16 addr, UINT8 *dst, UINT32 len) {
  UINT32 i;

  if ((len & 1u) != 0u) {
    return -1;
  }
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STA);
  ne_out8(c, NE_ISR, NE_ISR_RDC);
  ne_out8(c, NE_RBCR0, (UINT8)(len & 0xFFu));
  ne_out8(c, NE_RBCR1, (UINT8)((len >> 8) & 0xFFu));
  ne_out8(c, NE_RSAR0, (UINT8)(addr & 0xFFu));
  ne_out8(c, NE_RSAR1, (UINT8)(addr >> 8));
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_STA | NE_CR_RREAD);
  for (i = 0; i < len; i += 2u) {
    UINT16 w = ne_in16(c, NE_DATA);

    dst[i] = (UINT8)(w & 0xFFu);
    dst[i + 1u] = (UINT8)(w >> 8);
  }
  /* A zero-length transfer completes immediately; larger ones raise RDC. */
  if ((ne_in8(c, NE_ISR) & NE_ISR_RDC) != 0u) {
    ne_out8(c, NE_ISR, NE_ISR_RDC);
  }
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STA);
  return 0;
}

static int ne2k_tx_reap(ne2k_t *c, netdev_t *d) {
  UINT8 tsr;

  if (!c->tx_busy) {
    return 0;
  }
  tsr = ne_in8(c, NE_TSR_RD);
  if ((tsr & NE_TSR_PTX) != 0u) {
    c->tx_busy = 0;
    ne_out8(c, NE_ISR, NE_ISR_TX);
    return 0;
  }
  if ((tsr & NE_TSR_ERR) != 0u) {
    c->tx_busy = 0;
    ne_out8(c, NE_ISR, (UINT8)(NE_ISR_TX | NE_ISR_TXERR));
    if (d != 0) {
      d->tx_err++;
    }
    return -1;
  }
  return 1; /* still on the wire */
}

static int ne2k_send(netdev_t *d, const UINT8 *frame, UINT32 len) {
  ne2k_t *c = (ne2k_t *)d->priv;
  UINT32 padded;
  UINT32 dma_len;
  UINT32 i;
  int rc;

  if (frame == 0 || len == 0u || len > NE_MAX_FRAME) {
    return -1;
  }
  rc = ne2k_tx_reap(c, d);
  if (rc == 1) {
    return -1; /* previous frame still in flight */
  }
  padded = (len < NE_MIN_FRAME) ? NE_MIN_FRAME : len;
  memcpy(c->txbuf, frame, len);
  for (i = len; i < padded; i++) {
    c->txbuf[i] = 0u;
  }
  dma_len = (padded + 1u) & ~1u;
  if (dma_len > padded) {
    c->txbuf[padded] = 0u;
  }

  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STA);
  ne_out8(c, NE_ISR, NE_ISR_TX | NE_ISR_TXERR | NE_ISR_RDC);
  ne_out8(c, NE_TPSR, NE_TX_PAGE);
  ne_out8(c, NE_RSAR0, 0x00u);
  ne_out8(c, NE_RSAR1, NE_TX_PAGE);
  ne_out8(c, NE_RBCR0, (UINT8)(dma_len & 0xFFu));
  ne_out8(c, NE_RBCR1, (UINT8)((dma_len >> 8) & 0xFFu));
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_STA | NE_CR_RWRITE);
  for (i = 0; i < dma_len; i += 2u) {
    UINT16 w = (UINT16)((UINT16)c->txbuf[i] |
                        ((UINT16)c->txbuf[i + 1u] << 8));

    ne_out16(c, NE_DATA, w);
  }
  if (ne_wait_rdc(c) != 0) {
    d->tx_err++;
    return -1;
  }
  ne_out8(c, NE_TBCR0, (UINT8)(padded & 0xFFu));
  ne_out8(c, NE_TBCR1, (UINT8)((padded >> 8) & 0xFFu));
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STA | NE_CR_TXP);
  c->tx_busy = 1;
  return 0;
}

static int ne2k_poll(netdev_t *d, UINT8 *buf, UINT32 cap, UINT32 *out_len) {
  ne2k_t *c = (ne2k_t *)d->priv;
  UINT8   curr;
  UINT8   next;
  UINT8   hdr[4];
  UINT8   status;
  UINT8   next_page;
  UINT32  count;
  UINT32  frame_len;
  UINT32  read_len;
  UINT32  n;

  (void)ne2k_tx_reap(c, d);

  /* CURR is only visible in register page 1. */
  ne_out8(c, NE_CR, NE_CR_PAGE1 | NE_CR_NODMA | NE_CR_STA);
  curr = ne_in8(c, NE_CURPAG);
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STA);

  next = (c->bnry >= (UINT8)(NE_RX_STOP - 1u)) ? NE_RX_START
                                                : (UINT8)(c->bnry + 1u);
  if (curr == next) {
    return 0; /* ring empty: CURR is exactly one page past BNRY */
  }

  if (ne_read_mem(c, (UINT16)((UINT16)next << 8), hdr, 4u) != 0) {
    d->rx_err++;
    return 0;
  }
  status = hdr[0];
  next_page = hdr[1];
  count = (UINT32)hdr[2] | ((UINT32)hdr[3] << 8);

  if ((status & 0x01u) == 0u || count < 4u || count > (4u + 1600u) ||
      next_page < NE_RX_START || next_page >= NE_RX_STOP) {
    /* Corrupt header: resynchronise so the ring is treated as empty until
     * the card advances CURR again, instead of walking off the ring. */
    c->bnry = ne_prev_page(curr);
    ne_out8(c, NE_BNRY, c->bnry);
    ne_out8(c, NE_ISR, (UINT8)(NE_ISR_RX | NE_ISR_RXERR));
    d->rx_err++;
    return 0;
  }

  frame_len = count - 4u;
  read_len = (frame_len + 1u) & ~1u;
  if (ne_read_mem(c, (UINT16)(((UINT16)next << 8) + 4u), c->rxbuf,
                  read_len) != 0) {
    d->rx_err++;
    return 0;
  }

  c->bnry = ne_prev_page(next_page);
  ne_out8(c, NE_BNRY, c->bnry);
  ne_out8(c, NE_ISR, NE_ISR_RX);

  n = (frame_len < cap) ? frame_len : cap;
  if (n > 0u && buf != 0) {
    memcpy(buf, c->rxbuf, n);
  }
  if (out_len != 0) {
    *out_len = n;
  }
  if (frame_len > cap) {
    d->rx_drop++;
  }
  if (!c->rx_logged) {
    c->rx_logged = 1;
    kputs("[NET] ne2k RX up\n");
  }
  return 1;
}

static int ne2k_chip_reset(const ne2k_t *c) {
  UINT32 spins;
  UINT8  v;

  /* Reading NE_RESET starts the pulse; writing the value back ends it. */
  v = ne_in8(c, NE_RESET);
  ne_out8(c, NE_RESET, v);
  for (spins = 0; spins < 200000u; spins++) {
    if ((ne_in8(c, NE_ISR) & NE_ISR_RESET) != 0u) {
      break;
    }
  }
  if ((ne_in8(c, NE_ISR) & NE_ISR_RESET) == 0u) {
    return -1;
  }
  ne_out8(c, NE_ISR, 0xFFu);
  return 0;
}

int net_ne2k_probe(void) {
  pci_dev_t   list[PCI_MAX_DEVICES];
  pci_dev_t   pci;
  netdev_t    dev;
  ne2k_t     *c = &g_ne2k;
  const char *model;
  UINT32      bar0;
  UINT32      i;
  UINT8       prom[32];
  UINT8       mac[6];
  int         n;
  int         found = 0;

  n = pci_scan(list, PCI_MAX_DEVICES);
  for (i = 0; i < (UINT32)n; i++) {
    if (list[i].class_code == 0x02u &&
        net_id_family(list[i].vendor, list[i].device) == NET_FAMILY_NE2K) {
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
  bar0 = pci_read32(pci.bus, pci.dev, pci.func, 0x10u);
  if ((bar0 & 0x1u) == 0u || (bar0 & 0xFFE0u) == 0u) {
    kputs("[NET] ne2k: no I/O window\n");
    return -1;
  }
  c->io = (UINT16)(bar0 & 0xFFE0u);
  /* I/O space + memory space + bus master. */
  pci_write32(pci.bus, pci.dev, pci.func, 0x04u,
              pci_read32(pci.bus, pci.dev, pci.func, 0x04u) | 0x7u);

  if (ne2k_chip_reset(c) != 0) {
    kputs("[NET] ne2k: reset timeout\n");
    return -1;
  }

  /* Read the station-address PROM roughly the way the Linux PCI probe
   * does: put the 8390 in word mode, start a 32-byte remote read at 0 and
   * read 32 low bytes. Each byte read advances the remote pointer by one
   * 16-bit word, and the card duplicates each PROM byte across a word. */
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STP);
  ne_out8(c, NE_DCR, 0x49u);
  ne_out8(c, NE_RBCR0, 0x00u);
  ne_out8(c, NE_RBCR1, 0x00u);
  ne_out8(c, NE_IMR, 0x00u);
  ne_out8(c, NE_ISR, 0xFFu);
  ne_out8(c, NE_RCR, 0x20u);
  ne_out8(c, NE_TCR, 0x02u);
  ne_out8(c, NE_RBCR0, 32u);
  ne_out8(c, NE_RBCR1, 0x00u);
  ne_out8(c, NE_RSAR0, 0x00u);
  ne_out8(c, NE_RSAR1, 0x00u);
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_STA | NE_CR_RREAD);
  for (i = 0; i < sizeof(prom); i++) {
    prom[i] = ne_in8(c, NE_DATA);
  }
  for (i = 0; i < 6u; i++) {
    mac[i] = prom[i];
  }
  if ((mac[0] == 0x00u && mac[1] == 0x00u && mac[2] == 0x00u && mac[3] == 0x00u &&
       mac[4] == 0x00u && mac[5] == 0x00u) ||
      (mac[0] == 0xFFu && mac[1] == 0xFFu && mac[2] == 0xFFu && mac[3] == 0xFFu &&
       mac[4] == 0xFFu && mac[5] == 0xFFu)) {
    kputs("[NET] ne2k: invalid station address\n");
    return -1;
  }

  /* Page 1: station address, all-multicast filter and initial CURR. */
  ne_out8(c, NE_CR, NE_CR_PAGE1 | NE_CR_NODMA | NE_CR_STP);
  for (i = 0; i < 6u; i++) {
    ne_out8(c, (UINT16)(0x01u + i), mac[i]);
  }
  ne_out8(c, NE_CURPAG, (UINT8)(NE_RX_START + 1u));
  for (i = 0; i < 8u; i++) {
    ne_out8(c, (UINT16)(0x08u + i), 0xFFu);
  }

  /* Page 0: ring geometry, word-wide DCR, polled operation, then start. */
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STP);
  ne_out8(c, NE_PSTART, NE_RX_START);
  ne_out8(c, NE_PSTOP, NE_RX_STOP);
  ne_out8(c, NE_BNRY, NE_RX_START);
  ne_out8(c, NE_TPSR, NE_TX_PAGE);
  ne_out8(c, NE_RCR, 0x0Eu); /* accept broadcast + multicast + runts */
  ne_out8(c, NE_TCR, 0x00u); /* normal transmit, no loopback */
  ne_out8(c, NE_DCR, 0x49u); /* word-wide, 8086 byte order */
  ne_out8(c, NE_IMR, 0x00u); /* polled: interrupts masked */
  ne_out8(c, NE_ISR, 0xFFu);
  c->bnry = NE_RX_START;
  c->tx_busy = 0;
  ne_out8(c, NE_CR, NE_CR_PAGE0 | NE_CR_NODMA | NE_CR_STA);

  memset(&dev, 0, sizeof(dev));
  memcpy(dev.name, "eth0", 5u);
  dev.name[3] = (char)('0' + (net_count() % 10));
  net_strcpy(dev.model, sizeof(dev.model),
             (model != 0) ? model : net_vendor_name(pci.vendor));
  dev.link = NET_LINK_ETHER;
  dev.state = NET_STATE_UP;
  dev.mtu = 1500;
  dev.speed_mbps = 10;
  for (i = 0; i < 6u; i++) {
    dev.mac[i] = mac[i];
  }
  dev.send = ne2k_send;
  dev.poll = ne2k_poll;
  dev.priv = c;
  c->probe_ok = 1;
  net_register(&dev);

  kputs("[NET] ne2k up, ");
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

int net_ne2k_probe(void) { return -1; }

#endif
