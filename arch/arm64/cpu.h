/**
 * Novus OS - ARM64 (AArch64) CPU primitives.
 *
 * These helpers are compiled ONLY for AArch64 targets. They give the future
 * ARM64 kernel its own barrier, TLB and system-register layer, replacing the
 * x86-specific inline assembly in kernel/irq.h and kernel/msr.h.
 */

#ifndef NOVUS_ARCH_ARM64_CPU_H
#define NOVUS_ARCH_ARM64_CPU_H

#include "uefi/uefi.h"

typedef struct {
  UINT64 midr_el1;    /* Implementer / Variant / Architecture / Part / Revision */
  UINT64 mpidr_el1;   /* Affinity and multi-core identification */
  UINT64 current_el;  /* Current exception level (bits 3:2 of CurrentEL) */
  UINT64 id_aa64pfr0; /* EL0..EL3 support and FP/SIMD/SVE features */
} arm64_cpu_info_t;

/* Ordering and cache/TLB maintenance. */
static inline void arm64_dmb_sy(void) {
  __asm__ volatile("dmb sy" : : : "memory");
}

static inline void arm64_isb(void) {
  __asm__ volatile("isb" : : : "memory");
}

static inline void arm64_wfi(void) {
  __asm__ volatile("wfi" : : : "memory");
}

/* Invalidate all stage-1 TLB entries at EL1 and inner-shareable cores. */
static inline void arm64_tlbi_vmalle1is(void) {
  __asm__ volatile("tlbi vmalle1is\n\tdsb nsh\n\tisb" : : : "memory");
}

static inline UINT64 arm64_read_midr_el1(void) {
  UINT64 v;
  __asm__ volatile("mrs %0, MIDR_EL1" : "=r"(v));
  return v;
}

static inline UINT64 arm64_read_mpidr_el1(void) {
  UINT64 v;
  __asm__ volatile("mrs %0, MPIDR_EL1" : "=r"(v));
  return v;
}

static inline UINT64 arm64_read_current_el(void) {
  UINT64 v;
  __asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
  return (v >> 2u) & 3u;
}

static inline UINT64 arm64_read_id_aa64pfr0_el1(void) {
  UINT64 v;
  __asm__ volatile("mrs %0, ID_AA64PFR0_EL1" : "=r"(v));
  return v;
}

/* Generic timer counters. CNTVCT_EL0 is the virtual counter used for
 * monotonic time; CNTFRQ_EL0 reports its frequency in Hz. */
static inline UINT64 arm64_read_cntfrq_el0(void) {
  UINT64 v;
  __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(v));
  return v;
}

static inline UINT64 arm64_read_cntvct_el0(void) {
  UINT64 v;
  __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(v));
  return v;
}

static inline UINT64 arm64_read_cntpct_el0(void) {
  UINT64 v;
  __asm__ volatile("isb\n\tmrs %0, CNTPCT_EL0" : "=r"(v));
  return v;
}

static inline VOID arm64_install_vectors(const VOID *table) {
  __asm__ volatile("msr VBAR_EL1, %0\n\tisb" : : "r"(table) : "memory");
}

static inline UINT64 arm64_read_vbar_el1(void) {
  UINT64 v;
  __asm__ volatile("mrs %0, VBAR_EL1" : "=r"(v));
  return v;
}

/* Collect the registers that decide whether this core can run the kernel. */
static inline void arm64_cpu_info(arm64_cpu_info_t *out) {
  if (out == 0) {
    return;
  }
  out->midr_el1    = arm64_read_midr_el1();
  out->mpidr_el1   = arm64_read_mpidr_el1();
  out->current_el  = arm64_read_current_el();
  out->id_aa64pfr0 = arm64_read_id_aa64pfr0_el1();
}

/* Build the EL1 page-table root and exception hand-off stub. */
VOID arm64_boot_prepare(VOID);

#endif /* NOVUS_ARCH_ARM64_CPU_H */
