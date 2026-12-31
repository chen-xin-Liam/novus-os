/**
 * Novus OS - LoongArch (LA64) CPU bring-up.
 *
 * No firmware calls and no global state: safe to call from the UEFI boot
 * services stage before ExitBootServices as well as from the kernel later.
 */

#include "cpu.h"

VOID loongarch_boot_prepare(VOID) {
  loongarch_ibar();
  loongarch_tlbflush();
  loongarch_dbar();
}
