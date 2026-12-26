/**
 * Novus OS - Intel 82540EM driver (clean-room implementation).
 *
 * Poll-mode transmit and receive over 32-entry descriptor rings; no USB,
 * firmware or OS allocator dependency. Register offsets and descriptor
 * layouts follow the publicly documented 8254x register set.
 */

#include "e1000.h"

#define REF_E1000_WAIT_SPINS 200000u

static VOID zero_bytes(VOID *dst, UINT32 n) {
  UINT8 *p = (UINT8 *)dst;
  while (n--)
    *p++ = 0u;
}

static VOID copy_bytes(VOID *dst, const VOID *src, UINT32 n) {
  UINT8       *d = (UINT8 *)dst;
  const UINT8 *s = (const UINT8 *)src;
  while (n--)
    *d++ = *s++;
}

static UINT32 rd(const ref_e1000_t *n, UINT32 off) {
  return ref_mmio_read32(&n->io, n->mmio_base + off);
}

static VOID wr(const ref_e1000_t *n, UINT32 off, UINT32 val) {
  ref_mmio_write32(&n->io, n->mmio_base + off, val);
}

static ref_status_t reset_controller(ref_e1000_t *n) {
  UINT32 i;
  wr(n, REF_E1000_CTRL,
     rd(n, REF_E1000_CTRL) | REF_E1000_CTRL_RST | REF_E1000_CTRL_PHY_RST);
  for (i = 0; i < REF_E1000_WAIT_SPINS &&
              (rd(n, REF_E1000_CTRL) & REF_E1000_CTRL_RST) != 0u;
       ++i) {
    ref_delay_us(&n->io, 10u);
  }
  if ((rd(n, REF_E1000_CTRL) & REF_E1000_CTRL_RST) != 0u) {
    return REF_ERR_TIMEOUT;
  }
  wr(n, REF_E1000_CTRL,
     rd(n, REF_E1000_CTRL) | REF_E1000_CTRL_LINK_UP |
       REF_E1000_CTRL_RX_EN | REF_E1000_CTRL_TX_EN);
  return REF_OK;
}

ref_status_t ref_e1000_probe(ref_e1000_t *nic, const ref_io_t *io,
                             UINT64               mmio_base,
                             ref_e1000_tx_desc_t *tx_ring,
                             ref_e1000_rx_desc_t *rx_ring,
                             UINT8               *rx_buffers) {
  UINT32       ral, rah, i;
  ref_status_t rc;

  if (!nic || !io || !tx_ring || !rx_ring || !rx_buffers) {
    return REF_ERR_INVAL;
  }
  *nic            = (ref_e1000_t){0};
  nic->io         = *io;
  nic->mmio_base  = mmio_base;
  nic->tx_ring    = tx_ring;
  nic->rx_ring    = rx_ring;
  nic->rx_buffers = rx_buffers;

  ral         = rd(nic, REF_E1000_RAL);
  rah         = rd(nic, REF_E1000_RAH);
  nic->mac[0] = (UINT8)(ral & 0xFFu);
  nic->mac[1] = (UINT8)((ral >> 8) & 0xFFu);
  nic->mac[2] = (UINT8)((ral >> 16) & 0xFFu);
  nic->mac[3] = (UINT8)((ral >> 24) & 0xFFu);
  nic->mac[4] = (UINT8)(rah & 0xFFu);
  nic->mac[5] = (UINT8)((rah >> 8) & 0xFFu);
  if ((rah & REF_E1000_RAH_AV) == 0u)
    return REF_ERR_NODEV;

  rc = reset_controller(nic);
  if (rc != REF_OK)
    return rc;

  for (i = 0; i < REF_E1000_WAIT_SPINS &&
              (rd(nic, REF_E1000_STATUS) & REF_E1000_STATUS_LU) == 0u;
       ++i) {
    ref_delay_us(&nic->io, 100u);
  }
  nic->link_up = (rd(nic, REF_E1000_STATUS) & REF_E1000_STATUS_LU) != 0u;
  if (!nic->link_up)
    return REF_ERR_IO;

  for (i = 0; i < REF_E1000_RING_SIZE; ++i) {
    zero_bytes(&nic->tx_ring[i], sizeof(nic->tx_ring[i]));
    zero_bytes(&nic->rx_ring[i], sizeof(nic->rx_ring[i]));
    nic->tx_ring[i].buffer_addr = 0u; /* DMA buffers bound by caller */
    nic->rx_ring[i].buffer_addr =
      (UINT64)(UINTN)(rx_buffers + i * REF_E1000_RX_BUF_SIZE);
  }

  wr(nic, REF_E1000_TDBAL,
     (UINT32)((UINTN)tx_ring & 0xFFFFFFFFu));
  wr(nic, REF_E1000_TDBAH, (UINT32)((UINTN)tx_ring >> 32));
  wr(nic, REF_E1000_TDLEN, REF_E1000_RING_SIZE * sizeof(ref_e1000_tx_desc_t));
  wr(nic, REF_E1000_TDH, 0u);
  wr(nic, REF_E1000_TDT, 0u);

  wr(nic, REF_E1000_RDBAL,
     (UINT32)((UINTN)rx_ring & 0xFFFFFFFFu));
  wr(nic, REF_E1000_RDBAH, (UINT32)((UINTN)rx_ring >> 32));
  wr(nic, REF_E1000_RDLEN, REF_E1000_RING_SIZE * sizeof(ref_e1000_rx_desc_t));
  wr(nic, REF_E1000_RDH, 0u);
  wr(nic, REF_E1000_RDT, REF_E1000_RING_SIZE - 1u);

  wr(nic, REF_E1000_RCTL,
     REF_E1000_RCTL_RXEN | REF_E1000_RCTL_SBP | REF_E1000_RCTL_BAM);
  wr(nic, REF_E1000_TCTL, REF_E1000_TCTL_TXEN | REF_E1000_TCTL_PSP);
  wr(nic, REF_E1000_IMC, 0xFFFFFFFFu);
  nic->tx_tail = 0u;
  nic->rx_head = 0u;
  return REF_OK;
}

