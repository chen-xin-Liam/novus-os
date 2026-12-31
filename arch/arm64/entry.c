/**
 * Novus OS - ARM64 (AArch64) UEFI bring-up entry.
 *
 * The x86_64 kernel core still carries inline assembly, a page-table
 * builder and SMP bring-up that only make sense on x86, so this entry does
 * the part that is genuinely portable: it talks to the firmware through the
 * shared UEFI definitions, reports what the machine looks like (CPU, memory
 * map, display mode) and states plainly that the ARM64 kernel core is not
 * finished. It never pretends to boot the x86 kernel.
 *
 * It returns EFI_SUCCESS. The bring-up ran to completion, and returning
 * EFI_UNSUPPORTED made the firmware report "failed to start ... Unsupported"
 * and then "No bootable option or device was found", which reads as a broken
 * disc rather than as a port without a kernel yet.
 *
 * The image is a real PE32+ / ARM64 EFI application: the CI job builds it
 * with clang's aarch64-pc-windows-msvc target and lld-link, and
 * scripts/check_arm64_image.py checks the machine type and subsystem.
 */

#include "console.h"
#include "cpu.h"
#include "system_info.h"

#define ARM64_TAG "[ARM64] "

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *st) {
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con;
  arm64_cpu_info_t                 cpu;

  (VOID) ImageHandle;
  if (st == 0) {
    return EFI_INVALID_PARAMETER;
  }
  con = st->ConOut;
  uefi_con_put(con, "\nNovus OS: ARM64 (AArch64) UEFI bring-up\n");

  arm64_cpu_info(&cpu);
  arm64_boot_prepare();
  uefi_con_put(con, ARM64_TAG "EL");
  uefi_con_put_dec(con, cpu.current_el);
  uefi_con_put(con, " MIDR=");
  uefi_con_put_hex(con, cpu.midr_el1);
  uefi_con_put(con, " PFR0=");
  uefi_con_put_hex(con, cpu.id_aa64pfr0);
  uefi_con_put(con, "\n");

  uefi_report_memory(con, st->BootServices, ARM64_TAG);
  uefi_report_display(con, st->BootServices, ARM64_TAG);
  uefi_con_put(con, ARM64_TAG
               "port status: UEFI bring-up OK, kernel core still x86_64\n");
  uefi_con_put(con, ARM64_TAG
               "see docs/ARM64 port notes for the remaining work\n");
  return EFI_SUCCESS;
}
