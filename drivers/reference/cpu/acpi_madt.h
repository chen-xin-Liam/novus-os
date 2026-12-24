/**
 * Novus OS - ACPI RSDP/RSDT/XSDT/MADT reference parser.
 *
 * Reads ACPI tables through a byte-read callback so the same parser works
 * from UEFI physical memory and from synthetic tables in host tests. Builds
 * a compact CPU/APIC view for the Novus SMP bring-up path.
 */

#ifndef NOVUS_REF_ACPI_MADT_H
#define NOVUS_REF_ACPI_MADT_H

#include "ref_io.h"

#define REF_ACPI_MAX_CPUS 64u
#define REF_ACPI_MAX_IOAPICS 16u

#define REF_MADT_ENTRY_LAPIC 0u
#define REF_MADT_ENTRY_IOAPIC 1u
#define REF_MADT_ENTRY_OVERRIDE 2u
#define REF_MADT_ENTRY_LAPIC_OVERRIDE 5u
#define REF_MADT_ENTRY_X2APIC 9u

#define REF_MADT_LAPIC_ENABLED 0x01u
#define REF_MADT_LAPIC_ONLINE 0x02u

typedef UINT8 (*ref_acpi_read_t)(UINT64 addr, VOID *ctx);

typedef struct {
  UINT32  acpi_id;
  UINT32  apic_id;
  UINT8   flags;
  BOOLEAN x2apic;
} ref_acpi_cpu_t;

typedef struct {
  UINT32 ioapic_id;
  UINT32 address;
  UINT32 gsi_base;
} ref_acpi_ioapic_t;

typedef struct {
  UINT64            lapic_base;
  UINT32            cpu_count;
  UINT32            ioapic_count;
  UINT32            irq_overrides;
  UINT8             boot_apic_id;
  ref_acpi_cpu_t    cpus[REF_ACPI_MAX_CPUS];
  ref_acpi_ioapic_t ioapics[REF_ACPI_MAX_IOAPICS];
} ref_madt_info_t;

ref_status_t ref_acpi_madt_parse(ref_madt_info_t *out, ref_acpi_read_t read,
                                 VOID *ctx, UINT64 rsdp_addr);

#endif /* NOVUS_REF_ACPI_MADT_H */
