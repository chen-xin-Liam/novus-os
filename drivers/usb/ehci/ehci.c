/**
 * Novus OS - EHCI (USB 2.0) host controller.
 *
 * Intel 7 Series/C216 EHCI (8086:1e26 / 1e2d on ThinkPad L430) and the
 * generic PCI EHCI class 0C/03/20. Polled synchronous transfers with a
 * bounded timeout. The async schedule carries control and bulk queues; the
 * periodic 1024-entry frame list carries boot-protocol HID interrupt queues.
 * High-speed devices on root ports and behind USB 2.0 hubs are enumerated.
 */

#include "ehci.h"
#include "hid_boot.h"
#include "kernel.h"
#include "cpu.h"
#include "pci.h"
#include "pmm.h"
#include "mm.h"
#include "nd_input.h"
#include "novus/block.h"
#include <stddef.h>

#if CONFIG_NOVUS_PCI

#define EHCI_MAX_HC        2u
#define EHCI_MAX_DEV       8u
#define EHCI_MAX_DISKS     4u
#define EHCI_MAX_QH        64u
#define EHCI_MAX_QTD       96u
#define EHCI_FRAME_ENTS    1024u
#define EHCI_TIMEOUT_ITERS 20000u
#define EHCI_POOL_QH_PAGES 2u
#define EHCI_POOL_QTD_PAGES 2u
#define EHCI_DATA_PAGES    2u
#define EHCI_CTL_BUF_OFF   0u
#define EHCI_CTL_DATA_OFF  64u
#define EHCI_CTL_DATA_MAX  900u
#define EHCI_BOUNCE_OFF    1024u
#define EHCI_SCRATCH_OFF   5120u
#define EHCI_SCRATCH_STRIDE 64u

/* Operational register offsets relative to cap + CAPLENGTH. */
#define E_USBCMD           0x00u
#define E_USBSTS           0x04u
#define E_USBINTR          0x08u
#define E_FRINDEX          0x0Cu
#define E_CTRLDSSEGMENT    0x10u
#define E_PERIODICLISTBASE 0x14u
#define E_ASYNCLISTADDR    0x18u
#define E_CONFIGFLAG       0x40u
#define E_PORTSC(n)        (0x44u + ((UINT32)(n) - 1u) * 4u)

#define E_CMD_RS           (1u << 0)
#define E_CMD_HCRESET      (1u << 1)
#define E_CMD_PSE          (1u << 4)
#define E_CMD_ASE          (1u << 5)
#define E_CMD_ITC(n)       (((UINT32)(n) & 0x7Fu) << 16)

#define E_STS_INT          (1u << 0)
#define E_STS_ERRINT       (1u << 1)
#define E_STS_PCD          (1u << 2)
#define E_STS_FLR          (1u << 3)
#define E_STS_HSE          (1u << 4)
#define E_STS_IAA          (1u << 5)
#define E_STS_HALT         (1u << 12)
#define E_STS_REC          (1u << 13)
#define E_STS_ASS          (1u << 15)
#define E_STS_PSS          (1u << 14)

#define E_PORT_CCS         0x00000001u
#define E_PORT_CSC         0x00000002u
#define E_PORT_PED         0x00000004u
#define E_PORT_PEDC        0x00000008u
#define E_PORT_OCC         0x00000020u
#define E_PORT_PRESET      0x00000100u
#define E_PORT_POWER       0x00001000u
#define E_PORT_OWNER       0x00002000u

/* Link pointer low bits. */
#define E_LINK_TERM        0x00000001u
#define E_LINK_QH          0x00000002u

/* QH endpoint characteristics / capabilities. */
#define QH_EPCHAR_RL(n)    (((UINT32)(n) & 0xFu) << 28)
#define QH_EPCHAR_C        (1u << 27)
#define QH_EPCHAR_MPLEN(n) (((UINT32)(n) & 0x7FFu) << 16)
#define QH_EPCHAR_H        (1u << 15)
#define QH_EPCHAR_DTC      (1u << 14)
#define QH_EPCHAR_EPS(n)   (((UINT32)(n) & 3u) << 12)
#define QH_EPCHAR_EP(n)    (((UINT32)(n) & 0xFu) << 8)
#define QH_EPCHAR_ADDR(n)  ((UINT32)(n) & 0x7Fu)
#define QH_EPCAP_SMASK(n)  ((UINT32)(n) & 0xFFu)
#define QH_EPCAP_CMASK(n)  (((UINT32)(n) & 0xFFu) << 8)
#define QH_EPCAP_HUBADDR(n) (((UINT32)(n) & 0x7Fu) << 16)
#define QH_EPCAP_PORT(n)   (((UINT32)(n) & 0x7Fu) << 23)

#define QTD_TOKEN_DTOGGLE  (1u << 31)
#define QTD_ACTIVE         (1u << 7)
#define QTD_HALT           (1u << 6)
#define QTD_DBERR          (1u << 5)
#define QTD_BABBLE         (1u << 4)
#define QTD_XACTERR        (1u << 3)
#define QTD_MISSEDUF       (1u << 2)
#define QTD_ERRORS         (QTD_HALT | QTD_DBERR | QTD_BABBLE | QTD_XACTERR | QTD_MISSEDUF)
#define QTD_CERR_3         (3u << 10)
#define QTD_PID_OUT        0u
#define QTD_PID_IN         1u
#define QTD_PID_SETUP      2u

#define USB_REQ_GET_STATUS         0x00u
#define USB_REQ_CLEAR_FEATURE      0x01u
#define USB_REQ_SET_FEATURE        0x03u
#define USB_REQ_SET_ADDRESS        0x05u
#define USB_REQ_GET_DESCRIPTOR     0x06u
#define USB_REQ_SET_CONFIGURATION  0x09u
#define USB_REQ_SET_IDLE           0x0Au
#define USB_REQ_SET_PROTOCOL       0x0Bu
#define USB_REQ_GET_MAX_LUN        0xFEu
#define USB_REQ_BOT_RESET          0xFFu

#define USB_DESC_DEVICE            0x01u
#define USB_DESC_CONFIG            0x02u
#define USB_DESC_HUB               0x29u

#define HUB_FEAT_PORT_ENABLE       1u
#define HUB_FEAT_PORT_RESET        4u
#define HUB_FEAT_PORT_POWER        8u
#define HUB_FEAT_C_PORT_CONNECTION 16u
#define HUB_FEAT_C_PORT_RESET      20u
#define HUB_PORT_CONN              0x0001u
#define HUB_PORT_ENABLE            0x0002u
#define HUB_PORT_RESET             0x0010u
#define HUB_PORT_LOWSPEED          0x0200u
#define HUB_PORT_HIGHSPEED         0x0400u

typedef struct __attribute__((aligned(32))) {
  UINT32 link;
  UINT32 epchar;
  UINT32 epcap;
  UINT32 current_qtd;
  UINT32 next_qtd;
  UINT32 altnext_qtd;
  UINT32 token;
  UINT32 bufptr[5];
  UINT32 bufptr_hi[5];
} ehci_qh_t;

typedef struct __attribute__((aligned(32))) {
  UINT32 next;
  UINT32 altnext;
  UINT32 token;
  UINT32 bufptr[5];
  UINT32 bufptr_hi[5];
} ehci_qtd_t;

typedef char ehci_qh_stride_check[(sizeof(ehci_qh_t) % 32u == 0u) ? 1 : -1];
typedef char ehci_qtd_stride_check[(sizeof(ehci_qtd_t) % 32u == 0u) ? 1 : -1];

