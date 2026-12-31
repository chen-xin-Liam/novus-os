/**
 * Novus OS - PCI MSI / MSI-X. See kernel/pci_msi.c.
 */

#ifndef PCI_MSI_H
#define PCI_MSI_H

#include "pci.h"

/* Walk the capability list of a function, handing (cap_id, cap_offset)
 * to the visitor in list order. Returns the number of caps visited, or
 * -1 on a null argument. */
int pci_cap_walk(const pci_dev_t *d, void (*visit)(UINT8 id, UINT32 off,
                                                   void *ctx),
                 void *ctx);

/* Locate the MSI (0x05) / MSI-X (0x11) capability of a function.
 * Returns 0 and the capability offset + control word on success. */
int pci_msi_locate(const pci_dev_t *d, UINT32 *off_out, UINT32 *ctrl_out);
int pci_msix_locate(const pci_dev_t *d, UINT32 *off_out, UINT32 *ctrl_out);

/* The MSI message pair for `vector` aimed at `dest_apic`:
 * address 0xFEE00000 | (dest << 12), data = vector (edge, deassert). */
void pci_msi_msg(UINT32 dest_apic, UINT32 vector, UINT64 *addr,
                 UINT32 *data);

/* Program the MSI structure of `d` for `vector` and set the enable bit.
 * Returns 0 on success, -1 when the function has no MSI capability. */
int pci_msi_setup(const pci_dev_t *d, UINT32 vector);

/* Program MSI-X table entry `index` (address/data/unmask) and clear the
 * function mask. Requires the table BAR to be reachable below 4 GiB. */
int pci_msix_setup(const pci_dev_t *d, UINT32 index, UINT32 vector);

/* Deferred-phase evidence pass: capability walk over the live PCI tree,
 * per-device MSI/MSI-X report, message-math check. 0 on PASS. */
int pci_msi_selftest(void);

#endif /* PCI_MSI_H */
