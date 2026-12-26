/**
 * Novus OS - PCI configuration-space driver (clean-room implementation).
 *
 * BAR sizes are derived by writing the architectural all-ones probe value
 * and restoring the original register; capability chains are bounded to the
 * 256-byte configuration window.
 */

#include "pci.h"

#define REF_PCI_MAX_BUSES 8u
#define REF_PCI_MAX_SLOTS 32u
#define REF_PCI_MAX_FUNCS 8u
#define REF_PCI_MAX_CAPS 48u

UINT32 ref_pci_read32(const ref_pci_bus_t *bus, UINT8 b, UINT8 d, UINT8 f,
                      UINT8 off) {
  if (bus->ecam_base != 0u) {
    UINT64 addr = bus->ecam_base +
                  (((UINT64)b << 20) | ((UINT64)d << 15) |
                   ((UINT64)f << 12) | (UINT64)(off & 0xFCu));
    return ref_mmio_read32(&bus->io, addr);
  }
  {
    UINT32 addr = 0x80000000u | ((UINT32)b << 16) | ((UINT32)d << 11) |
                  ((UINT32)f << 8) | (UINT32)(off & 0xFCu);
    ref_out32(&bus->io, REF_PCI_CONFIG_ADDR, addr);
    return ref_in32(&bus->io, REF_PCI_CONFIG_DATA);
  }
}

VOID ref_pci_write32(const ref_pci_bus_t *bus, UINT8 b, UINT8 d, UINT8 f,
                     UINT8 off, UINT32 val) {
  if (bus->ecam_base != 0u) {
    UINT64 addr = bus->ecam_base +
                  (((UINT64)b << 20) | ((UINT64)d << 15) |
                   ((UINT64)f << 12) | (UINT64)(off & 0xFCu));
    ref_mmio_write32(&bus->io, addr, val);
    return;
  }
  {
    UINT32 addr = 0x80000000u | ((UINT32)b << 16) | ((UINT32)d << 11) |
                  ((UINT32)f << 8) | (UINT32)(off & 0xFCu);
    ref_out32(&bus->io, REF_PCI_CONFIG_ADDR, addr);
    ref_out32(&bus->io, REF_PCI_CONFIG_DATA, val);
  }
}

static UINT16 read16(const ref_pci_bus_t *bus, UINT8 b, UINT8 d, UINT8 f,
                     UINT8 off) {
  return (UINT16)(ref_pci_read32(bus, b, d, f, off & 0xFCu) >>
                  ((off & 2u) * 8u));
}

static UINT8 read8(const ref_pci_bus_t *bus, UINT8 b, UINT8 d, UINT8 f,
                   UINT8 off) {
  return (UINT8)(ref_pci_read32(bus, b, d, f, off & 0xFCu) >>
                 ((off & 3u) * 8u));
}

static VOID size_bar(const ref_pci_bus_t *bus, ref_pci_dev_t *dev, UINT32 i) {
  UINT8  off  = (UINT8)(REF_PCI_CFG_BAR0 + i * 4u);
  UINT32 orig = ref_pci_read32(bus, dev->bus, dev->slot, dev->func, off);
  UINT32 mask, probe, size;

  if (orig == 0u)
    return;
  dev->bar_is_io[i] = (orig & 1u) != 0u;
  mask              = dev->bar_is_io[i] ? 0xFFFFFFFCu : 0xFFFFFFF0u;
  ref_pci_write32(bus, dev->bus, dev->slot, dev->func, off, mask);
  probe = ref_pci_read32(bus, dev->bus, dev->slot, dev->func, off);
  ref_pci_write32(bus, dev->bus, dev->slot, dev->func, off, orig);

  size = (~(probe & mask)) + 1u;
  if (size < 16u)
    size = dev->bar_is_io[i] ? 4u : 16u;
  if (size > 0x40000000u)
    size = 0x40000000u; /* sanity cap: 1 GiB */

  dev->bar[i]      = (UINT64)(orig & mask);
  dev->bar_size[i] = size;

  /* A 64-bit memory BAR consumes the next BAR register as its upper half. */
  if (!dev->bar_is_io[i] && ((orig >> 1) & 3u) == 2u && i < 5u) {
    UINT32 hi = ref_pci_read32(bus, dev->bus, dev->slot, dev->func,
                               (UINT8)(off + 4u));
    dev->bar[i] |= (UINT64)hi << 32;
    dev->bar[i + 1u]      = 0u;
    dev->bar_size[i + 1u] = 0u;
  }
}

