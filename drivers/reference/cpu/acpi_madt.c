/**
 * Novus OS - ACPI MADT parser (clean-room implementation).
 *
 * Follows RSDP 2.0 -> XSDT/RSDT -> MADT, validates table checksums, and
 * collects local APIC / x2APIC / IOAPIC / interrupt override entries.
 * All multi-byte integer decoding is explicit little-endian.
 */

#include "acpi_madt.h"

#define REF_ACPI_SIG_LEN 4u
#define REF_ACPI_RSDP_LEN 36u
#define REF_ACPI_RSDP2_LEN 56u
#define REF_ACPI_TABLE_HDR_LEN 36u

static UINT8 read8(ref_acpi_read_t read, VOID *ctx, UINT64 addr) {
  return read ? read(addr, ctx) : 0u;
}

static UINT16 read16(ref_acpi_read_t read, VOID *ctx, UINT64 addr) {
  return (UINT16)((UINT16)read8(read, ctx, addr) |
                  ((UINT16)read8(read, ctx, addr + 1u) << 8));
}

static UINT32 read32(ref_acpi_read_t read, VOID *ctx, UINT64 addr) {
  return (UINT32)read8(read, ctx, addr) |
         ((UINT32)read8(read, ctx, addr + 1u) << 8) |
         ((UINT32)read8(read, ctx, addr + 2u) << 16) |
         ((UINT32)read8(read, ctx, addr + 3u) << 24);
}

static UINT64 read64(ref_acpi_read_t read, VOID *ctx, UINT64 addr) {
  return (UINT64)read32(read, ctx, addr) |
         ((UINT64)read32(read, ctx, addr + 4u) << 32);
}

static BOOLEAN sig_eq(ref_acpi_read_t read, VOID *ctx, UINT64 addr,
                      const char *sig) {
  UINT32 i;
  for (i = 0; i < REF_ACPI_SIG_LEN; ++i) {
    if (read8(read, ctx, addr + i) != (UINT8)sig[i])
      return FALSE;
  }
  return TRUE;
}

static BOOLEAN checksum_ok(ref_acpi_read_t read, VOID *ctx, UINT64 addr,
                           UINT32 length) {
  UINT32 sum = 0;
  UINT32 i;
  for (i = 0; i < length; ++i)
    sum += read8(read, ctx, addr + i);
  return (sum & 0xFFu) == 0u;
}

static UINT64 find_table(ref_acpi_read_t read, VOID *ctx, UINT64 rsdp,
                         const char *sig) {
  UINT64  rsdt, xsdt = 0;
  UINT32  length, i, entries;
  BOOLEAN is_xsdt;

  /* The RSDP checksum covers the original 20-byte structure. */
  if (!checksum_ok(read, ctx, rsdp, 20u))
    return 0u;
  if (read16(read, ctx, rsdp + 15u) == 0u)
    return 0u; /* revision 1 has no XSDT */
  xsdt = read64(read, ctx, rsdp + 25u);
  rsdt = read32(read, ctx, rsdp + 17u);
  if (xsdt == 0u && rsdt == 0u)
    return 0u;

  is_xsdt = xsdt != 0u;
  {
    UINT64 root = is_xsdt ? xsdt : rsdt;
    if (!sig_eq(read, ctx, root, is_xsdt ? "XSDT" : "RSDT"))
      return 0u;
    length = read32(read, ctx, root + 4u);
    if (length < 36u)
      return 0u;
    if (!checksum_ok(read, ctx, root, length))
      return 0u;
    entries = (length - 36u) / (is_xsdt ? 8u : 4u);
    if (entries > 4096u)
      entries = 4096u;
    for (i = 0; i < entries; ++i) {
      UINT64 tbl = is_xsdt ? read64(read, ctx, root + 36u + (UINT64)i * 8u)
                           : (UINT64)read32(read, ctx,
                                            root + 36u + (UINT64)i * 4u);
      if (tbl == 0u)
        continue;
      if (sig_eq(read, ctx, tbl, sig) &&
          checksum_ok(read, ctx, tbl, read32(read, ctx, tbl + 4u))) {
        return tbl;
      }
    }
  }
  return 0u;
}

static VOID add_cpu(ref_madt_info_t *m, UINT32 acpi_id, UINT32 apic_id,
                    UINT8 flags, BOOLEAN x2apic) {
  UINT32 i;
  if ((flags & (REF_MADT_LAPIC_ENABLED | REF_MADT_LAPIC_ONLINE)) == 0u)
    return;
  if (m->cpu_count >= REF_ACPI_MAX_CPUS)
    return;
  for (i = 0; i < m->cpu_count; ++i) {
    if (m->cpus[i].apic_id == apic_id)
      return;
  }
  m->cpus[m->cpu_count].acpi_id = acpi_id;
  m->cpus[m->cpu_count].apic_id = apic_id;
  m->cpus[m->cpu_count].flags   = flags;
  m->cpus[m->cpu_count].x2apic  = x2apic;
  if (m->cpu_count == 0u)
    m->boot_apic_id = (UINT8)apic_id;
  m->cpu_count++;
}

ref_status_t ref_acpi_madt_parse(ref_madt_info_t *out, ref_acpi_read_t read,
                                 VOID *ctx, UINT64 rsdp_addr) {
  UINT64 madt;
  UINT32 length, end, pos;
  if (!out || !read || rsdp_addr == 0u)
    return REF_ERR_INVAL;
  *out = (ref_madt_info_t){0};

  madt = find_table(read, ctx, rsdp_addr, "APIC");
  if (madt == 0u)
    return REF_ERR_NODEV;
  length = read32(read, ctx, madt + 4u);
  if (length < 44u || !checksum_ok(read, ctx, madt, length)) {
    return REF_ERR_INVAL;
  }
  out->lapic_base = read32(read, ctx, madt + 36u);
  end             = length;
  pos             = 44u;
  while (pos + 2u <= end) {
    UINT8  type = read8(read, ctx, madt + pos);
    UINT8  elen = read8(read, ctx, madt + pos + 1u);
    UINT64 e    = madt + pos;
    if (elen < 2u || pos + elen > end)
      return REF_ERR_INVAL;
    switch (type) {
    case REF_MADT_ENTRY_LAPIC:
      if (elen >= 8u) {
        add_cpu(out, read8(read, ctx, e + 2u), read8(read, ctx, e + 3u),
                read8(read, ctx, e + 4u), FALSE);
      }
      break;
    case REF_MADT_ENTRY_X2APIC:
      if (elen >= 16u) {
        add_cpu(out, read16(read, ctx, e + 10u),
                read32(read, ctx, e + 4u),
                read8(read, ctx, e + 8u), TRUE);
      }
      break;
    case REF_MADT_ENTRY_IOAPIC:
      if (elen >= 12u && out->ioapic_count < REF_ACPI_MAX_IOAPICS) {
        ref_acpi_ioapic_t *io = &out->ioapics[out->ioapic_count++];
        io->ioapic_id         = read8(read, ctx, e + 2u);
        io->address           = read32(read, ctx, e + 4u);
        io->gsi_base          = read32(read, ctx, e + 8u);
      }
      break;
    case REF_MADT_ENTRY_OVERRIDE:
      if (elen >= 10u)
        out->irq_overrides++;
      break;
    case REF_MADT_ENTRY_LAPIC_OVERRIDE:
      if (elen >= 12u)
        out->lapic_base = read64(read, ctx, e + 4u);
      break;
    default:
      break;
    }
    pos += elen;
  }
  return out->cpu_count > 0u ? REF_OK : REF_ERR_NODEV;
}
