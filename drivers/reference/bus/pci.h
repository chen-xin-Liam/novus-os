/**
 * Novus OS - PCI / PCIe configuration-space reference driver.
 *
 * Enumerates PCI functions via either legacy 0xCF8/0xCFC config ports or a
 * PCIe ECAM base, sizes BARs, and records common capabilities. All bus
 * access goes through ref_io_t callbacks.
 */

#ifndef NOVUS_REF_PCI_H
#define NOVUS_REF_PCI_H

#include "ref_io.h"

#define REF_PCI_MAX_DEVS 64u
#define REF_PCI_CONFIG_ADDR 0xCF8u
#define REF_PCI_CONFIG_DATA 0xCFCu

#define REF_PCI_CFG_VENDOR 0x00u
#define REF_PCI_CFG_DEVICE 0x02u
#define REF_PCI_CFG_COMMAND 0x04u
#define REF_PCI_CFG_STATUS 0x06u
#define REF_PCI_CLASS_CODE 0x08u
#define REF_PCI_CFG_HEADER_TYPE 0x0Eu
#define REF_PCI_CFG_BAR0 0x10u
#define REF_PCI_CFG_CAP_PTR 0x34u
#define REF_PCI_CFG_IRQ_LINE 0x3Cu
#define REF_PCI_CFG_IRQ_PIN 0x3Du
#define REF_PCI_CFG_SUBSYS_VENDOR 0x2Cu

#define REF_PCI_ST_CAP_LIST 0x0010u
#define REF_PCI_CMD_IO_SPACE 0x0001u
#define REF_PCI_CMD_MEM_SPACE 0x0002u
#define REF_PCI_CMD_BUS_MASTER 0x0004u

#define REF_CAP_MSI 0x05u
#define REF_CAP_MSIX 0x11u
#define REF_CAP_PCIE 0x10u

typedef struct {
  UINT16  vendor;
  UINT16  device;
  UINT16  subsys_vendor;
  UINT16  subsys_device;
  UINT16  command;
  UINT16  status;
  UINT8   bus;
  UINT8   slot;
  UINT8   func;
  UINT8   revision;
  UINT8   class_code;
  UINT8   subclass;
  UINT8   prog_if;
  UINT8   header_type;
  UINT8   irq_line;
  UINT8   irq_pin;
  UINT64  bar[6];
  UINT32  bar_size[6];
  BOOLEAN bar_is_io[6];
  BOOLEAN has_msi;
  BOOLEAN has_msix;
  BOOLEAN has_pcie;
} ref_pci_dev_t;

typedef struct {
  ref_io_t      io;
  UINT64        ecam_base; /* 0 uses legacy config ports */
  ref_pci_dev_t devs[REF_PCI_MAX_DEVS];
  UINT32        count;
} ref_pci_bus_t;

UINT32               ref_pci_read32(const ref_pci_bus_t *bus, UINT8 b, UINT8 d, UINT8 f,
                                    UINT8 off);
VOID                 ref_pci_write32(const ref_pci_bus_t *bus, UINT8 b, UINT8 d, UINT8 f,
                                     UINT8 off, UINT32 val);
ref_status_t         ref_pci_probe(ref_pci_bus_t *bus, const ref_io_t *io,
                                   UINT64 ecam_base);
const ref_pci_dev_t *ref_pci_find(const ref_pci_bus_t *bus, UINT16 vendor,
                                  UINT16 device);
const ref_pci_dev_t *ref_pci_find_class(const ref_pci_bus_t *bus,
                                        UINT8 class_code, UINT8 subclass);

#endif /* NOVUS_REF_PCI_H */
