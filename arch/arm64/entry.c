/**
 * Novus OS - ARM64 (AArch64) UEFI bring-up entry.
 *
 * The x86_64 kernel core still carries inline assembly, a page-table
 * builder and SMP bring-up that only make sense on x86, so this entry does
 * the part that is genuinely portable: it talks to the firmware through the
 * shared UEFI definitions, reports what the machine looks like (display
 * mode, memory map) and states plainly that the ARM64 kernel core is not
 * finished. It never pretends to boot the x86 kernel.
 *
 * The image is a real PE32+ / ARM64 EFI application: the CI job builds it
 * with clang's aarch64-pc-windows-msvc target and lld-link, and
 * scripts/check_arm64_image.py checks the machine type and subsystem.
 */

#include "cpu.h"

#define ARM64_MEM_DESC_MAX 64u
#define ARM64_GUID_BYTES 16u

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *g_con;

/* The firmware console takes UTF-16; the port prints ASCII only. */
static VOID arm64_put(const char *s) {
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

static VOID arm64_put_hex(UINT64 v) {
  static const char digits[] = "0123456789ABCDEF";
  CHAR16            buf[19];
  UINT32            i;

  for (i = 0; i < 16u; i++) {
    buf[15u - i] = (CHAR16)(UINT8)digits[v & 0xFu];
    v >>= 4;
  }
  buf[16] = 0;
  if (g_con != 0 && g_con->OutputString != 0) {
    g_con->OutputString(g_con, buf);
  }
}

/* Total bytes the firmware reports, summed over the memory map. */
static UINT64 arm64_memory_total(EFI_BOOT_SERVICES *bs) {
  EFI_MEMORY_DESCRIPTOR desc[ARM64_MEM_DESC_MAX];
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

/* The current GOP mode, if the firmware offers one. */
static VOID arm64_report_display(EFI_BOOT_SERVICES *bs) {
  EFI_GUID                              gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
  EFI_GRAPHICS_OUTPUT_PROTOCOL         *gop      = 0;
  UINTN                                 size     = 0;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info     = 0;

  if (bs == 0 || bs->LocateProtocol == 0) {
    return;
  }
  if (EFI_ERROR(bs->LocateProtocol(&gop_guid, 0, (VOID **)&gop)) ||
      gop == 0 || gop->QueryMode == 0) {
    arm64_put("[ARM64] no Graphics Output Protocol\n");
    return;
  }
  if (EFI_ERROR(gop->QueryMode(gop, gop->Mode->Mode, &size, &info)) ||
      info == 0) {
    arm64_put("[ARM64] GOP mode query failed\n");
    return;
  }
  arm64_put("[ARM64] display ");
  arm64_put_hex((UINT64)info->HorizontalResolution);
  arm64_put("x");
  arm64_put_hex((UINT64)info->VerticalResolution);
  arm64_put(" pitch ");
  arm64_put_hex((UINT64)info->PixelsPerScanLine);
  arm64_put("\n");
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *st) {
  arm64_cpu_info_t cpu;
  UINT64           memory;

  (VOID) ImageHandle;
  if (st == 0) {
    return EFI_INVALID_PARAMETER;
  }
  g_con = st->ConOut;
  arm64_put("\nNovus OS: ARM64 (AArch64) UEFI bring-up\n");
  arm64_cpu_info(&cpu);
  arm64_boot_prepare();
  arm64_put("[ARM64] EL");
  arm64_put_hex(cpu.current_el);
  arm64_put(" MIDR=");
  arm64_put_hex(cpu.midr_el1);
  arm64_put(" PFR0=");
  arm64_put_hex(cpu.id_aa64pfr0);
  arm64_put("\n");
  memory = arm64_memory_total(st->BootServices);
  arm64_put("[ARM64] firmware memory ");
  arm64_put_hex(memory);
  arm64_put(" bytes\n");
  arm64_report_display(st->BootServices);
  arm64_put("[ARM64] port status: UEFI bring-up OK, kernel core still x86_64\n");
  arm64_put("[ARM64] see docs/ARM64 移植说明.md for the remaining work\n");
  return EFI_UNSUPPORTED;
}
