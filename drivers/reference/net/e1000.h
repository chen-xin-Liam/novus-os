/**
 * Novus OS - Intel 82540EM / e1000 gigabit NIC reference driver.
 *
 * Ring-based polling driver with caller-provided descriptor rings and packet
 * buffers; register access goes through ref_io_t MMIO callbacks.
 */

#ifndef NOVUS_REF_E1000_H
#define NOVUS_REF_E1000_H

#include "ref_io.h"
#include "pci.h"

#define REF_E1000_CTRL 0x0000u
#define REF_E1000_STATUS 0x0008u
#define REF_E1000_EECD 0x0014u
#define REF_E1000_RAL 0x0054u
#define REF_E1000_RAH 0x0058u
#define REF_E1000_ISR 0x00C0u
#define REF_E1000_IMS 0x00D0u
#define REF_E1000_IMC 0x00D8u
#define REF_E1000_RCTL 0x0100u
#define REF_E1000_TCTL 0x0104u
#define REF_E1000_RDBAL 0x2800u
#define REF_E1000_RDBAH 0x2804u
#define REF_E1000_RDLEN 0x2808u
#define REF_E1000_RDH 0x2810u
#define REF_E1000_RDT 0x2814u
#define REF_E1000_TDBAL 0x3800u
#define REF_E1000_TDBAH 0x3804u
#define REF_E1000_TDLEN 0x3808u
#define REF_E1000_TDH 0x3810u
#define REF_E1000_TDT 0x3814u

#define REF_E1000_CTRL_RST 0x00000001u
#define REF_E1000_CTRL_LINK_UP 0x00000010u
#define REF_E1000_CTRL_RX_EN 0x00000020u
#define REF_E1000_CTRL_TX_EN 0x00000040u
#define REF_E1000_CTRL_PHY_RST 0x04000000u
#define REF_E1000_STATUS_LU 0x00000002u
#define REF_E1000_STATUS_TXOFF 0x00000004u
#define REF_E1000_RAH_AV 0x80000000u

#define REF_E1000_RCTL_RXEN 0x00000001u
#define REF_E1000_RCTL_SBP 0x00000002u
#define REF_E1000_RCTL_BAM 0x00000010u
#define REF_E1000_RCTL_MPE 0x00000020u
#define REF_E1000_TCTL_TXEN 0x00000001u
#define REF_E1000_TCTL_PSP 0x00000008u

#define REF_E1000_RING_SIZE 32u
#define REF_E1000_RX_BUF_SIZE 2048u

#define REF_E1000_TXD_CMD_RS 0x08u
#define REF_E1000_TXD_CMD_EOP 0x10u
#define REF_E1000_TXD_STAT_DD 0x01u
#define REF_E1000_RXD_STAT_DD 0x01u
#define REF_E1000_RXD_STAT_EOP 0x02u

typedef struct __attribute__((packed)) {
  UINT64 buffer_addr;
  UINT16 length;
  UINT8  cso;
  UINT8  cmd;
  UINT8  status;
  UINT8  css;
  UINT16 special;
} ref_e1000_tx_desc_t;

typedef struct __attribute__((packed)) {
  UINT64 buffer_addr;
  UINT16 length;
  UINT16 checksum;
  UINT8  status;
  UINT8  errors;
  UINT16 special;
} ref_e1000_rx_desc_t;

typedef struct {
  ref_io_t             io;
  UINT64               mmio_base;
  UINT8                mac[6];
  ref_e1000_tx_desc_t *tx_ring;
  ref_e1000_rx_desc_t *rx_ring;
  UINT8               *rx_buffers; /* RING_SIZE * RX_BUF_SIZE, caller-owned */
  UINT32               tx_tail;
  UINT32               rx_head;
  UINT32               tx_packets;
  UINT32               rx_packets;
  UINT32               rx_bytes;
  UINT32               errors;
  BOOLEAN              link_up;
} ref_e1000_t;

ref_status_t ref_e1000_probe(ref_e1000_t *nic, const ref_io_t *io,
                             UINT64               mmio_base,
                             ref_e1000_tx_desc_t *tx_ring,
                             ref_e1000_rx_desc_t *rx_ring,
                             UINT8               *rx_buffers);
ref_status_t ref_e1000_tx(ref_e1000_t *nic, const UINT8 *frame, UINT32 length);
ref_status_t ref_e1000_rx(ref_e1000_t *nic, UINT8 *out, UINT32 capacity,
                          UINT32 *out_length);
BOOLEAN      ref_e1000_poll_link(ref_e1000_t *nic);
UINT32       ref_e1000_irq_ack(ref_e1000_t *nic);

#endif /* NOVUS_REF_E1000_H */
