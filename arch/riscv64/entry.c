/**
 * Novus OS - RISC-V 64-bit (RV64) UEFI bring-up entry.
 *
 * The x86_64 kernel core still carries inline assembly, a page-table
 * builder and SMP bring-up that only make sense on x86, so this entry does
 * the part that is genuinely portable: it talks to the firmware through the
 * shared UEFI definitions, reports RV64 CPU identity and the machine's
 * display/memory, and states plainly that the RISC-V kernel core is not
 * finished. It never pretends to boot the x86 kernel.
 *
 * It returns EFI_SUCCESS: the bring-up ran to completion. Returning
 * EFI_UNSUPPORTED made the firmware announce a failed start and then
 * "No bootable option or device was found".
 *
 * Note: lld-link does not accept /machine:riscv64, so this baseline produces
 * an ELF64 image (not a PE32+ EFI application). The UEFI PE32+ conversion is
 * tracked in docs/RISC-V 移植说明.md.
 */

#include "console.h"
#include "cpu.h"
#include "system_info.h"

#define RISCV_TAG "[RISCV64] "

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *st) {
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con;
  riscv64_cpu_info_t               cpu;

  (VOID) ImageHandle;
  if (st == 0) {
    return EFI_INVALID_PARAMETER;
  }
  con = st->ConOut;
  uefi_con_put(con, "\nNovus OS: RISC-V 64 (RV64) UEFI bring-up\n");

  riscv64_cpu_info(&cpu);
  riscv64_boot_prepare();
  uefi_con_put(con, RISCV_TAG "hart=");
  uefi_con_put_dec(con, cpu.mhartid);
  uefi_con_put(con, " MISA=");
  uefi_con_put_hex(con, cpu.misa);
  uefi_con_put(con, " VENDOR=");
  uefi_con_put_hex(con, cpu.mvendorid);
  uefi_con_put(con, "\n");

  uefi_report_memory(con, st->BootServices, RISCV_TAG);
  uefi_report_display(con, st->BootServices, RISCV_TAG);
  uefi_con_put(con, RISCV_TAG
               "port status: UEFI bring-up OK, kernel core still x86_64\n");
  uefi_con_put(con, RISCV_TAG
               "see docs/RISC-V port notes for the remaining work\n");
  return EFI_SUCCESS;
}
