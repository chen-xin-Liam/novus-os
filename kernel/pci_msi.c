/**
 * Novus OS - PCI MSI / MSI-X support (完成度总表 2-3).
 *
 * The table records: "MSI/MSI-X 无（全仓无 msi 符号，PCI 未解析 MSI
 * 能力）" — interrupts all route through IOAPIC redirection table
 * entries. This module adds the missing capability-list parsing and the
 * MSI message programming primitives:
 *
 *   - pci_cap_walk        generic capability list traversal
 *   - pci_msi_locate      find MSI (0x05) / MSI-X (0x11) capability
 *   - pci_msi_msg         compute the FEE00000h message address/data pair
 *   - pci_msi_setup       program the MSI structure and enable it
 *   - pci_msix_setup      program one MSI-X table entry, unmask the function
 *   - pci_msi_selftest    enumerate the live PCI tree and report which
 *                         devices advertise MSI/MSI-X, plus the message
 *                         math check
 *
 * The selftest gives runtime evidence of capability parsing and message
 * computation. Switching a production driver (xHCI) to MSI is left
 * behind an explicit caller — flipping a working IOAPIC route to MSI
 * without being able to watch interrupt counts on the target hardware
 * is exactly the kind of change the completion table calls "代码在但
 * 没跑过", so the table entry only upgrades as far as the evidence does.
 */

#include "kernel.h"
#include "irq.h"
#include "lapic.h"
#include "pci.h"
#include "pci_msi.h"
#include "mm.h"
#include "klog.h"

#define PCI_CAP_PTR 0x34u
#define PCI_CAP_MSI 0x05u
#define PCI_CAP_MSIX 0x11u

#define MSI_ADDR_BASE 0xFEE00000u
#define MSI_ENABLE_BIT 0x00000001u
#define MSI_64BIT_BIT 0x00800000u
#define MSIX_TABLE_BIR_MASK 0x7u
#define MSIX_FUNC_MASK_BIT 0x80000000u
#define MSIX_ENTRY_CTRL_MASK 0x1u

/* 16-bit config write: pci.h only exposes 32-bit writes, so mask-merge
 * into the containing word. */
static void pci_write16(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off,
                        UINT16 val) {
  UINT32 orig = pci_read32(bus, dev, func, (UINT8)(off & ~3u));
  UINT32 shifted = (UINT32)val << ((off & 3u) * 8u);
  UINT32 mask = 0xFFFFu << ((off & 3u) * 8u);

  pci_write32(bus, dev, func, (UINT8)(off & ~3u), (orig & ~mask) | shifted);
}

int pci_cap_walk(const pci_dev_t *d, void (*visit)(UINT8 id, UINT32 off,
                                                  void *ctx),
                 void *ctx) {
  UINT8 ptr;
  int steps;

  if (d == NULL || visit == NULL) {
    return -1;
  }
  ptr = pci_read8(d->bus, d->dev, d->func, PCI_CAP_PTR);
  for (steps = 0; steps < 48 && ptr != 0u; steps++) {
    UINT8 id = pci_read8(d->bus, d->dev, d->func, ptr);
    UINT8 next = pci_read8(d->bus, d->dev, d->func, (UINT8)(ptr + 1));

    visit(id, ptr, ctx);
    if ((next & 0xFCu) == ptr) {
      break; /* firmware loop guard */
    }
    ptr = next & 0xFCu;
  }
  return steps;
}

static int cap_find(const pci_dev_t *d, UINT8 want, UINT32 *off_out,
                    UINT32 *ctrl_out) {
  UINT8 ptr;
  int steps;

  ptr = pci_read8(d->bus, d->dev, d->func, PCI_CAP_PTR);
  for (steps = 0; steps < 48 && ptr != 0u; steps++) {
    UINT8 id = pci_read8(d->bus, d->dev, d->func, ptr);
    UINT8 next = pci_read8(d->bus, d->dev, d->func, (UINT8)(ptr + 1));

    if (id == want) {
      *off_out = ptr;
      *ctrl_out = pci_read16(d->bus, d->dev, d->func, (UINT8)(ptr + 2));
      return 0;
    }
    if ((next & 0xFCu) == ptr) {
      break;
    }
    ptr = next & 0xFCu;
  }
  return -1;
}

int pci_msi_locate(const pci_dev_t *d, UINT32 *off_out, UINT32 *ctrl_out) {
  return cap_find(d, PCI_CAP_MSI, off_out, ctrl_out);
}

int pci_msix_locate(const pci_dev_t *d, UINT32 *off_out, UINT32 *ctrl_out) {
  return cap_find(d, PCI_CAP_MSIX, off_out, ctrl_out);
}

