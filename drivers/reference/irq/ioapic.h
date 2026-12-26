/**
 * Novus OS - IO APIC redirection reference driver.
 *
 * Uses the standard MMIO window (IOREGSEL at +0x00, IOREDTBL at +0x10)
 * and programs 64-bit redirection table entries for ISA/PCI interrupt lines.
 */

#ifndef NOVUS_REF_IOAPIC_H
#define NOVUS_REF_IOAPIC_H

#include "ref_io.h"
#include "acpi_madt.h"

#define REF_IOAPIC_REGSEL 0x00u
#define REF_IOAPIC_WINDOW 0x10u
#define REF_IOAPIC_REG_ID 0x00u
#define REF_IOAPIC_REG_VER 0x01u
#define REF_IOAPIC_REG_ARB 0x02u
#define REF_IOAPIC_REG_TABLE 0x10u
#define REF_IOAPIC_MAX_ENTRIES 64u

#define REF_IOAPIC_DELIV_FIXED 0x00000000u
#define REF_IOAPIC_DELIV_NMI 0x00000400u
#define REF_IOAPIC_DEST_PHYSICAL 0u
#define REF_IOAPIC_POLARITY_LOW 0x00002000u
#define REF_IOAPIC_TRIGGER_LEVEL 0x00008000u
#define REF_IOAPIC_MASKED 0x00010000u

#define REF_LAPIC_EOI 0x3B0u

typedef struct {
  ref_io_t io;
  UINT64   mmio_base;
  UINT32   gsi_base;
  UINT32   entries;
  UINT8    id;
} ref_ioapic_t;

ref_status_t ref_ioapic_init(ref_ioapic_t *apic, const ref_io_t *io,
                             UINT64 mmio_base, UINT32 gsi_base);
UINT32       ref_ioapic_entries(const ref_ioapic_t *apic);
ref_status_t ref_ioapic_set_irq(ref_ioapic_t *apic, UINT32 gsi, UINT8 vector,
                                UINT8 dest_apic, BOOLEAN level_trigger,
                                BOOLEAN active_low);
ref_status_t ref_ioapic_mask_irq(ref_ioapic_t *apic, UINT32 gsi);
ref_status_t ref_ioapic_route_isa(ref_ioapic_t *apic, UINT32 irq,
                                  UINT8 vector, UINT8 dest_apic);
VOID         ref_lapic_eoi(const ref_io_t *io, UINT64 lapic_base);

#endif /* NOVUS_REF_IOAPIC_H */
