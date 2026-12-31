/**
 * Novus OS - ARM64 (AArch64) CPU bring-up.
 *
 * AArch64 equivalents of the x86 kernel's early device/register layer.
 * No firmware calls and no global state: safe to call from the UEFI boot
 * services stage before ExitBootServices as well as from the kernel later.
 */

#include "cpu.h"

VOID arm64_boot_prepare(VOID) {
  /* Instruction synchronisation after any firmware loader changes, then
   * invalidate any stage-1 translation the firmware may have left behind. */
  arm64_isb();
  arm64_tlbi_vmalle1is();
  arm64_dmb_sy();
}
