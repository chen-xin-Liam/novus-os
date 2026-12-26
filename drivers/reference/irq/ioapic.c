/**
 * Novus OS - IO APIC driver (clean-room implementation).
 *
 * Programming model is the standard 64-bit redirection table: low 32 bits
 * carry vector, delivery mode, polarity/trigger and mask; high 32 bits carry
 * the destination APIC ID.
 */

#include "ioapic.h"

static UINT32 read_reg(const ref_ioapic_t *a, UINT8 reg) {
  ref_mmio_write32(&a->io, a->mmio_base + REF_IOAPIC_REGSEL, reg);
  return ref_mmio_read32(&a->io, a->mmio_base + REF_IOAPIC_WINDOW);
}

static VOID write_reg(const ref_ioapic_t *a, UINT8 reg, UINT32 val) {
  ref_mmio_write32(&a->io, a->mmio_base + REF_IOAPIC_REGSEL, reg);
  ref_mmio_write32(&a->io, a->mmio_base + REF_IOAPIC_WINDOW, val);
}

ref_status_t ref_ioapic_init(ref_ioapic_t *apic, const ref_io_t *io,
                             UINT64 mmio_base, UINT32 gsi_base) {
  UINT32 ver;
  if (!apic || !io || mmio_base == 0u)
    return REF_ERR_INVAL;
  *apic           = (ref_ioapic_t){0};
  apic->io        = *io;
  apic->mmio_base = mmio_base;
  apic->gsi_base  = gsi_base;
  ver             = read_reg(apic, REF_IOAPIC_REG_VER);
  apic->entries   = (ver & 0xFFu) + 1u;
  if (apic->entries == 0u || apic->entries > REF_IOAPIC_MAX_ENTRIES) {
    return REF_ERR_NODEV;
  }
  apic->id = (UINT8)(read_reg(apic, REF_IOAPIC_REG_ID) >> 24);
  return REF_OK;
}

UINT32 ref_ioapic_entries(const ref_ioapic_t *apic) {
  return apic ? apic->entries : 0u;
}

ref_status_t ref_ioapic_set_irq(ref_ioapic_t *apic, UINT32 gsi, UINT8 vector,
                                UINT8 dest_apic, BOOLEAN level_trigger,
                                BOOLEAN active_low) {
  UINT32 idx, lo, hi;
  if (!apic || vector < 0x20u)
    return REF_ERR_INVAL;
  if (gsi < apic->gsi_base || gsi - apic->gsi_base >= apic->entries) {
    return REF_ERR_INVAL;
  }
  idx = gsi - apic->gsi_base;
  lo  = (UINT32)vector | REF_IOAPIC_DELIV_FIXED | REF_IOAPIC_DEST_PHYSICAL;
  if (active_low)
    lo |= REF_IOAPIC_POLARITY_LOW;
  if (level_trigger)
    lo |= REF_IOAPIC_TRIGGER_LEVEL;
  hi = ((UINT32)dest_apic & 0x0Fu) << 24;
  write_reg(apic, (UINT8)(REF_IOAPIC_REG_TABLE + idx * 2u), lo);
  write_reg(apic, (UINT8)(REF_IOAPIC_REG_TABLE + idx * 2u + 1u), hi);
  return REF_OK;
}

ref_status_t ref_ioapic_mask_irq(ref_ioapic_t *apic, UINT32 gsi) {
  UINT32 idx, lo;
  if (!apic || gsi < apic->gsi_base ||
      gsi - apic->gsi_base >= apic->entries) {
    return REF_ERR_INVAL;
  }
  idx = gsi - apic->gsi_base;
  lo  = read_reg(apic, (UINT8)(REF_IOAPIC_REG_TABLE + idx * 2u));
  write_reg(apic, (UINT8)(REF_IOAPIC_REG_TABLE + idx * 2u),
            lo | REF_IOAPIC_MASKED);
  return REF_OK;
}

ref_status_t ref_ioapic_route_isa(ref_ioapic_t *apic, UINT32 irq,
                                  UINT8 vector, UINT8 dest_apic) {
  return ref_ioapic_set_irq(apic, irq, vector, dest_apic, FALSE, FALSE);
}

VOID ref_lapic_eoi(const ref_io_t *io, UINT64 lapic_base) {
  if (io)
    ref_mmio_write32(io, lapic_base + REF_LAPIC_EOI, 0u);
}
