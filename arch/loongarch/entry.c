/**
 * Novus OS - LoongArch (LA64) UEFI bring-up entry.
 *
 * The x86_64 kernel core still carries inline assembly, a page-table
 * builder and SMP bring-up that only make sense on x86, so this entry does
 * the part that is genuinely portable: it talks to the firmware through the
 * shared UEFI definitions, reports LA64 CPU identity and the machine's
 * display/memory, and states plainly that the LoongArch kernel core is not
 * finished. It never pretends to boot the x86 kernel.
 *
 * It returns EFI_SUCCESS: the bring-up ran to completion. Returning
 * EFI_UNSUPPORTED made the firmware announce a failed start and then
 * "No bootable option or device was found".
 *
 * Note: lld-link has no LoongArch machine type, so the EFI image is produced
 * by converting an ELF with loongarch64-linux-gnu-objcopy and then adding a
 * .reloc section (scripts/pe_reloc.py); see docs/LoongArch 移植说明.md.
 */

#include "console.h"
#include "cpu.h"
#include "system_info.h"

#define LOONGARCH_TAG "[LA64] "

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *st) {
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con;
  loongarch_cpu_info_t             cpu;

  (VOID) ImageHandle;
  if (st == 0) {
    return EFI_INVALID_PARAMETER;
  }
  con = st->ConOut;
  uefi_con_put(con, "\nNovus OS: LoongArch (LA64) UEFI bring-up\n");

  loongarch_cpu_info(&cpu);
  loongarch_boot_prepare();
  uefi_con_put(con, LOONGARCH_TAG "CPUCFG=");
  uefi_con_put_hex(con, cpu.cpucfg);
  uefi_con_put(con, " CRMD=");
  uefi_con_put_hex(con, cpu.crmd);
  uefi_con_put(con, " ERA=");
  uefi_con_put_hex(con, cpu.era);
  uefi_con_put(con, "\n");

  uefi_report_memory(con, st->BootServices, LOONGARCH_TAG);
  uefi_report_display(con, st->BootServices, LOONGARCH_TAG);
  uefi_con_put(con, LOONGARCH_TAG
               "port status: UEFI bring-up OK, kernel core still x86_64\n");
  uefi_con_put(con, LOONGARCH_TAG
               "see docs/LoongArch port notes for the remaining work\n");
  return EFI_SUCCESS;
}