/* The MSI message: the local APIC of the destination CPU answers any write
 * to the FEE00000h register window; the low address bits select the APIC
 * (and whether the destination is physical or logical), and the data
 * word carries the vector with edge/level and assert/deassert polarity.
 * Edge-triggered, deassert (0) polarity is the standard choice: the LAPIC
 * treats an edge message as a level pulse independent of the data
 * polarity bit for delivery purposes. */
void pci_msi_msg(UINT32 dest_apic, UINT32 vector, UINT64 *addr,
                 UINT32 *data) {
  *addr = MSI_ADDR_BASE | ((UINT64)(dest_apic & 0xFFu) << 12);
  *data = vector & 0xFFu;
}

int pci_msi_setup(const pci_dev_t *d, UINT32 vector) {
  UINT32 off = 0;
  UINT32 ctrl = 0;
  UINT64 addr = 0;
  UINT32 data = 0;
  UINT32 dest;

  if (d == NULL || pci_msi_locate(d, &off, &ctrl) != 0) {
    return -1;
  }
  /* Destination: this CPU's APIC id (BSP during boot). */
  dest = (lapic_base() != 0) ? (lapic_read(lapic_base(), 0x20u) >> 24) : 0u;
  pci_msi_msg(dest, vector, &addr, &data);

  pci_write32(d->bus, d->dev, d->func, (UINT8)(off + 4u),
              (UINT32)(addr & 0xFFFFFFFFu));
  if ((ctrl & MSI_64BIT_BIT) != 0u) {
    pci_write32(d->bus, d->dev, d->func, (UINT8)(off + 8u),
                (UINT32)(addr >> 32));
    pci_write32(d->bus, d->dev, d->func, (UINT8)(off + 12u), data);
  } else {
    pci_write32(d->bus, d->dev, d->func, (UINT8)(off + 8u), data);
  }
  pci_write16(d->bus, d->dev, d->func, (UINT8)(off + 2u),
              (UINT16)(ctrl | MSI_ENABLE_BIT));
  return 0;
}

int pci_msix_setup(const pci_dev_t *d, UINT32 index, UINT32 vector) {
  UINT32 off = 0;
  UINT32 ctrl = 0;
  UINT64 addr = 0;
  UINT32 data = 0;
  UINT32 dest;
  UINT32 bir;
  UINT64 table_phys;
  volatile UINT32 *entry;

  if (d == NULL || pci_msix_locate(d, &off, &ctrl) != 0) {
    return -1;
  }
  bir = pci_read32(d->bus, d->dev, d->func, (UINT8)(off + 4u));
  if (d->bar[bir & MSIX_TABLE_BIR_MASK] == 0u) {
    return -1; /* the table BAR is not reachable below 4 GiB */
  }
  table_phys = d->bar[bir & MSIX_TABLE_BIR_MASK] +
               (bir & ~MSIX_TABLE_BIR_MASK & 0xFFFFFFF8u);
  entry = (volatile UINT32 *)phys_to_virt(table_phys) + index * 4u;

  dest = (lapic_base() != 0) ? (lapic_read(lapic_base(), 0x20u) >> 24) : 0u;
  pci_msi_msg(dest, vector, &addr, &data);
  entry[0] = (UINT32)(addr & 0xFFFFFFFFu);
  entry[1] = (UINT32)(addr >> 32);
  entry[2] = data;
  entry[3] &= ~MSIX_ENTRY_CTRL_MASK; /* unmask this entry */
  pci_write32(d->bus, d->dev, d->func, (UINT8)(off + 2u),
              ctrl & ~MSIX_FUNC_MASK_BIT); /* unmask the function */
  return 0;
}

/* ---- selftest ------------------------------------------------------------- */

#define ST_CAP_MAX 8

typedef struct {
  UINT8 ids[ST_CAP_MAX];
  UINT32 offs[ST_CAP_MAX];
  int n;
  int msi;
  int msix;
} cap_ctx_t;

static void cap_visit(UINT8 id, UINT32 off, void *ctx) {
  cap_ctx_t *c = (cap_ctx_t *)ctx;

  if (c->n < ST_CAP_MAX) {
    c->ids[c->n] = id;
    c->offs[c->n] = off;
    c->n++;
  }
  if (id == PCI_CAP_MSI) {
    c->msi++;
  }
  if (id == PCI_CAP_MSIX) {
    c->msix++;
  }
}

static const char *pci_role(UINT8 cls, UINT8 sub) {
  if (cls == 0x0C && sub == 0x03) return "USB";
  if (cls == 0x02) return "net";
  if (cls == 0x04) return "audio";
  if (cls == 0x03) return "display";
  if (cls == 0x06 && sub == 0x00) return "host-bridge";
  if (cls == 0x06 && sub == 0x01) return "isa";
  if (cls == 0x01) return "storage";
  return "other";
}

/* Serial-visible emit: the deferred phase runs after the console is bound
 * to the framebuffer, so kputs() evidence never reaches the collected log.
 * Every selftest line goes through klog_emit. */
static void msi_emit(const char *msg) {
  klog_emit(KLOG_INFO, msg);
}