ref_status_t ref_e1000_tx(ref_e1000_t *nic, const UINT8 *frame, UINT32 length) {
  ref_e1000_tx_desc_t *desc;
  UINT32               next, spins;

  if (!nic || !frame || length == 0u || length > 1522u) {
    return REF_ERR_INVAL;
  }
  if (!nic->link_up)
    return REF_ERR_NODEV;
  next = (nic->tx_tail + 1u) % REF_E1000_RING_SIZE;
  if (next == (rd(nic, REF_E1000_TDH) % REF_E1000_RING_SIZE)) {
    return REF_ERR_BUSY;
  }
  desc              = &nic->tx_ring[nic->tx_tail];
  desc->buffer_addr = (UINT64)(UINTN)frame;
  desc->length      = (UINT16)length;
  desc->cso         = 0;
  desc->cmd         = REF_E1000_TXD_CMD_EOP | REF_E1000_TXD_CMD_RS;
  desc->status      = 0;
  nic->tx_tail      = next;
  wr(nic, REF_E1000_TDT, nic->tx_tail);

  for (spins = 0; spins < REF_E1000_WAIT_SPINS; ++spins) {
    if ((desc->status & REF_E1000_TXD_STAT_DD) != 0u) {
      if ((desc->status & ~REF_E1000_TXD_STAT_DD) != 0u) {
        nic->errors++;
        return REF_ERR_IO;
      }
      nic->tx_packets++;
      return REF_OK;
    }
    ref_delay_us(&nic->io, 1u);
  }
  nic->errors++;
  return REF_ERR_TIMEOUT;
}

ref_status_t ref_e1000_rx(ref_e1000_t *nic, UINT8 *out, UINT32 capacity,
                          UINT32 *out_length) {
  ref_e1000_rx_desc_t *desc;
  UINT16               length;
  UINT32               copy;

  if (!nic || !out || !out_length)
    return REF_ERR_INVAL;
  desc = &nic->rx_ring[nic->rx_head];
  if ((desc->status & REF_E1000_RXD_STAT_DD) == 0u)
    return REF_ERR_NODEV;
  if ((desc->status & REF_E1000_RXD_STAT_EOP) == 0u ||
      desc->errors != 0u) {
    nic->errors++;
    return REF_ERR_IO;
  }
  length = desc->length;
  if (length == 0u || length > REF_E1000_RX_BUF_SIZE) {
    nic->errors++;
    return REF_ERR_IO;
  }
  copy = (length < capacity) ? length : capacity;
  copy_bytes(out, nic->rx_buffers + nic->rx_head * REF_E1000_RX_BUF_SIZE, copy);
  *out_length = length;
  nic->rx_packets++;
  nic->rx_bytes += length;

  /* Recycle the descriptor back to the NIC. */
  desc->status = 0;
  desc->length = 0;
  nic->rx_head = (nic->rx_head + 1u) % REF_E1000_RING_SIZE;
  wr(nic, REF_E1000_RDT,
     (nic->rx_head + REF_E1000_RING_SIZE - 1u) % REF_E1000_RING_SIZE);
  return REF_OK;
}

BOOLEAN ref_e1000_poll_link(ref_e1000_t *nic) {
  if (!nic)
    return FALSE;
  nic->link_up = (rd(nic, REF_E1000_STATUS) & REF_E1000_STATUS_LU) != 0u;
  return nic->link_up;
}

UINT32 ref_e1000_irq_ack(ref_e1000_t *nic) {
  UINT32 isr;
  if (!nic)
    return 0u;
  isr = rd(nic, REF_E1000_ISR);
  if (isr != 0u)
    wr(nic, REF_E1000_IMC, isr);
  return isr;
}