typedef struct {
  UINT8 bus;
  UINT8 dev;
  UINT8 func;
  UINT8 nports;
  UINT8 used;
  UINT8 next_addr;
  UINTN hid_count;
  volatile UINT8 *cap;
  volatile UINT32 *op;
  UINT32 *frame;
  UINT64 frame_phys;
  UINT8 *qh_pool;
  UINT64 qh_pool_phys;
  UINT32 qh_used;
  UINT8 *qtd_pool;
  UINT64 qtd_pool_phys;
  UINT32 qtd_used;
  UINT8 *buf;
  UINT64 buf_phys;
  ehci_qh_t *ctl_qh;
  UINT64 ctl_qh_phys;
  ehci_qtd_t *ctl_qtd[3];
  UINT64 ctl_qtd_phys[3];
  ehci_qh_t *async_tail;
  ehci_qh_t *per_first;
  ehci_qh_t *per_tail;
  UINT32 per_first_phys;
} ehci_hc_t;

typedef struct {
  ehci_hc_t *hc;
  UINT8 used;
  UINT8 gone;
  UINT8 addr;
  UINT8 port;
  UINT8 kind;       /* 0 none, 1 HID keyboard, 2 HID mouse, 3 storage */
  UINT8 category;
  UINT8 iface_class;
  UINT8 iface_subclass;
  UINT8 iface_protocol;
  UINT8 dev_class;
  UINT16 vendor;
  UINT16 product;
  UINT8 iface;
  UINT8 lun;
  UINT8 ep_in;
  UINT8 ep_out;
  UINT8 toggle_in;
  UINT8 toggle_out;
  UINT8 toggle_int;
  UINT8 prev_buttons;
  UINT16 mps_in;
  UINT16 mps_out;
  UINT16 mps_int;
  UINT16 report_len;
  UINT8 src;
  ehci_qh_t *bulk_in_qh;
  ehci_qh_t *bulk_out_qh;
  ehci_qh_t *intr_qh;
  UINT64 bulk_in_qh_phys;
  UINT64 bulk_out_qh_phys;
  UINT64 intr_qh_phys;
  ehci_qtd_t *bulk_in_qtd;
  ehci_qtd_t *bulk_out_qtd;
  ehci_qtd_t *intr_qtd;
  UINT64 bulk_in_qtd_phys;
  UINT64 bulk_out_qtd_phys;
  UINT64 intr_qtd_phys;
  UINT8 *scratch;
  UINT64 scratch_phys;
  hid_boot_kbd_t kbd;
} ehci_dev_t;

typedef struct {
  ehci_dev_t *dev;
  blkdev_t blk;
  char name[8];
  UINT8 lun;
} ehci_disk_t;

static ehci_hc_t g_hc[EHCI_MAX_HC];
static ehci_dev_t g_dev[EHCI_MAX_DEV];
static ehci_disk_t g_disk[EHCI_MAX_DISKS];
static UINTN g_ndev;
static UINTN g_ndisks;

static inline UINT32 erd(volatile UINT8 *base, UINT32 off) {
  return *(volatile UINT32 *)(base + off);
}

static inline UINT16 erd16(volatile UINT8 *base, UINT32 off) {
  return *(volatile UINT16 *)(base + off);
}

static inline void ewr(volatile UINT8 *base, UINT32 off, UINT32 val) {
  *(volatile UINT32 *)(base + off) = val;
  __sync_synchronize();
}

static void edelay(UINT32 us) { cpu_delay_us(us); }

static void *ehci_dma_pages(UINT32 pages, UINT64 *phys) {
  void *p = pmm_alloc_contig(pages);

  if (p == NULL) {
    return NULL;
  }
  *phys = (UINT64)(UINTN)p;
  if (*phys == 0u || (*phys + (UINT64)pages * 4096u) > 0x100000000ULL ||
      (*phys + (UINT64)pages * 4096u) > mm_ram_top()) {
    kputs("[USB] ehci DMA out of range\n");
    pmm_free_contig(p, pages);
    *phys = 0u;
    return NULL;
  }
  memset(phys_to_virt(*phys), 0, (UINTN)pages * 4096u);
  return phys_to_virt(*phys);
}

static ehci_qh_t *ehci_qh_alloc(ehci_hc_t *hc, UINT64 *phys) {
  ehci_qh_t *q;

  if (hc->qh_used >= EHCI_MAX_QH) {
    return NULL;
  }
  q = (ehci_qh_t *)((UINT8 *)hc->qh_pool + (UINTN)hc->qh_used * sizeof(ehci_qh_t));
  *phys = hc->qh_pool_phys + (UINT64)hc->qh_used * sizeof(ehci_qh_t);
  hc->qh_used++;
  memset(q, 0, sizeof(*q));
  q->link = E_LINK_TERM;
  q->next_qtd = E_LINK_TERM;
  q->altnext_qtd = E_LINK_TERM;
  return q;
}

static ehci_qtd_t *ehci_qtd_alloc(ehci_hc_t *hc, UINT64 *phys) {
  ehci_qtd_t *q;

  if (hc->qtd_used >= EHCI_MAX_QTD) {
    return NULL;
  }
  q = (ehci_qtd_t *)((UINT8 *)hc->qtd_pool +
                     (UINTN)hc->qtd_used * sizeof(ehci_qtd_t));
  *phys = hc->qtd_pool_phys + (UINT64)hc->qtd_used * sizeof(ehci_qtd_t);
  hc->qtd_used++;
  memset(q, 0, sizeof(*q));
  q->next = E_LINK_TERM;
  q->altnext = E_LINK_TERM;
  return q;
}

static UINT32 ehci_qh_epchar(UINT8 addr, UINT8 ep, UINT8 eps, UINT16 mps,
                             int control, int head) {
  UINT32 v = QH_EPCHAR_ADDR(addr) | QH_EPCHAR_EP(ep) | QH_EPCHAR_EPS(eps) |
             QH_EPCHAR_DTC | QH_EPCHAR_MPLEN(mps);

  if (control) {
    v |= QH_EPCHAR_C;
  }
  if (head) {
    v |= QH_EPCHAR_H;
  }
  return v;
}

static int ehci_qtd_buffers(ehci_qtd_t *q, UINT64 phys, UINT32 len) {
  UINT32 i;
  UINT64 off;
  UINT64 page;
  UINT64 total;
  UINT32 pages;

  for (i = 0; i < 5u; i++) {
    q->bufptr[i] = 0u;
    q->bufptr_hi[i] = 0u;
  }
  if (len == 0u) {
    return 0;
  }
  off = phys & 0xFFFu;
  page = phys & ~0xFFFULL;
  total = off + (UINT64)len;
  if (total > 5u * 4096u) {
    return -1;
  }
  pages = (UINT32)((total + 4095u) / 4096u);
  for (i = 0; i < pages; i++) {
    UINT64 p = page + (UINT64)i * 4096u;

    if (p + 4096u > 0x100000000ULL) {
      return -1;
    }
    q->bufptr[i] = (UINT32)p | ((i == 0u) ? (UINT32)off : 0u);
  }
  return 0;
}

static int ehci_qtd_build(ehci_qtd_t *q, UINT8 pid, UINT8 toggle,
                          UINT32 len, UINT64 phys) {
  memset(q, 0, sizeof(*q));
  q->next = E_LINK_TERM;
  q->altnext = E_LINK_TERM;
  if (ehci_qtd_buffers(q, phys, len) != 0) {
    return -1;
  }
  q->token = ((UINT32)pid << 8) | ((len & 0x7FFFu) << 16) |
             QTD_CERR_3 | QTD_ACTIVE |
             ((toggle != 0u) ? QTD_TOKEN_DTOGGLE : 0u);
  return 0;
}

static void ehci_qh_idle(ehci_qh_t *qh) {
  qh->current_qtd = 0u;
  qh->next_qtd = E_LINK_TERM;
  qh->altnext_qtd = E_LINK_TERM;
  qh->token = 0u;
  __sync_synchronize();
}