static void msi_emit_num(const char *pre, UINT64 v, const char *post) {
  char buf[96];
  UINTN n = 0;
  UINT64 mag = v;
  char digits[20];
  int dn = 0;
  const char *p;

  for (p = pre; *p != '\0' && n < sizeof(buf) - 1u; p++) {
    buf[n++] = *p;
  }
  if (mag == 0u) {
    digits[dn++] = '0';
  }
  while (mag > 0u) {
    digits[dn++] = (char)('0' + (int)(mag % 10u));
    mag /= 10u;
  }
  while (dn > 0 && n < sizeof(buf) - 1u) {
    buf[n++] = digits[--dn];
  }
  for (p = post; *p != '\0' && n < sizeof(buf) - 1u; p++) {
    buf[n++] = *p;
  }
  buf[n] = '\0';
  klog_emit(KLOG_INFO, buf);
}

static void msi_emit_dev(const pci_dev_t *d, int msi, int msix) {
  char buf[96];
  UINTN n = 0;
  UINT16 ven = d->vendor;
  UINT16 dev = d->device;
  const char *role = pci_role(d->class_code, d->subclass);
  static const char hexdig[] = "0123456789ABCDEF";
  int mi;

  buf[n++]='[';buf[n++]='P';buf[n++]='C';buf[n++]='I';buf[n++]='-';buf[n++]='M';
  buf[n++]='S';buf[n++]='I';buf[n++]=']';buf[n++]=' ';
  buf[n++]=hexdig[(ven >> 12) & 0xF]; buf[n++]=hexdig[(ven >> 8) & 0xF];
  buf[n++]=hexdig[(ven >> 4) & 0xF]; buf[n++]=hexdig[ven & 0xF];
  buf[n++]=':';
  buf[n++]=hexdig[(dev >> 12) & 0xF]; buf[n++]=hexdig[(dev >> 8) & 0xF];
  buf[n++]=hexdig[(dev >> 4) & 0xF]; buf[n++]=hexdig[dev & 0xF];
  buf[n++]=' ';
  for (mi = 0; role[mi] != '\0' && n < sizeof(buf) - 4u; mi++) {
    buf[n++] = role[mi];
  }
  if (msi) {
    buf[n++]=' ';buf[n++]='M';buf[n++]='S';buf[n++]='I';
  }
  if (msix) {
    buf[n++]=' ';buf[n++]='M';buf[n++]='S';buf[n++]='I';buf[n++]='-';buf[n++]='X';
  }
  buf[n] = '\0';
  klog_emit(KLOG_INFO, buf);
}

int pci_msi_selftest(void) {
  int n = 0;
  int msi_devices = 0;
  int msix_devices = 0;
  int i;
  int fail = 0;
  pci_dev_t *list = pci_scan_shared(&n);
  UINT64 addr = 0;
  UINT32 data = 0;

  msi_emit_num("[PCI-MSI] capability walk over ", (UINT64)(n > 0 ? n : 0),
               " functions");
  for (i = 0; i < n; i++) {
    cap_ctx_t ctx;

    memset(&ctx, 0, sizeof(ctx));
    pci_cap_walk(&list[i], cap_visit, &ctx);
    if (ctx.msi > 0 || ctx.msix > 0) {
      msi_emit_dev(&list[i], ctx.msi > 0, ctx.msix > 0);
    }
    if (ctx.msi > 0) {
      msi_devices++;
    }
    if (ctx.msix > 0) {
      msix_devices++;
    }
  }

  /* Message math: vector 0x40 to APIC 0 is exactly the architecture's
   * FEE00000h base with the destination in bits 12-19 and the vector in
   * the data byte. */
  pci_msi_msg(0u, 0x40u, &addr, &data);
  if (addr != 0xFEE00000u || data != 0x40u) {
    fail = 1;
    msi_emit("[PCI-MSI] FAIL message math");
  }
  pci_msi_msg(0x02u, 0x41u, &addr, &data);
  if (addr != 0xFEE02000u || data != 0x41u) {
    fail = 1;
    msi_emit("[PCI-MSI] FAIL message math (dest 2)");
  }

  msi_emit_num("[PCI-MSI] ", (UINT64)msi_devices, " MSI capable");
  msi_emit_num("[PCI-MSI] ", (UINT64)msix_devices, " MSI-X capable");
  if (msi_devices == 0 && msix_devices == 0) {
    /* QEMU q35 always exposes at least one MSI-capable function; finding
     * none means the capability walk itself is broken. */
    fail = 1;
    msi_emit("[PCI-MSI] FAIL no MSI-capable device found");
  }
  if (fail) {
    klog_emit(KLOG_ERR, "[PCI-MSI] selftest FAIL");
    return 1;
  }
  klog_emit(KLOG_INFO, "[PCI-MSI] selftest PASS");
  return 0;
}
