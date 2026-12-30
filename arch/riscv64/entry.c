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
 * Note: lld-link does not yet accept /machine:riscv64, so this baseline
 * produces an ELF64 image (not a PE32+ EFI application). The UEFI PE32+
 * conversion is tracked in docs/RISC-V 移植说明.md.
 */

#include "cpu.h"

#define RISCV64_MEM_DESC_MAX 64u

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *g_con;

/* The firmware console takes UTF-16; the port prints ASCII only. */
static VOID riscv64_put(const char *s) {
  CHAR16 buf[128];
  UINT32 n = 0;

  if (g_con == 0 || g_con->OutputString == 0) {
    return;
  }
  while (s[n] != '\0' && n < 120u) {
    buf[n] = (CHAR16)(UINT8)s[n];
    n++;
  }
  buf[n] = 0;
  g_con->OutputString(g_con, buf);
}

static VOID riscv64_put_hex(UINT64 v) {
  static const char digits[] = "0123456789ABCDEF";
  CHAR16            buf[19];
  UINT32            i;

  for (i = 0u; i < 16u; i++) {
    buf[15u - i] = (CHAR16)(UINT8)digits[v & 0xFu];
    v >>= 4;
  }
  buf[16] = 0;
  if (g_con != 0 && g_con->OutputString != 0) {
    g_con->OutputString(g_con, buf);
  }
}

/* Total bytes the firmware reports, summed over the memory map. */
static UINT64 riscv64_memory_total(EFI_BOOT_SERVICES *bs) {
  EFI_MEMORY_DESCRIPTOR desc[RISCV64_MEM_DESC_MAX];
  UINTN                 size      = sizeof(desc);
  UINTN                 key       = 0;
  UINTN                 desc_size = 0;
  UINT32                desc_ver  = 0;
  UINT32                i;
  UINT64                total = 0;

  if (bs == 0 || bs->GetMemoryMap == 0) {
    return 0u;
  }
  if (bs->GetMemoryMap(&size, desc, &key, &desc_size, &desc_ver) !=
      EFI_SUCCESS) {
    return 0u;
  }
  if (desc_size == 0u) {
    desc_size = sizeof(EFI_MEMORY_DESCRIPTOR);
  }
  for (i = 0; i < size / desc_size; i++) {
    const EFI_MEMORY_DESCRIPTOR *d =
      (const EFI_MEMORY_DESCRIPTOR *)((const UINT8 *)desc +
                                      (UINT64)i * desc_size);

    total += d->Pages * 4096u;
  }
  return total;
}

static VOID riscv64_report_display(EFI_BOOT_SERVICES *bs) {
  EFI_GUID                              gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
  EFI_GRAPHICS_OUTPUT_PROTOCOL         *gop      = 0;
  UINTN                                 size     = 0;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info     = 0;

  if (bs == 0 || bs->LocateProtocol == 0) {
    return;
  }
  if (EFI_ERROR(bs->LocateProtocol(&gop_guid, 0, (VOID **)&gop)) ||
      gop == 0 || gop->QueryMode == 0) {
    riscv64_put("[RISCV64] no Graphics Output Protocol\n");
    return;
  }
  if (EFI_ERROR(gop->QueryMode(gop, gop->Mode->Mode, &size, &info)) ||
      info == 0) {
    riscv64_put("[RISCV64] GOP mode query failed\n");
    return;
  }
  riscv64_put("[RISCV64] display ");
  riscv64_put_hex((UINT64)info->HorizontalResolution);
  riscv64_put("x");
  riscv64_put_hex((UINT64)info->VerticalResolution);
  riscv64_put(" pitch ");
  riscv64_put_hex((UINT64)info->PixelsPerScanLine);
  riscv64_put("\n");
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *st) {
  riscv64_cpu_info_t cpu;
  UINT64             memory;

  (VOID) ImageHandle;
  if (st == 0) {
    return EFI_INVALID_PARAMETER;
  }
  g_con = st->ConOut;
  riscv64_put("\nNovus OS: RISC-V 64 (RV64) UEFI bring-up\n");
  riscv64_cpu_info(&cpu);
  riscv64_boot_prepare();
  riscv64_put("[RISCV64] hart=");
  riscv64_put_hex(cpu.mhartid);
  riscv64_put(" MISA=");
  riscv64_put_hex(cpu.misa);
  riscv64_put(" VENDOR=");
  riscv64_put_hex(cpu.mvendorid);
  riscv64_put("\n");
  memory = riscv64_memory_total(st->BootServices);
  riscv64_put("[RISCV64] firmware memory ");
  riscv64_put_hex(memory);
  riscv64_put(" bytes\n");
  riscv64_report_display(st->BootServices);
  riscv64_put("[RISCV64] port status: UEFI bring-up OK, kernel core still x86_64\n");
  riscv64_put("[RISCV64] see docs/RISC-V 移植说明.md for the remaining work\n");
  return EFI_UNSUPPORTED;
}