static void ehci_qh_start(ehci_qh_t *qh, UINT32 epchar, UINT32 epcap,
                          UINT64 qtd_phys) {
  qh->epchar = epchar;
  qh->epcap = epcap;
  qh->current_qtd = 0u;
  qh->next_qtd = (UINT32)qtd_phys;
  qh->altnext_qtd = E_LINK_TERM;
  qh->token = 0u;
  memset(qh->bufptr, 0, sizeof(qh->bufptr));
  memset(qh->bufptr_hi, 0, sizeof(qh->bufptr_hi));
  __sync_synchronize();
}

static void ehci_add_async_qh(ehci_hc_t *hc, ehci_qh_t *qh, UINT64 qh_phys) {
  qh->link = (UINT32)(hc->ctl_qh_phys | E_LINK_QH);
  hc->async_tail->link = (UINT32)(qh_phys | E_LINK_QH);
  hc->async_tail = qh;
  __sync_synchronize();
}

static UINT32 ehci_read_token(const ehci_qtd_t *q) {
  return *(volatile UINT32 *)(void *)&((ehci_qtd_t *)q)->token;
}

static UINT16 ehci_actual_in(const ehci_qtd_t *q, UINT32 len) {
  UINT32 remaining = (ehci_read_token(q) >> 16) & 0x7FFFu;

  if (remaining > len) {
    remaining = len;
  }
  return (UINT16)(len - remaining);
}

static int ehci_wait(ehci_qh_t *qh, ehci_qtd_t **qtds, UINT32 n,
                     UINT32 last_idx) {
  UINT32 i;
  UINT32 j;

  for (i = 0; i < EHCI_TIMEOUT_ITERS; i++) {
    UINT32 tok = ehci_read_token(qtds[last_idx]);

    if ((tok & QTD_ACTIVE) == 0u) {
      ehci_qh_idle(qh);
      for (j = 0; j < n; j++) {
        if ((ehci_read_token(qtds[j]) & QTD_ERRORS) != 0u) {
          return -2;
        }
      }
      return 0;
    }
    for (j = 0; j < n; j++) {
      if (j != last_idx && (ehci_read_token(qtds[j]) & (QTD_HALT | QTD_DBERR |
                                                        QTD_BABBLE |
                                                        QTD_XACTERR)) != 0u) {
        ehci_qh_idle(qh);
        return -2;
      }
    }
    edelay(20u);
  }
  ehci_qh_idle(qh);
  return -1;
}

/* ---- control transfers ------------------------------------------------- */

static int ehci_control(ehci_hc_t *hc, UINT8 addr, const UINT8 setup[8],
                        UINT8 *data, UINT16 len, int dir_in,
                        UINT16 *actual_out) {
  ehci_qtd_t *q0 = hc->ctl_qtd[0];
  ehci_qtd_t *q1 = hc->ctl_qtd[1];
  ehci_qtd_t *q2 = hc->ctl_qtd[2];
  ehci_qtd_t *list[3];
  UINT32 epchar;
  UINT32 n = 0u;
  UINT32 last;
  int rc;

  if (len > EHCI_CTL_DATA_MAX) {
    return -1;
  }
  memcpy(hc->buf + EHCI_CTL_BUF_OFF, setup, 8u);
  if (dir_in == 0 && len != 0u && data != NULL) {
    memcpy(hc->buf + EHCI_CTL_DATA_OFF, data, len);
  }
  if (ehci_qtd_build(q0, QTD_PID_SETUP, 0u, 8u,
                     hc->buf_phys + EHCI_CTL_BUF_OFF) != 0) {
    return -1;
  }
  list[n++] = q0;
  if (len != 0u) {
    if (ehci_qtd_build(q1, dir_in ? QTD_PID_IN : QTD_PID_OUT, 1u, len,
                       hc->buf_phys + EHCI_CTL_DATA_OFF) != 0) {
      return -1;
    }
    q0->next = (UINT32)hc->ctl_qtd_phys[1];
    list[n++] = q1;
  }
  if (ehci_qtd_build(q2, dir_in ? QTD_PID_OUT : QTD_PID_IN, 1u, 0u, 0u) != 0) {
    return -1;
  }
  if (len != 0u) {
    q1->next = (UINT32)hc->ctl_qtd_phys[2];
  } else {
    q0->next = (UINT32)hc->ctl_qtd_phys[2];
  }
  list[n++] = q2;
  last = n - 1u;

  epchar = ehci_qh_epchar(addr, 0u, 2u, 64u, 1, 1);
  ehci_qh_start(hc->ctl_qh, epchar, 0u, hc->ctl_qtd_phys[0]);
  rc = ehci_wait(hc->ctl_qh, list, n, last);
  if (rc != 0) {
    kputs("[USB] ehci control failed addr=");
    kputs_hex(addr);
    kputs(" req=");
    kputs_hex(setup[1]);
    kputs(" rc=");
    kputs_hex((UINT64)(INT64)rc);
    kputs(" tok=");
    kputs_hex(ehci_read_token(q2));
    kputs("\n");
    return -1;
  }
  if (dir_in != 0) {
    UINT16 got = (len != 0u) ? ehci_actual_in(q1, len) : 0u;

    if (data != NULL && got != 0u) {
      memcpy(data, hc->buf + EHCI_CTL_DATA_OFF, got);
    }
    if (actual_out != NULL) {
      *actual_out = got;
    }
  } else if (actual_out != NULL) {
    *actual_out = len;
  }
  return 0;
}

static void ehci_setup_req(UINT8 setup[8], UINT8 type, UINT8 req, UINT16 val,
                           UINT16 idx, UINT16 len) {
  memset(setup, 0, 8u);
  setup[0] = type;
  setup[1] = req;
  setup[2] = (UINT8)(val & 0xFFu);
  setup[3] = (UINT8)(val >> 8);
  setup[4] = (UINT8)(idx & 0xFFu);
  setup[5] = (UINT8)(idx >> 8);
  setup[6] = (UINT8)(len & 0xFFu);
  setup[7] = (UINT8)(len >> 8);
}

static int ehci_get_descriptor(ehci_hc_t *hc, UINT8 addr, UINT8 type,
                               UINT8 index, UINT16 len, UINT8 *out) {
  UINT8 setup[8];
  UINT16 act = 0;

  ehci_setup_req(setup, 0x80u, USB_REQ_GET_DESCRIPTOR,
                 (UINT16)(((UINT16)type << 8) | index), 0u, len);
  return ehci_control(hc, addr, setup, out, len, 1, &act);
}

static int ehci_set_address(ehci_hc_t *hc, UINT8 addr) {
  UINT8 setup[8];

  ehci_setup_req(setup, 0x00u, USB_REQ_SET_ADDRESS, addr, 0u, 0u);
  return ehci_control(hc, 0u, setup, NULL, 0u, 0, NULL);
}

static int ehci_set_configuration(ehci_hc_t *hc, UINT8 addr, UINT8 cfg) {
  UINT8 setup[8];

  ehci_setup_req(setup, 0x00u, USB_REQ_SET_CONFIGURATION, cfg, 0u, 0u);
  return ehci_control(hc, addr, setup, NULL, 0u, 0, NULL);
}

/* ---- bulk / interrupt transfers --------------------------------------- */

static int ehci_bulk_xfer(ehci_dev_t *d, int in, UINT64 phys, UINT32 len,
                          UINT16 *actual) {
  ehci_qh_t *qh = in ? d->bulk_in_qh : d->bulk_out_qh;
  ehci_qtd_t *qtd = in ? d->bulk_in_qtd : d->bulk_out_qtd;
  UINT64 qtd_phys = in ? d->bulk_in_qtd_phys : d->bulk_out_qtd_phys;
  UINT8 ep = in ? d->ep_in : d->ep_out;
  UINT16 mps = in ? d->mps_in : d->mps_out;
  UINT8 toggle = in ? d->toggle_in : d->toggle_out;
  UINT32 epchar;
  ehci_qtd_t *list[1];
  int rc;

  if (qh == NULL || qtd == NULL) {
    return -1;
  }
  if (ehci_qtd_build(qtd, in ? QTD_PID_IN : QTD_PID_OUT, toggle, len,
                     phys) != 0) {
    return -1;
  }
  epchar = ehci_qh_epchar(d->addr, ep, 2u, mps, 0, 0);
  ehci_qh_start(qh, epchar, 0u, qtd_phys);
  list[0] = qtd;
  rc = ehci_wait(qh, list, 1u, 0u);
  if (rc != 0) {
    return -1;
  }
  if (in) {
    UINT16 got = ehci_actual_in(qtd, len);
    if (actual != NULL) {
      *actual = got;
    }
    d->toggle_in ^= 1u;
  } else {
    if (actual != NULL) {
      *actual = (UINT16)len;
    }
    d->toggle_out ^= 1u;
  }
  return 0;
}

