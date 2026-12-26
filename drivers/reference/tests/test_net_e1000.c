/**
 * Host unit tests for the Novus reference Intel e1000 NIC driver.
 */

#include <stdio.h>
#include <string.h>
#include "e1000.h"
#include "pci.h"

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

#define FAKE_NIC_MMIO 0xFEBC0000ULL

typedef struct {
  UINT32               regs[0x4000];
  ref_e1000_tx_desc_t *tx_ring;
  ref_e1000_rx_desc_t *rx_ring;
  UINT8               *rx_buffers;
  UINT32               tdbal;
  UINT32               tdbah;
  UINT32               rdbal;
  UINT32               rdbah;
  UINT32               tx_tail;
  UINT32               tx_frames;
  UINT8                last_tx[64];
  UINT32               last_tx_len;
  UINT32               rx_fill;
} fake_e1000_t;

static fake_e1000_t g_nic;

static UINT32 nic_mmio_read32(UINT64 addr, VOID *ctx) {
  (VOID) ctx;
  return g_nic.regs[(addr - FAKE_NIC_MMIO) / 4u];
}

static VOID nic_mmio_write32(UINT64 addr, UINT32 value, VOID *ctx) {
  UINT32 off = (UINT32)(addr - FAKE_NIC_MMIO);
  (VOID) ctx;
  g_nic.regs[off / 4u] = value;
  if (off == REF_E1000_CTRL && (value & REF_E1000_CTRL_RST) != 0u) {
    g_nic.regs[REF_E1000_CTRL / 4u] &= ~REF_E1000_CTRL_RST;
  }
  if (off == REF_E1000_TDBAL)
    g_nic.tdbal = value;
  if (off == REF_E1000_TDBAH)
    g_nic.tdbah = value;
  if (off == REF_E1000_RDBAL)
    g_nic.rdbal = value;
  if (off == REF_E1000_RDBAH)
    g_nic.rdbah = value;
  if (off == REF_E1000_RDT && g_nic.rx_fill == 0u) {
    g_nic.rx_ring = (ref_e1000_rx_desc_t *)(UINTN)(((UINT64)g_nic.rdbah << 32) |
                                                   g_nic.rdbal);
    {
      UINT32               idx = (value + 1u) % REF_E1000_RING_SIZE;
      ref_e1000_rx_desc_t *d   = &g_nic.rx_ring[idx];
      UINT8               *buf = g_nic.rx_buffers + idx * REF_E1000_RX_BUF_SIZE;
      memset(buf, 0x42u, 60u);
      d->length = 60u;
      d->status = REF_E1000_RXD_STAT_DD | REF_E1000_RXD_STAT_EOP;
      d->errors = 0;
      g_nic.rx_fill++;
    }
  }
  if (off == REF_E1000_TDT && g_nic.tdbal) {
    g_nic.tx_ring              = (ref_e1000_tx_desc_t *)(UINTN)(((UINT64)g_nic.tdbah << 32) |
                                                   g_nic.tdbal);
    UINT32               idx   = (value + REF_E1000_RING_SIZE - 1u) % REF_E1000_RING_SIZE;
    ref_e1000_tx_desc_t *d     = &g_nic.tx_ring[idx];
    UINT8               *frame = (UINT8 *)(UINTN)d->buffer_addr;
    g_nic.last_tx_len          = d->length;
    if (frame && d->length <= sizeof(g_nic.last_tx)) {
      memcpy(g_nic.last_tx, frame, d->length);
    }
    d->status     = REF_E1000_TXD_STAT_DD;
    g_nic.tx_tail = value % REF_E1000_RING_SIZE;
    if (d->length != 0u)
      g_nic.tx_frames++;
  }
}

static VOID nic_no_delay(UINT32 us, VOID *ctx) {
  (VOID) us;
  (VOID) ctx;
}

int main(void) {
  ref_io_t                   io = {0};
  ref_e1000_t                nic;
  static ref_e1000_tx_desc_t tx_ring[REF_E1000_RING_SIZE];
  static ref_e1000_rx_desc_t rx_ring[REF_E1000_RING_SIZE];
  static UINT8               rx_buffers[REF_E1000_RING_SIZE * REF_E1000_RX_BUF_SIZE];
  UINT8                      frame[64], out[128];
  UINT32                     out_len = 0;

  memset(&g_nic, 0, sizeof(g_nic));
  g_nic.rx_buffers = rx_buffers;
  /* MAC 52:54:00:12:34:56, address valid */
  g_nic.regs[REF_E1000_RAL / 4u]    = 0x12005452u;
  g_nic.regs[REF_E1000_RAH / 4u]    = 0x00005634u | REF_E1000_RAH_AV;
  g_nic.regs[REF_E1000_STATUS / 4u] = REF_E1000_STATUS_LU;

  io.mmio_read32  = nic_mmio_read32;
  io.mmio_write32 = nic_mmio_write32;
  io.delay_us     = nic_no_delay;

  CHECK(ref_e1000_probe(&nic, &io, FAKE_NIC_MMIO, tx_ring, rx_ring,
                        rx_buffers) == REF_OK);
  CHECK(nic.mac[0] == 0x52u && nic.mac[1] == 0x54u && nic.mac[5] == 0x56u);
  CHECK(nic.link_up && g_nic.rx_fill == 1u);
  CHECK(g_nic.regs[REF_E1000_RCTL / 4u] & REF_E1000_RCTL_RXEN);
  CHECK(g_nic.regs[REF_E1000_TCTL / 4u] & REF_E1000_TCTL_TXEN);

  memset(frame, 0x5Au, sizeof(frame));
  CHECK(ref_e1000_tx(&nic, frame, sizeof(frame)) == REF_OK);
  CHECK(g_nic.tx_frames == 1u && g_nic.last_tx_len == sizeof(frame));
  CHECK(g_nic.last_tx[0] == 0x5Au && g_nic.last_tx[63] == 0x5Au);
  CHECK(nic.tx_packets == 1u);

  CHECK(ref_e1000_rx(&nic, out, sizeof(out), &out_len) == REF_OK);
  CHECK(out_len == 60u && nic.rx_packets == 1u && nic.rx_bytes == 60u);
  CHECK(out[0] == 0x42u && out[59] == 0x42u);
  CHECK(ref_e1000_rx(&nic, out, sizeof(out), &out_len) == REF_ERR_NODEV);
  CHECK(ref_e1000_poll_link(&nic));

  g_nic.regs[REF_E1000_ISR / 4u] = 0x01u;
  CHECK(ref_e1000_irq_ack(&nic) == 0x01u);
  CHECK(g_nic.regs[REF_E1000_IMC / 4u] == 0x01u);
  printf("net.e1000: PASS\n");
  return 0;
}
