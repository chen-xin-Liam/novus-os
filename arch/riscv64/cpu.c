/**
 * Novus OS - RISC-V 64-bit CPU bring-up.
 *
 * No firmware calls and no global state: safe to call from the UEFI boot
 * services stage before ExitBootServices as well as from the kernel later.
 */

#include "cpu.h"

VOID riscv64_boot_prepare(VOID) {
  riscv64_fence_i();
  riscv64_sfence_vma();
}
