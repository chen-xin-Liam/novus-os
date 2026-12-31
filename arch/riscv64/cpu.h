/**
 * Novus OS - RISC-V 64-bit (RV64) CPU primitives.
 *
 * These helpers are compiled ONLY for riscv64 targets. They are the future
 * replacement for the x86-specific inline assembly in kernel/irq.h and
 * kernel/msr.h, and the RV64 counterpart of arch/arm64/cpu.h.
 */

#ifndef NOVUS_ARCH_RISCV64_CPU_H
#define NOVUS_ARCH_RISCV64_CPU_H

#include "uefi/uefi.h"

typedef struct {
  UINT64 mvendorid; /* Implementer JEDEC ID */
  UINT64 marchid;   /* Architecture ID */
  UINT64 mimpid;    /* Implementation ID */
  UINT64 mhartid;   /* Hardware thread ID */
  UINT64 misa;      /* ISA extensions (RV64 = bit 63, C = bit 2, ...) */
  UINT64 mstatus;   /* Machine status / privilege */
} riscv64_cpu_info_t;

#define RISCV64_CSR_MVENDORID 0xF11u
#define RISCV64_CSR_MARCHID 0xF12u
#define RISCV64_CSR_MIMPID 0xF13u
#define RISCV64_CSR_MHARTID 0xF14u
#define RISCV64_CSR_MSTATUS 0x300u
#define RISCV64_CSR_MISA 0x301u

#define RISCV64_MISA_RV64 (1ULL << 63)
#define RISCV64_MISA_C (1u << 2)

/* CSR addresses are 12-bit assembly immediates, so the number has to be
 * baked into the instruction text rather than passed as a register operand. */
#define RISCV64_READ_CSR(csr_num)                                  \
  ({                                                               \
    UINT64 riscv64_csr_v_;                                         \
    __asm__ volatile("csrr %0, " #csr_num : "=r"(riscv64_csr_v_)); \
    riscv64_csr_v_;                                                \
  })

/* Instruction fence: makes prior instruction fetches visible. */
static inline void riscv64_fence_i(void) {
  __asm__ volatile("fence.i" : : : "memory");
}

/* Supervisor TLB / address-translation fence. */
static inline void riscv64_sfence_vma(void) {
  __asm__ volatile("sfence.vma" : : : "memory");
}

static inline void riscv64_wfi(void) {
  __asm__ volatile("wfi" : : : "memory");
}

static inline void riscv64_cpu_info(riscv64_cpu_info_t *out) {
  if (out == 0) {
    return;
  }
  out->mvendorid = RISCV64_READ_CSR(0xF11);
  out->marchid   = RISCV64_READ_CSR(0xF12);
  out->mimpid    = RISCV64_READ_CSR(0xF13);
  out->mhartid   = RISCV64_READ_CSR(0xF14);
  out->misa      = RISCV64_READ_CSR(0x301);
  out->mstatus   = RISCV64_READ_CSR(0x300);
}

/* Early boot hand-off: order the boot state before the kernel takes over. */
VOID riscv64_boot_prepare(VOID);

#endif /* NOVUS_ARCH_RISCV64_CPU_H */