static int ehci_intr_arm(ehci_dev_t *d) {
  UINT32 epchar;

  if (d->intr_qh == NULL || d->intr_qtd == NULL || d->report_len == 0u) {
    return -1;
  }
  if (ehci_qtd_build(d->intr_qtd, QTD_PID_IN, d->toggle_int, d->report_len,
                     d->scratch_phys) != 0) {
    return -1;
  }
  epchar = ehci_qh_epchar(d->addr, 0u, 2u, d->mps_int, 0, 0);
  /* Endpoint number is in the hardware epchar; the HID interrupt endpoint
   * number is stored in ep_in for the EHCI path. */
  epchar &= ~QH_EPCHAR_EP(0xFu);
  epchar |= QH_EPCHAR_EP(d->ep_in);
  ehci_qh_start(d->intr_qh, epchar, QH_EPCAP_SMASK(0x01u),
                d->intr_qtd_phys);
  return 0;
}

/* ---- USB mass-storage Bulk-Only Transport ----------------------------- */

static int ehci_bot_cmd(ehci_dev_t *d, const UINT8 *cb, UINT8 cb_len,
                        int data_in, UINT32 data_len) {
  UINT8 *cbw = d->scratch;
  UINT16 act = 0;
  UINT32 seq = 0x12345678u;
  static UINT32 tag = 1u;
  memset(cbw, 0, 32u);
  d->toggle_out = 0u;
  d->toggle_in = 0u;
  cbw[0] = 0x55u; cbw[1] = 0x53u; cbw[2] = 0x42u; cbw[3] = 0x43u;
  tag++;
  cbw[4] = (UINT8)tag; cbw[5] = (UINT8)(tag >> 8);
  cbw[6] = (UINT8)(tag >> 16); cbw[7] = (UINT8)(tag >> 24);
  seq = data_len;
  cbw[8] = (UINT8)seq; cbw[9] = (UINT8)(seq >> 8);
  cbw[10] = (UINT8)(seq >> 16); cbw[11] = (UINT8)(seq >> 24);
  cbw[12] = data_in ? 0x80u : 0x00u;
  cbw[13] = d->lun;
  cbw[14] = cb_len;
  memcpy(cbw + 15u, cb, cb_len);
  if (ehci_bulk_xfer(d, 0, d->scratch_phys, 31u, &act) != 0 || act != 31u) {
    return -1;
  }
  if (data_len != 0u) {
    if (data_in) {
      d->toggle_in = 1u;
    } else {
      d->toggle_out = 1u;
    }
    if (ehci_bulk_xfer(d, data_in, d->hc->buf_phys + EHCI_BOUNCE_OFF,
                       data_len, &act) != 0 || act != data_len) {
      return -1;
    }
  }
  /* CSW into a separate 13-byte area right after the CBW. */
  d->toggle_in = 0u;
  if (ehci_bulk_xfer(d, 1, d->scratch_phys + 32u, 13u, &act) != 0 ||
      act != 13u) {
    return -1;
  }
  if (d->scratch[32] != 0x55u || d->scratch[33] != 0x53u ||
      d->scratch[34] != 0x42u || d->scratch[35] != 0x53u) {
    return -1;
  }
  if (d->scratch[44] != 0u) {
    return -1;
  }
  return 0;
}

static int ehci_disk_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  ehci_disk_t *disk = (ehci_disk_t *)ctx;
  ehci_dev_t *d = disk->dev;
  UINT8 *out = (UINT8 *)buf;
  UINT8 cb[16];

  if (d == NULL || d->used == 0u || sector + count > disk->blk.sector_count) {
    return -1;
  }
  while (count != 0u) {
    memset(cb, 0, sizeof(cb));
    if (sector < 0x100000000ULL) {
      cb[0] = 0x28u; /* READ(10) */
      cb[2] = (UINT8)(sector >> 24); cb[3] = (UINT8)(sector >> 16);
      cb[4] = (UINT8)(sector >> 8);  cb[5] = (UINT8)sector;
      cb[8] = 1u;
      if (ehci_bot_cmd(d, cb, 10u, 1, 512u) != 0) {
        return -1;
      }
      memcpy(out, d->hc->buf + EHCI_BOUNCE_OFF, 512u);
    } else {
      cb[0] = 0x88u; /* READ(16) */
      cb[2] = (UINT8)(sector >> 56); cb[3] = (UINT8)(sector >> 48);
      cb[4] = (UINT8)(sector >> 40); cb[5] = (UINT8)(sector >> 32);
      cb[6] = (UINT8)(sector >> 24); cb[7] = (UINT8)(sector >> 16);
      cb[8] = (UINT8)(sector >> 8);  cb[9] = (UINT8)sector;
      cb[13] = 1u;
      if (ehci_bot_cmd(d, cb, 16u, 1, 512u) != 0) {
        return -1;
      }
      memcpy(out, d->hc->buf + EHCI_BOUNCE_OFF, 512u);
    }
    out += 512u;
    sector++;
    count--;
  }
  return 0;
}

static int ehci_disk_write(void *ctx, UINT64 sector, UINTN count,
                           const void *buf) {
  ehci_disk_t *disk = (ehci_disk_t *)ctx;
  ehci_dev_t *d = disk->dev;
  const UINT8 *in = (const UINT8 *)buf;
  UINT8 cb[16];

  if (d == NULL || d->used == 0u || sector + count > disk->blk.sector_count) {
    return -1;
  }
  while (count != 0u) {
    memset(cb, 0, sizeof(cb));
    memcpy(d->hc->buf + EHCI_BOUNCE_OFF, in, 512u);
    if (sector < 0x100000000ULL) {
      cb[0] = 0x2Au; /* WRITE(10) */
      cb[2] = (UINT8)(sector >> 24); cb[3] = (UINT8)(sector >> 16);
      cb[4] = (UINT8)(sector >> 8);  cb[5] = (UINT8)sector;
      cb[8] = 1u;
      if (ehci_bot_cmd(d, cb, 10u, 0, 512u) != 0) {
        return -1;
      }
    } else {
      cb[0] = 0x8Au; /* WRITE(16) */
      cb[2] = (UINT8)(sector >> 56); cb[3] = (UINT8)(sector >> 48);
      cb[4] = (UINT8)(sector >> 40); cb[5] = (UINT8)(sector >> 32);
      cb[6] = (UINT8)(sector >> 24); cb[7] = (UINT8)(sector >> 16);
      cb[8] = (UINT8)(sector >> 8);  cb[9] = (UINT8)sector;
      cb[13] = 1u;
      if (ehci_bot_cmd(d, cb, 16u, 0, 512u) != 0) {
        return -1;
      }
    }
    in += 512u;
    sector++;
    count--;
  }
  return 0;
}

static int ehci_disk_flush(void *ctx) {
  ehci_disk_t *disk = (ehci_disk_t *)ctx;
  UINT8 cb[10];

  memset(cb, 0, sizeof(cb));
  cb[0] = 0x35u; /* SYNCHRONIZE CACHE(10) */
  return ehci_bot_cmd(disk->dev, cb, 10u, 0, 0u);
}

