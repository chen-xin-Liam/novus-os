/**
 * Novus OS - AP bootstrap sequence (clean-room implementation).
 *
 * The 16-bit real-mode trampoline is staged at a page-aligned low address;
 * each AP receives INIT followed by two SIPIs targeting that page, then
 * announces itself through a shared readiness word.
 */

#include "smp_ap.h"

#define REF_SMP_WAIT_SPINS 20000u

static UINT32 lapic_read(const ref_smp_ap_t *s, UINT32 off) {
  return ref_mmio_read32(&s->io, s->lapic_base + off);
}

static VOID lapic_write(const ref_smp_ap_t *s, UINT32 off, UINT32 val) {
  ref_mmio_write32(&s->io, s->lapic_base + off, val);
}

static ref_status_t wait_icr_idle(const ref_smp_ap_t *s) {
  UINT32 i;
  for (i = 0; i < REF_SMP_WAIT_SPINS; ++i) {
    if ((lapic_read(s, REF_LAPIC_ICR_LO) & REF_LAPIC_BUSY) == 0u) {
      return REF_OK;
    }
    ref_delay_us(&s->io, 1u);
  }
  return REF_ERR_TIMEOUT;
}

VOID ref_smp_init(ref_smp_ap_t *smp, const ref_io_t *io, UINT64 lapic_base,
                  UINT64 trampoline_addr, UINT64 ap_ready_addr) {
  if (!smp)
    return;
  *smp = (ref_smp_ap_t){0};
  if (io)
    smp->io = *io;
  smp->lapic_base      = lapic_base ? lapic_base : REF_LAPIC_BASE;
  smp->trampoline_addr = trampoline_addr;
  smp->ap_ready_addr   = ap_ready_addr;
}

ref_status_t ref_smp_prepare(ref_smp_ap_t *smp, const UINT32 *apic_ids,
                             UINT32 count, UINT32 stack_base) {
  UINT32 i;
  if (!smp || !apic_ids || count == 0u || count > REF_SMP_MAX_CPUS) {
    return REF_ERR_INVAL;
  }
  if ((smp->trampoline_addr & 0xFFFu) != 0u)
    return REF_ERR_INVAL;
  smp->cpu_count   = count;
  smp->sipi_vector = (UINT8)(smp->trampoline_addr >> 12);
  /* Place the far-jump target in the trampoline's first two words. */
  ref_mmio_write32(&smp->io, smp->trampoline_addr, 0x0000FFF0u);
  for (i = 0; i < count; ++i) {
    smp->apic_ids[i]  = apic_ids[i];
    smp->ap_stacks[i] = stack_base + (i + 1u) * REF_SMP_STACK_SIZE;
  }
  return REF_OK;
}

ref_status_t ref_smp_start_cpu(ref_smp_ap_t *smp, UINT32 index) {
  UINT32       id, spins;
  ref_status_t rc;

  if (!smp || index >= smp->cpu_count)
    return REF_ERR_INVAL;
  id = smp->apic_ids[index];
  if (id == 0u)
    return REF_ERR_INVAL; /* AP 0 is the BSP */

  rc = wait_icr_idle(smp);
  if (rc != REF_OK)
    return rc;
  lapic_write(smp, REF_LAPIC_ICR_HI, (id & 0xFFu) << 24);
  lapic_write(smp, REF_LAPIC_ICR_LO, REF_LAPIC_DELIV_INIT);
  ref_delay_us(&smp->io, 100u);

  rc = wait_icr_idle(smp);
  if (rc != REF_OK)
    return rc;
  lapic_write(smp, REF_LAPIC_ICR_HI, (id & 0xFFu) << 24);
  lapic_write(smp, REF_LAPIC_ICR_LO,
              REF_LAPIC_DELIV_SIPI | smp->sipi_vector);
  ref_delay_us(&smp->io, 200u);

  rc = wait_icr_idle(smp);
  if (rc != REF_OK)
    return rc;
  lapic_write(smp, REF_LAPIC_ICR_HI, (id & 0xFFu) << 24);
  lapic_write(smp, REF_LAPIC_ICR_LO,
              REF_LAPIC_DELIV_SIPI | smp->sipi_vector);

  for (spins = 0; spins < REF_SMP_WAIT_SPINS; ++spins) {
    UINT32 online = ref_mmio_read32(&smp->io, smp->ap_ready_addr);
    if ((online & (1u << index)) != 0u) {
      smp->started++;
      smp->started_mask |= (1u << index);
      return REF_OK;
    }
    ref_delay_us(&smp->io, 10u);
  }
  return REF_ERR_TIMEOUT;
}

ref_status_t ref_smp_wait_online(ref_smp_ap_t *smp, UINT32 timeout_us) {
  UINT32 waited = 0;
  UINT32 mask;
  if (!smp)
    return REF_ERR_INVAL;
  mask = smp->started_mask;
  while (waited < timeout_us) {
    UINT32 online = ref_mmio_read32(&smp->io, smp->ap_ready_addr);
    if ((online & mask) == mask)
      return REF_OK;
    ref_delay_us(&smp->io, 100u);
    waited += 100u;
  }
  return REF_ERR_TIMEOUT;
}
