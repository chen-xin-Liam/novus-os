/**
 * Novus OS - LoongArch (LA64) CPU primitives.
 *
 * These helpers are compiled ONLY for LoongArch targets. They are the
 * future replacement for the x86-specific inline assembly in kernel/irq.h
 * and kernel/msr.h, and the LA64 counterpart of arch/arm64/cpu.h and
 * arch/riscv64/cpu.h.
 */

#ifndef NOVUS_ARCH_LOONGARCH_CPU_H
#define NOVUS_ARCH_LOONGARCH_CPU_H

#include "uefi/uefi.h"

/* LoongArch CSR numbers (the generic 0x0/0x4/0x5 encoding). */
#define LOONGARCH_CSR_CPUCFG 0x0004u
#define LOONGARCH_CSR_CRMD 0x0005u
#define LOONGARCH_CSR_ERA 0x0006u
#define LOONGARCH_CSR_TLBRERA 0x0018u

typedef struct {
  UINT64 cpucfg;  /* Processor configuration (base address bits, LA464 features) */
  UINT64 crmd;    /* Current mode */
  UINT64 era;     /* Exception return address */
  UINT64 tlbrera; /* TLB refill exception return address */
  UINT64 prmd;    /* Previous mode */
} loongarch_cpu_info_t;

/* dbar 0: full memory barrier. ibar 0: instruction fence. */
static inline void loongarch_dbar(void) {
  __asm__ volatile("dbar 0" : : : "memory");
}

static inline void loongarch_ibar(void) {
  __asm__ volatile("ibar 0" : : : "memory");
}

/* Wait for an interrupt; the kernel's idle path uses it. */
static inline void loongarch_idle(void) {
  __asm__ volatile("idle 0" : : : "memory");
}

/* Drop the whole TLB and the pipeline behind it. */
static inline void loongarch_tlbflush(void) {
  __asm__ volatile("invtlb 0, $zero, $zero\n\tdbar 0" : : : "memory");
}

/* CSR numbers are 14-bit immediates, so they have to be part of the
 * instruction text rather than a register operand. The two-operand form
 * (rd, csr) is csrrd with rj = $zero, i.e. a read that does not write the
 * CSR back. */
#define LOONGARCH_READ_CSR(csr_num)                                   \
  ({                                                                  \
    UINT64 loongarch_csr_v_;                                          \
    __asm__ volatile("csrrd %0, " #csr_num : "=r"(loongarch_csr_v_)); \
    loongarch_csr_v_;                                                 \
  })

static inline void loongarch_cpu_info(loongarch_cpu_info_t *out) {
  if (out == 0) {
    return;
  }
  out->cpucfg  = LOONGARCH_READ_CSR(0x4);
  out->crmd    = LOONGARCH_READ_CSR(0x5);
  out->era     = LOONGARCH_READ_CSR(0x6);
  out->tlbrera = LOONGARCH_READ_CSR(0x18);
  out->prmd    = out->crmd & 0x7u;
}

/* Early boot hand-off: order the boot state before the kernel takes over. */
VOID loongarch_boot_prepare(VOID);

#endif /* NOVUS_ARCH_LOONGARCH_CPU_H */