static int ehci_get_max_lun(ehci_dev_t *d) {
  UINT8 setup[8];
  UINT8 out[1];
  UINT16 act = 0;

  ehci_setup_req(setup, 0xA1u, USB_REQ_GET_MAX_LUN, 0u, d->iface, 1u);
  if (ehci_control(d->hc, d->addr, setup, out, 1u, 1, &act) == 0) {
    return out[0];
  }
  return 0;
}

static int ehci_read_capacity(ehci_dev_t *d, UINT64 *sectors,
                              UINT32 *block_size) {
  UINT8 cb[10];
  UINT8 *b = d->hc->buf + EHCI_BOUNCE_OFF;
  UINT64 last;
  UINT32 bs;

  memset(cb, 0, sizeof(cb));
  cb[0] = 0x25u; /* READ CAPACITY(10) */
  if (ehci_bot_cmd(d, cb, 10u, 1, 8u) != 0) {
    return -1;
  }
  last = ((UINT64)b[0] << 24) | ((UINT64)b[1] << 16) |
         ((UINT64)b[2] << 8) | (UINT64)b[3];
  bs = ((UINT32)b[4] << 24) | ((UINT32)b[5] << 16) |
       ((UINT32)b[6] << 8) | (UINT32)b[7];
  if (bs < 512u || (bs % 512u) != 0u) {
    return -1;
  }
  *sectors = (last + 1u) * (UINT64)(bs / 512u);
  *block_size = bs;
  return 0;
}

/* ---- descriptor parsing ------------------------------------------------ */

typedef struct {
  UINT8 kind;       /* 0 none, 1 HID boot, 2 storage, 3 hub, 4 serial, 5 other */
  UINT8 iface;
  UINT8 lun;
  UINT8 ep_in;
  UINT8 ep_out;
  UINT8 ep_int;
  UINT8 proto;
  UINT16 mps_in;
  UINT16 mps_out;
  UINT16 mps_int;
  UINT8 interval;
  UINT8 category;
  UINT8 serial_kind;
  UINT8 dev_class;
  UINT8 dev_subclass;
  UINT8 dev_protocol;
  UINT8 iface_class;
  UINT8 iface_subclass;
  UINT8 iface_protocol;
  UINT16 vendor;
  UINT16 product;
} ehci_cfg_t;

static void ehci_parse_config(const UINT8 *cfg, UINT32 len,
                              const UINT8 *devdesc, ehci_cfg_t *out) {
  usb_class_info_t ci;

  memset(out, 0, sizeof(*out));
  memset(&ci, 0, sizeof(ci));
  if (devdesc != NULL) {
    usb_class_parse_device(devdesc, 18u, &ci);
  }
  usb_class_parse_config(cfg, len, &ci);
  out->category = ci.category;
  out->vendor = ci.vendor;
  out->product = ci.product;
  out->dev_class = ci.device_class;
  out->dev_subclass = ci.device_subclass;
  out->dev_protocol = ci.device_protocol;
  out->iface_class = ci.iface_class;
  out->iface_subclass = ci.iface_subclass;
  out->iface_protocol = ci.iface_protocol;
  out->iface = ci.iface_num;

  if (ci.category == USB_CAT_STORAGE && ci.has_storage != 0u &&
      ci.storage_ep_in != 0u && ci.storage_ep_out != 0u) {
    out->kind = 2u;
    out->iface = ci.storage_iface;
    out->ep_in = ci.storage_ep_in;
    out->ep_out = ci.storage_ep_out;
    out->mps_in = ci.storage_mps_in;
    out->mps_out = ci.storage_mps_out;
    return;
  }
  if (ci.category == USB_CAT_SERIAL && ci.has_serial != 0u) {
    out->kind = 4u;
    out->serial_kind = ci.serial_kind;
    out->iface = (ci.serial_kind == USB_SERIAL_CDC_ACM) ?
                 ci.serial_iface_comm : ci.iface_num;
    out->ep_in = ci.serial_ep_in;
    out->ep_out = ci.serial_ep_out;
    out->ep_int = ci.serial_ep_int;
    out->mps_in = ci.serial_mps_in;
    out->mps_out = ci.serial_mps_out;
    out->mps_int = ci.serial_mps_int;
    out->interval = ci.serial_interval;
    return;
  }
  if (ci.category == USB_CAT_HID && ci.hid_count != 0u &&
      ci.hid_ep_in != 0u) {
    if (ci.hid_subclass == 1u &&
        (ci.hid_protocol == 1u || ci.hid_protocol == 2u)) {
      out->kind = 1u;
      out->iface = ci.hid_iface;
      out->ep_int = ci.hid_ep_in;
      out->mps_int = ci.hid_mps;
      out->proto = ci.hid_protocol;
      out->interval = ci.hid_interval;
    } else {
      out->kind = 5u;
      out->iface = ci.hid_iface;
    }
    return;
  }
  if (ci.category == USB_CAT_HUB && ci.has_hub != 0u) {
    out->kind = 3u;
    out->iface = ci.hub_iface;
    return;
  }
  out->kind = 5u;
}

/* ---- HID / storage attach --------------------------------------------- */

static int ehci_kbd_set_report(void *ctx, UINT8 value) {
  ehci_dev_t *d = (ehci_dev_t *)ctx;
  UINT8 setup[8];
  UINT16 act = 0;

  ehci_setup_req(setup, 0x21u, 0x09u, 0x0200u, d->iface, 1u);
  return ehci_control(d->hc, d->addr, setup, &value, 1u, 0, &act);
}

static ehci_dev_t *ehci_dev_alloc(ehci_hc_t *hc) {
  UINTN i;

  for (i = 0; i < EHCI_MAX_DEV; i++) {
    if (!g_dev[i].used) {
      memset(&g_dev[i], 0, sizeof(g_dev[i]));
      g_dev[i].hc = hc;
      g_dev[i].scratch = hc->buf + EHCI_SCRATCH_OFF +
                         (UINTN)i * EHCI_SCRATCH_STRIDE;
      g_dev[i].scratch_phys = hc->buf_phys + EHCI_SCRATCH_OFF +
                              (UINT64)i * EHCI_SCRATCH_STRIDE;
      return &g_dev[i];
    }
  }
  return NULL;
}

static int ehci_attach_hid(ehci_hc_t *hc, UINT8 addr, UINT8 proto,
                           const ehci_cfg_t *c) {
  ehci_dev_t *d = ehci_dev_alloc(hc);
  UINT8 setup[8];

  if (d == NULL) {
    return -1;
  }
  d->addr = addr;
  d->kind = (proto == 1u) ? 1u : 2u;
  d->iface = c->iface;
  d->category = c->category;
  d->iface_class = c->iface_class;
  d->iface_subclass = c->iface_subclass;
  d->iface_protocol = c->iface_protocol;
  d->dev_class = c->dev_class;
  d->vendor = c->vendor;
  d->product = c->product;
  d->ep_in = c->ep_int;
  d->mps_int = c->mps_int;
  d->report_len = (proto == 1u) ? 8u : 3u;
  d->src = (UINT8)(ND_INPUT_SRC_USB + 8u + (hc->hid_count & 7u));
  d->intr_qh = ehci_qh_alloc(hc, &d->intr_qh_phys);
  d->intr_qtd = ehci_qtd_alloc(hc, &d->intr_qtd_phys);
  if (d->intr_qh == NULL || d->intr_qtd == NULL) {
    return -1;
  }
  if (ehci_set_configuration(hc, addr, 1u) != 0) {
    return -1;
  }
  ehci_setup_req(setup, 0x21u, USB_REQ_SET_PROTOCOL, 0u, d->iface, 0u);
  (void)ehci_control(hc, addr, setup, NULL, 0u, 0, NULL);
  ehci_setup_req(setup, 0x21u, USB_REQ_SET_IDLE, 0u, d->iface, 0u);
  (void)ehci_control(hc, addr, setup, NULL, 0u, 0, NULL);

  d->intr_qh->link = E_LINK_TERM;
  if (hc->per_first == NULL) {
    UINT32 k;

    hc->per_first = d->intr_qh;
    hc->per_tail = d->intr_qh;
    hc->per_first_phys = (UINT32)d->intr_qh_phys;
    for (k = 0; k < EHCI_FRAME_ENTS; k++) {
      hc->frame[k] = hc->per_first_phys | E_LINK_QH;
    }
    __sync_synchronize();
  } else {
    hc->per_tail->link = (UINT32)(d->intr_qh_phys | E_LINK_QH);
    hc->per_tail = d->intr_qh;
    __sync_synchronize();
  }
  d->toggle_int = 0u;
  (void)ehci_intr_arm(d);
  hid_boot_kbd_init(&d->kbd, d, ehci_kbd_set_report);
  d->used = 1u;
  g_ndev++;
  hc->hid_count++;
  kputs("[USB] ehci HID addr=");
  kputs_hex(addr);
  kputs(" proto=");
  kputs_hex(proto);
  kputs("\n");
  return 0;
}