static VOID scan_caps(const ref_pci_bus_t *bus, ref_pci_dev_t *dev) {
  UINT8  ptr = read8(bus, dev->bus, dev->slot, dev->func, REF_PCI_CFG_CAP_PTR);
  UINT32 i;
  for (i = 0; i < REF_PCI_MAX_CAPS && ptr >= 0x40u && ptr <= 0xFCu; ++i) {
    UINT8 id   = read8(bus, dev->bus, dev->slot, dev->func, ptr);
    UINT8 next = read8(bus, dev->bus, dev->slot, dev->func,
                       (UINT8)(ptr + 1u));
    if (id == REF_CAP_MSI)
      dev->has_msi = TRUE;
    if (id == REF_CAP_MSIX)
      dev->has_msix = TRUE;
    if (id == REF_CAP_PCIE)
      dev->has_pcie = TRUE;
    if (next < ptr || (next & 3u) != 0u)
      break;
    ptr = next;
  }
}

ref_status_t ref_pci_probe(ref_pci_bus_t *bus, const ref_io_t *io,
                           UINT64 ecam_base) {
  UINT32 b, d, f;
  UINT32 i;

  if (!bus || !io)
    return REF_ERR_INVAL;
  *bus           = (ref_pci_bus_t){0};
  bus->io        = *io;
  bus->ecam_base = ecam_base;

  for (b = 0; b < REF_PCI_MAX_BUSES && bus->count < REF_PCI_MAX_DEVS; ++b) {
    for (d = 0; d < REF_PCI_MAX_SLOTS && bus->count < REF_PCI_MAX_DEVS; ++d) {
      for (f = 0; f < REF_PCI_MAX_FUNCS && bus->count < REF_PCI_MAX_DEVS;
           ++f) {
        ref_pci_dev_t *dev = &bus->devs[bus->count];
        UINT16         vendor;
        UINT32         class_word;
        *dev      = (ref_pci_dev_t){0};
        dev->bus  = (UINT8)b;
        dev->slot = (UINT8)d;
        dev->func = (UINT8)f;
        vendor    = read16(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                           REF_PCI_CFG_VENDOR);
        if (vendor == 0u || vendor == 0xFFFFu)
          continue;
        class_word       = ref_pci_read32(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                          REF_PCI_CLASS_CODE);
        dev->vendor      = vendor;
        dev->device      = read16(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                  REF_PCI_CFG_DEVICE);
        dev->command     = read16(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                  REF_PCI_CFG_COMMAND);
        dev->status      = read16(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                  REF_PCI_CFG_STATUS);
        dev->revision    = (UINT8)(class_word & 0xFFu);
        dev->prog_if     = (UINT8)((class_word >> 8) & 0xFFu);
        dev->subclass    = (UINT8)((class_word >> 16) & 0xFFu);
        dev->class_code  = (UINT8)((class_word >> 24) & 0xFFu);
        dev->header_type = read8(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                 REF_PCI_CFG_HEADER_TYPE);
        dev->irq_line    = read8(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                 REF_PCI_CFG_IRQ_LINE);
        dev->irq_pin     = read8(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                                 REF_PCI_CFG_IRQ_PIN);
        if ((dev->header_type & 0x7Fu) == 0u) {
          dev->subsys_vendor =
            read16(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                   REF_PCI_CFG_SUBSYS_VENDOR);
          dev->subsys_device =
            read16(bus, (UINT8)b, (UINT8)d, (UINT8)f,
                   REF_PCI_CFG_SUBSYS_VENDOR + 2u);
          for (i = 0; i < 6u; ++i) {
            size_bar(bus, dev, i);
          }
        }
        if ((dev->status & REF_PCI_ST_CAP_LIST) != 0u &&
            (dev->header_type & 0x7Fu) == 0u) {
          scan_caps(bus, dev);
        }
        bus->count++;
      }
    }
  }
  return bus->count > 0u ? REF_OK : REF_ERR_NODEV;
}

const ref_pci_dev_t *ref_pci_find(const ref_pci_bus_t *bus, UINT16 vendor,
                                  UINT16 device) {
  UINT32 i;
  if (!bus)
    return NULL;
  for (i = 0; i < bus->count; ++i) {
    if (bus->devs[i].vendor == vendor && bus->devs[i].device == device) {
      return &bus->devs[i];
    }
  }
  return NULL;
}

const ref_pci_dev_t *ref_pci_find_class(const ref_pci_bus_t *bus,
                                        UINT8 class_code, UINT8 subclass) {
  UINT32 i;
  if (!bus)
    return NULL;
  for (i = 0; i < bus->count; ++i) {
    if (bus->devs[i].class_code == class_code &&
        bus->devs[i].subclass == subclass) {
      return &bus->devs[i];
    }
  }
  return NULL;
}
