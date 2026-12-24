/**
 * Novus OS - x86-64 AP bring-up reference driver (INIT/SIPI protocol).
 *
 * Port/MMIO operations are supplied through ref_io_t so the sequence can be
 * validated against a simulated local APIC and trampoline page.
 */

#ifndef NOVUS_REF_SMP_AP_H
#define NOVUS_REF_SMP_AP_H

#include "ref_io.h"

#define REF_LAPIC_BASE 0xFEE00000ULL
#define REF_LAPIC_ID 0x20u
#define REF_LAPIC_ICR_LO 0x310u
#define REF_LAPIC_ICR_HI 0x314u

#define REF_LAPIC_DEST_PHYSICAL 0x00000000u
#define REF_LAPIC_DELIV_INIT 0x00000500u
#define REF_LAPIC_DELIV_SIPI 0x00000600u
#define REF_LAPIC_BUSY 0x00001000u

#define REF_SMP_MAX_CPUS 64u
#define REF_SMP_STACK_SIZE 0x4000u

typedef struct {
  ref_io_t io;
  UINT64   lapic_base;
  UINT64   trampoline_addr;
  UINT64   ap_ready_addr;
  UINT32   ap_stacks[REF_SMP_MAX_CPUS];
  UINT32   apic_ids[REF_SMP_MAX_CPUS];
  UINT32   cpu_count;
  UINT32   started;
  UINT32   started_mask;
  UINT8    sipi_vector;
} ref_smp_ap_t;

VOID ref_smp_init(ref_smp_ap_t *smp, const ref_io_t *io, UINT64 lapic_base,
                  UINT64 trampoline_addr, UINT64 ap_ready_addr);
/* Stage the trampoline vector and give each AP a private stack top. */
ref_status_t ref_smp_prepare(ref_smp_ap_t *smp, const UINT32 *apic_ids,
                             UINT32 count, UINT32 stack_base);
/* Wake one AP with INIT + two SIPIs; returns REF_OK when it reports ready. */
ref_status_t ref_smp_start_cpu(ref_smp_ap_t *smp, UINT32 index);
/* Wait until all started CPUs increment the shared online counter. */
ref_status_t ref_smp_wait_online(ref_smp_ap_t *smp, UINT32 timeout_us);

#endif /* NOVUS_REF_SMP_AP_H */