static int ehci_attach_storage(ehci_hc_t *hc, UINT8 addr, const ehci_cfg_t *c) {
  ehci_dev_t *d = ehci_dev_alloc(hc);
  ehci_disk_t *disk;
  UINT64 sectors = 0u;
  UINT32 bs = 0u;
  int lun;

  if (d == NULL) {
    return -1;
  }
  d->addr = addr;
  d->iface = c->iface;
  d->ep_in = c->ep_in;
  d->ep_out = c->ep_out;
  d->mps_in = c->mps_in;
  d->mps_out = c->mps_out;
  d->kind = 3u;
  d->category = c->category;
  d->iface_class = c->iface_class;
  d->iface_subclass = c->iface_subclass;
  d->iface_protocol = c->iface_protocol;
  d->dev_class = c->dev_class;
  d->vendor = c->vendor;
  d->product = c->product;
  if (ehci_set_configuration(hc, addr, 1u) != 0) {
    return -1;
  }
  d->bulk_in_qh = ehci_qh_alloc(hc, &d->bulk_in_qh_phys);
  d->bulk_out_qh = ehci_qh_alloc(hc, &d->bulk_out_qh_phys);
  d->bulk_in_qtd = ehci_qtd_alloc(hc, &d->bulk_in_qtd_phys);
  d->bulk_out_qtd = ehci_qtd_alloc(hc, &d->bulk_out_qtd_phys);
  if (d->bulk_in_qh == NULL || d->bulk_out_qh == NULL ||
      d->bulk_in_qtd == NULL || d->bulk_out_qtd == NULL) {
    return -1;
  }
  ehci_add_async_qh(hc, d->bulk_in_qh, d->bulk_in_qh_phys);
  ehci_add_async_qh(hc, d->bulk_out_qh, d->bulk_out_qh_phys);
  d->used = 1u;
  d->lun = 0u;
  lun = ehci_get_max_lun(d);
  if (lun < 0 || lun > 0) {
    /* one LUN in this build; LUN 0 is enough for SD/UDISK */
    lun = 0;
  }
  d->toggle_in = 0u;
  d->toggle_out = 0u;
  if (ehci_read_capacity(d, &sectors, &bs) != 0) {
    kputs("[USB] ehci storage capacity failed\n");
    d->used = 0u;
    return -1;
  }
  if (g_ndisks >= EHCI_MAX_DISKS) {
    d->used = 0u;
    return -1;
  }
  disk = &g_disk[g_ndisks];
  memset(disk, 0, sizeof(*disk));
  disk->dev = d;
  disk->lun = (UINT8)lun;
  disk->name[0] = 'u'; disk->name[1] = 's'; disk->name[2] = 'b';
  disk->name[3] = (char)('0' + (g_ndisks / 10u));
  disk->name[4] = (char)('0' + (g_ndisks % 10u));
  disk->name[5] = '\0';
  disk->blk.name = disk->name;
  disk->blk.sector_count = sectors;
  disk->blk.block_size = bs;
  disk->blk.flags = BLKDEV_FLAG_REMOVABLE;
  disk->blk.ctx = disk;
  disk->blk.read = ehci_disk_read;
  disk->blk.write = ehci_disk_write;
  disk->blk.flush = ehci_disk_flush;
  if (blkdev_register(&disk->blk) == 0) {
    g_ndisks++;
    kputs("[USB] ehci disk ");
    kputs(disk->name);
    kputs(" sectors=");
    kputs_hex(sectors);
    kputs("\n");
  }
  (void)bs;
  return 0;
}

/* ---- hub support ------------------------------------------------------- */

static int ehci_hub_req(ehci_hc_t *hc, UINT8 addr, UINT8 bm, UINT8 req,
                        UINT16 val, UINT16 idx, UINT8 *buf, UINT16 len) {
  UINT8 setup[8];
  UINT16 act = 0;

  ehci_setup_req(setup, bm, req, val, idx, len);
  return ehci_control(hc, addr, setup, buf, len, (bm & 0x80u) != 0u, &act);
}

static UINT32 ehci_hub_port_status(ehci_hc_t *hc, UINT8 addr, UINT32 port) {
  UINT8 st[4];

  memset(st, 0, sizeof(st));
  if (ehci_hub_req(hc, addr, 0xA3u, USB_REQ_GET_STATUS, 0u,
                   (UINT16)port, st, 4u) != 0) {
    return 0xFFFFFFFFu;
  }
  return (UINT32)st[0] | ((UINT32)st[1] << 8) |
         ((UINT32)st[2] << 16) | ((UINT32)st[3] << 24);
}

static int ehci_hub_port_reset(ehci_hc_t *hc, UINT8 addr, UINT32 port,
                               UINT32 *status_out) {
  UINT32 st;
  UINT32 i;

  (void)ehci_hub_req(hc, addr, 0x23u, USB_REQ_SET_FEATURE,
                     (UINT16)HUB_FEAT_PORT_POWER, (UINT16)port, NULL, 0u);
  edelay(20000u);
  st = ehci_hub_port_status(hc, addr, port);
  if (st == 0xFFFFFFFFu || (st & HUB_PORT_CONN) == 0u) {
    return -1;
  }
  (void)ehci_hub_req(hc, addr, 0x23u, USB_REQ_SET_FEATURE,
                     (UINT16)HUB_FEAT_PORT_RESET, (UINT16)port, NULL, 0u);
  for (i = 0u; i < 20u; i++) {
    edelay(20000u);
    st = ehci_hub_port_status(hc, addr, port);
    if (st == 0xFFFFFFFFu) {
      return -1;
    }
    if ((st & HUB_PORT_RESET) == 0u && (st & HUB_PORT_ENABLE) != 0u) {
      break;
    }
  }
  (void)ehci_hub_req(hc, addr, 0x23u, USB_REQ_CLEAR_FEATURE,
                     (UINT16)HUB_FEAT_C_PORT_RESET, (UINT16)port, NULL, 0u);
  (void)ehci_hub_req(hc, addr, 0x23u, USB_REQ_CLEAR_FEATURE,
                     (UINT16)HUB_FEAT_C_PORT_CONNECTION, (UINT16)port, NULL, 0u);
  edelay(10000u);
  if (status_out != NULL) {
    *status_out = st;
  }
  return ((st & HUB_PORT_CONN) != 0u && (st & HUB_PORT_ENABLE) != 0u) ? 0 : -1;
}

static void ehci_enumerate_port(ehci_hc_t *hc, UINT8 port, UINT32 depth);

static void ehci_hub_walk(ehci_hc_t *hc, UINT8 hub_addr, UINT32 depth) {
  UINT8 desc[8];
  UINT32 nports;
  UINT32 p;

  if (depth > 2u) {
    return;
  }
  memset(desc, 0, sizeof(desc));
  if (ehci_hub_req(hc, hub_addr, 0xA0u, USB_REQ_GET_DESCRIPTOR,
                   (UINT16)(USB_DESC_HUB << 8), 0u, desc, 8u) != 0) {
    kputs("[USB] ehci hub descriptor failed addr=");
    kputs_hex(hub_addr);
    kputs("\n");
    return;
  }
  nports = desc[2];
  if (nports == 0u || nports > 15u) {
    nports = 4u;
  }
  kputs("[USB] ehci hub addr=");
  kputs_hex(hub_addr);
  kputs(" ports=");
  kputs_dec(nports);
  kputs("\n");
  for (p = 1u; p <= nports; p++) {
    UINT32 st = 0u;

    if (ehci_hub_port_reset(hc, hub_addr, p, &st) != 0) {
      continue;
    }
    if ((st & HUB_PORT_HIGHSPEED) == 0u) {
      kputs("[USB] ehci hub port ");
      kputs_dec(p);
      kputs(" full/low-speed (split TT not enabled)\n");
      continue;
    }
    kputs("[USB] ehci hub port ");
    kputs_dec(p);
    kputs(" high-speed device\n");
    ehci_enumerate_port(hc, (UINT8)p, depth + 1u);
  }
}

/* ---- enumeration ------------------------------------------------------- */

static void ehci_enumerate_port(ehci_hc_t *hc, UINT8 port, UINT32 depth) {
  UINT8 devdesc[18];
  UINT8 cfg9[9];
  UINT8 cfg[512];
  UINT16 act = 0u;
  UINT16 total;
  UINT8 addr;
  ehci_cfg_t c;
  UINT8 dev_class;

  memset(devdesc, 0, sizeof(devdesc));
  if (ehci_get_descriptor(hc, 0u, USB_DESC_DEVICE, 0u, 18u, devdesc) != 0) {
    kputs("[USB] ehci no device on port ");
    kputs_dec(port);
    kputs("\n");
    return;
  }
  if (hc->next_addr >= 127u) {
    return;
  }
  addr = hc->next_addr++;
  if (ehci_set_address(hc, addr) != 0) {
    kputs("[USB] ehci SET_ADDRESS failed\n");
    return;
  }
  if (ehci_get_descriptor(hc, addr, USB_DESC_DEVICE, 0u, 18u, devdesc) != 0) {
    return;
  }
  if (ehci_get_descriptor(hc, addr, USB_DESC_CONFIG, 0u, 9u, cfg9) != 0) {
    return;
  }
  total = (UINT16)(cfg9[2] | ((UINT16)cfg9[3] << 8));
  if (total < 9u || total > sizeof(cfg)) {
    return;
  }
  memset(cfg, 0, sizeof(cfg));
  if (ehci_get_descriptor(hc, addr, USB_DESC_CONFIG, 0u, total, cfg) != 0) {
    return;
  }
  ehci_parse_config(cfg, total, devdesc, &c);
  dev_class = devdesc[4];
  if (dev_class == 0x09u || c.kind == 3u) {
    ehci_hub_walk(hc, addr, depth);
    return;
  }
  if (c.kind == 1u) {
    (void)ehci_attach_hid(hc, addr, c.proto, &c);
    return;
  }
  if (c.kind == 2u) {
    (void)ehci_attach_storage(hc, addr, &c);
    return;
  }
  if (c.kind == 4u) {
    kputs("[USB] ehci serial ");
    kputs(usb_serial_kind_name(c.serial_kind));
    kputs(" vid=");
    kputs_hex(c.vendor);
    kputs(" pid=");
    kputs_hex(c.product);
    kputs(" class=serial (enumerated; no tty on ehci)\n");
    return;
  }
  kputs("[USB] ehci ");
  kputs(usb_class_name(c.category));
  kputs(" device addr=");
  kputs_hex(addr);
  kputs(" vid=");
  kputs_hex(c.vendor);
  kputs(" pid=");
  kputs_hex(c.product);
  kputs(" class=");
  kputs_hex(dev_class);
  kputs("/");
  kputs_hex(c.iface_class);
  kputs(" (no ehci driver)\n");
  (void)act;
}

static int ehci_port_reset(ehci_hc_t *hc, UINT32 port, UINT32 *psc_out) {
  volatile UINT8 *op = (volatile UINT8 *)hc->op;
  UINT32 off = E_PORTSC(port);
  UINT32 psc;
  UINT32 i;

  psc = erd(op, off);
  if ((psc & E_PORT_CCS) == 0u) {
    return -1;
  }
  if ((psc & E_PORT_OWNER) != 0u) {
    /* Try to take the port back from the companion controller. */
    ewr(op, off, psc & ~E_PORT_OWNER);
    edelay(1000u);
    psc = erd(op, off);
    if ((psc & E_PORT_OWNER) != 0u) {
      return -1;
    }
  }
  if ((psc & E_PORT_POWER) == 0u) {
    ewr(op, off, psc | E_PORT_POWER);
    edelay(20000u);
    psc = erd(op, off);
  }
  psc = erd(op, off);
  ewr(op, off, psc | E_PORT_PRESET);
  for (i = 0u; i < 50u; i++) {
    edelay(1000u);
    psc = erd(op, off);
    if ((psc & E_PORT_PRESET) == 0u) {
      break;
    }
  }
  if ((psc & E_PORT_PRESET) != 0u) {
    /* QEMU's EHCI model completes the reset when software clears PRESET;
     * real hardware has already cleared it by now and ignores the write. */
    ewr(op, off, psc & ~E_PORT_PRESET);
    edelay(1000u);
    psc = erd(op, off);
  }
  for (i = 0u; i < 200u; i++) {
    if ((psc & E_PORT_PED) != 0u) {
      break;
    }
    edelay(1000u);
    psc = erd(op, off);
  }
  edelay(10000u);
  psc = erd(op, off);
  /* write-1-to-clear change bits while preserving enables. */
  ewr(op, off, psc | E_PORT_CSC | E_PORT_PEDC | E_PORT_OCC);
  if ((psc & E_PORT_CCS) == 0u || (psc & E_PORT_PED) == 0u) {
    /* Full/low-speed device: hand it to the companion controller if one
     * exists instead of leaving the port half-reset. */
    if ((psc & E_PORT_CCS) != 0u) {
      ewr(op, off, psc | E_PORT_OWNER);
    }
    return -1;
  }
  if (psc_out != NULL) {
    *psc_out = psc;
  }
  return 0;
}

int ehci_init(void) {
  static pci_dev_t devices[160];
  UINTN n;
  UINTN hci = 0u;
  UINTN i;

  n = (UINTN)pci_scan(devices, 160);
  for (i = 0u; i < n; i++) {
    ehci_hc_t *hc;
    UINT64 bar;
    volatile UINT8 *win;
    UINT32 caplen;
    UINT32 ports;
    UINT32 ci;

    if (devices[i].class_code != 0x0Cu || devices[i].subclass != 0x03u ||
        devices[i].prog_if != 0x20u) {
      continue;
    }
    if (hci >= EHCI_MAX_HC) {
      break;
    }
    hc = &g_hc[hci];
    memset(hc, 0, sizeof(*hc));
    hc->bus = devices[i].bus;
    hc->dev = devices[i].dev;
    hc->func = devices[i].func;
    bar = devices[i].bar[0] != 0u ? devices[i].bar[0] : devices[i].bar64[0];
    if (bar == 0u) {
      continue;
    }
    pci_enable_device(&devices[i]);
    win = (volatile UINT8 *)mm_map_phys(bar, 0x10000u, MM_MAP_UC);
    if (win == NULL) {
      continue;
    }
    hc->cap = win + (bar & 0x1FFFFFULL);
    caplen = hc->cap[0];
    if (caplen == 0u) {
      caplen = 0x20u;
    }
    hc->op = (volatile UINT32 *)(hc->cap + caplen);
    ports = erd(hc->cap, 0x04u) & 0x0Fu;
    if (ports == 0u || ports > 15u) {
      ports = 4u;
    }
    hc->nports = (UINT8)ports;
    hc->next_addr = 1u;

    hc->frame = (UINT32 *)ehci_dma_pages(1u, &hc->frame_phys);
    hc->qh_pool = (UINT8 *)ehci_dma_pages(EHCI_POOL_QH_PAGES, &hc->qh_pool_phys);
    hc->qtd_pool = (UINT8 *)ehci_dma_pages(EHCI_POOL_QTD_PAGES, &hc->qtd_pool_phys);
    hc->buf = (UINT8 *)ehci_dma_pages(EHCI_DATA_PAGES, &hc->buf_phys);
    if (hc->frame == NULL || hc->qh_pool == NULL || hc->qtd_pool == NULL ||
        hc->buf == NULL) {
      continue;
    }
    for (ci = 0u; ci < EHCI_FRAME_ENTS; ci++) {
      hc->frame[ci] = E_LINK_TERM;
    }
    hc->ctl_qh = ehci_qh_alloc(hc, &hc->ctl_qh_phys);
    hc->ctl_qtd[0] = ehci_qtd_alloc(hc, &hc->ctl_qtd_phys[0]);
    hc->ctl_qtd[1] = ehci_qtd_alloc(hc, &hc->ctl_qtd_phys[1]);
    hc->ctl_qtd[2] = ehci_qtd_alloc(hc, &hc->ctl_qtd_phys[2]);
    if (hc->ctl_qh == NULL || hc->ctl_qtd[0] == NULL ||
        hc->ctl_qtd[1] == NULL || hc->ctl_qtd[2] == NULL) {
      continue;
    }
    /* ctl_qh is the async schedule head: self-linked until device QHs are
     * appended behind it. */
    hc->ctl_qh->link = (UINT32)(hc->ctl_qh_phys | E_LINK_QH);
    hc->async_tail = hc->ctl_qh;

    /* Stop, reset, configure. */
    ewr((volatile UINT8 *)hc->op, E_USBCMD, 0u);
    edelay(10000u);
    ewr((volatile UINT8 *)hc->op, E_USBCMD, E_CMD_HCRESET);
    for (ci = 0u; ci < 1000u; ci++) {
      edelay(1000u);
      if ((erd((volatile UINT8 *)hc->op, E_USBCMD) & E_CMD_HCRESET) == 0u) {
        break;
      }
    }
    ewr((volatile UINT8 *)hc->op, E_USBINTR, 0u);
    ewr((volatile UINT8 *)hc->op, E_PERIODICLISTBASE,
        (UINT32)hc->frame_phys);
    ewr((volatile UINT8 *)hc->op, E_ASYNCLISTADDR, (UINT32)hc->ctl_qh_phys);
    ewr((volatile UINT8 *)hc->op, E_CONFIGFLAG, 1u);
    ewr((volatile UINT8 *)hc->op, E_USBCMD,
        E_CMD_RS | E_CMD_ASE | E_CMD_PSE | E_CMD_ITC(8u));
    for (ci = 0u; ci < 200u; ci++) {
      UINT32 st = erd((volatile UINT8 *)hc->op, E_USBSTS);
      if ((st & E_STS_HALT) == 0u) {
        break;
      }
      edelay(1000u);
    }
    if ((erd((volatile UINT8 *)hc->op, E_USBSTS) & E_STS_HALT) != 0u) {
      ewr((volatile UINT8 *)hc->op, E_USBCMD, E_CMD_ASE | E_CMD_PSE);
      kputs("[USB] ehci did not start\n");
      continue;
    }
    hc->used = 1u;
    hci++;
    kputs("[USB] ehci ");
    kputs_dec(hc->bus);
    kputs(":");
    kputs_dec(hc->dev);
    kputs(".");
    kputs_dec(hc->func);
    kputs(" ports=");
    kputs_hex(ports);
    kputs(" caplen=");
    kputs_hex(caplen);
    kputs("\n");

    for (ci = 1u; ci <= ports; ci++) {
      if (ehci_port_reset(hc, ci, NULL) != 0) {
        continue;
      }
      ehci_enumerate_port(hc, (UINT8)ci, 1u);
    }
  }
  return (int)g_ndisks;
}

/* ---- poll / LED / device manager -------------------------------------- */

void ehci_hid_poll(void) {
  UINTN i;

  for (i = 0u; i < EHCI_MAX_DEV; i++) {
    ehci_dev_t *d = &g_dev[i];
    UINT32 tok;

    if (!d->used || d->gone || d->kind == 0u || d->intr_qtd == NULL) {
      continue;
    }
    tok = ehci_read_token(d->intr_qtd);
    if ((tok & QTD_ACTIVE) != 0u) {
      continue;
    }
    if ((tok & QTD_ERRORS) != 0u) {
      ehci_qh_idle(d->intr_qh);
      (void)ehci_intr_arm(d);
      continue;
    }
    {
      UINT16 got = ehci_actual_in(d->intr_qtd, d->report_len);

      if (got != 0u) {
        if (d->kind == 1u) {
          hid_boot_kbd_decode(&d->kbd, d->scratch, d->src);
        } else {
          hid_boot_mouse_decode(d->scratch, (UINT8)got, d->src,
                                &d->prev_buttons);
        }
      }
      d->toggle_int ^= 1u;
      ehci_qh_idle(d->intr_qh);
      (void)ehci_intr_arm(d);
    }
  }
}

int ehci_kbd_set_leds(hid_kbd_led_t *led) {
  UINTN i;

  for (i = 0u; i < EHCI_MAX_DEV; i++) {
    if (g_dev[i].used && !g_dev[i].gone && g_dev[i].kind == 1u) {
      hid_boot_kbd_set_leds(&g_dev[i].kbd, led);
    }
  }
  return 0;
}

UINTN ehci_device_count(void) {
  UINTN i;
  UINTN live = 0u;

  for (i = 0u; i < EHCI_MAX_DEV; i++) {
    if (g_dev[i].used && !g_dev[i].gone) {
      live++;
    }
  }
  return live;
}

int ehci_device_info(UINTN index, usb_info_t *out) {
  UINTN i;
  UINTN live = 0u;

  if (out == NULL) {
    return -1;
  }
  for (i = 0u; i < EHCI_MAX_DEV; i++) {
    ehci_dev_t *d = &g_dev[i];

    if (!d->used || d->gone) {
      continue;
    }
    if (live == index) {
      memset(out, 0, sizeof(*out));
      if (d->kind == 1u) {
        out->kind = USB_INFO_KEYBOARD;
        out->hid_kind = USB_HID_KEYBOARD;
      } else if (d->kind == 2u) {
        out->kind = USB_INFO_MOUSE;
        out->hid_kind = USB_HID_MOUSE;
      } else {
        out->kind = USB_INFO_STORAGE;
        out->sectors = 0u;
      }
      out->category = d->category;
      out->dev_class = d->dev_class;
      out->iface_class = d->iface_class;
      out->iface_subclass = d->iface_subclass;
      out->iface_protocol = d->iface_protocol;
      out->vendor = d->vendor;
      out->product = d->product;
      out->speed = 3u;
      out->port = d->port;
      out->controller = 1u;
      return 0;
    }
    live++;
  }
  return -1;
}

#else /* !CONFIG_NOVUS_PCI */

int   ehci_init(void) { return 0; }
void  ehci_hid_poll(void) {}
int   ehci_kbd_set_leds(hid_kbd_led_t *led) { (void)led; return 0; }
UINTN ehci_device_count(void) { return 0u; }
int   ehci_device_info(UINTN index, usb_info_t *out) {
  (void)index; (void)out; return -1;
}

#endif