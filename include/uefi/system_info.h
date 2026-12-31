/**
 * Novus OS - the two facts every bring-up port reports: memory and display.
 *
 * Both used to be duplicated per port, and both had the same latent bug in
 * each copy. GetMemoryMap does not fit in a fixed local buffer on a normal
 * machine (the map is well past 64 descriptors), so the call came back
 * EFI_BUFFER_TOO_SMALL, the helper took that as "no memory" and the port
 * printed 0 bytes on hardware with gigabytes installed. This version asks for
 * the size first, allocates that much, and asks again - the protocol's own
 * contract - and treats a short map as an error rather than as zero.
 *
 * These helpers take the boot services table rather than the system table so
 * they stay usable after the console has been left behind.
 */

#ifndef NOVUS_UEFI_SYSTEM_INFO_H
#define NOVUS_UEFI_SYSTEM_INFO_H

#include "console.h"
#include "uefi.h"

typedef struct {
  UINT64 total_bytes;  /* every byte the descriptor map covers */
  UINT64 conventional; /* free memory the kernel could take over */
  UINT64 loader_code;  /* firmware/loader code and data */
  UINT64 descriptor_count;
  int    ok; /* GetMemoryMap succeeded */
} uefi_memory_summary_t;

static inline int uefi_memory_summary(EFI_BOOT_SERVICES     *bs,
                                      uefi_memory_summary_t *out) {
  UINTN                  size      = 0;
  UINTN                  key       = 0;
  UINTN                  desc_size = 0;
  UINT32                 desc_ver  = 0;
  EFI_MEMORY_DESCRIPTOR *map;
  EFI_STATUS             status;
  UINTN                  i;

  if (out == 0) {
    return -1;
  }
  out->total_bytes      = 0;
  out->conventional     = 0;
  out->loader_code      = 0;
  out->descriptor_count = 0;
  out->ok               = 0;
  if (bs == 0 || bs->GetMemoryMap == 0 || bs->AllocatePool == 0 ||
      bs->FreePool == 0) {
    return -1;
  }

  /* First call is expected to fail with EFI_BUFFER_TOO_SMALL and report the
   * size needed. Grow by one descriptor because the map can change under us
   * between the two calls. */
  status = bs->GetMemoryMap(&size, 0, &key, &desc_size, &desc_ver);
  if (status != EFI_BUFFER_TOO_SMALL || desc_size == 0u) {
    return -1;
  }
  size += desc_size * 2u;

  status = bs->AllocatePool(EfiLoaderData, size, (VOID **)&map);
  if (EFI_ERROR(status) || map == 0) {
    return -1;
  }
  status = bs->GetMemoryMap(&size, map, &key, &desc_size, &desc_ver);
  if (EFI_ERROR(status)) {
    bs->FreePool(map);
    return -1;
  }

  if (desc_size < sizeof(EFI_MEMORY_DESCRIPTOR)) {
    bs->FreePool(map);
    return -1;
  }
  out->descriptor_count = size / desc_size;
  for (i = 0; i < out->descriptor_count; i++) {
    const EFI_MEMORY_DESCRIPTOR *d =
      (const EFI_MEMORY_DESCRIPTOR *)((const UINT8 *)map + (UINT64)i * desc_size);
    UINT64 bytes = d->Pages * 4096u;

    out->total_bytes += bytes;
    if (d->Type == EfiConventionalMemory) {
      out->conventional += bytes;
    } else if (d->Type == EfiLoaderCode || d->Type == EfiLoaderData ||
               d->Type == EfiBootServicesCode ||
               d->Type == EfiBootServicesData) {
      out->loader_code += bytes;
    }
  }
  bs->FreePool(map);
  out->ok = 1;
  return 0;
}

static inline VOID uefi_report_memory(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con,
                                      EFI_BOOT_SERVICES               *bs,
                                      const char                      *tag) {
  uefi_memory_summary_t mem;

  if (uefi_memory_summary(bs, &mem) != 0) {
    uefi_con_put(con, tag);
    uefi_con_put(con, "memory map unavailable\n");
    return;
  }
  uefi_con_put(con, tag);
  uefi_con_put(con, "memory ");
  uefi_con_put_dec(con, mem.total_bytes / (1024u * 1024u));
  uefi_con_put(con, " MiB total, ");
  uefi_con_put_dec(con, mem.conventional / (1024u * 1024u));
  uefi_con_put(con, " MiB free, ");
  uefi_con_put_dec(con, mem.descriptor_count);
  uefi_con_put(con, " descriptors\n");
}

static inline VOID uefi_report_display(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con,
                                       EFI_BOOT_SERVICES               *bs,
                                       const char                      *tag) {
  EFI_GUID                              gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
  EFI_GRAPHICS_OUTPUT_PROTOCOL         *gop      = 0;
  UINTN                                 size     = 0;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info     = 0;

  if (bs == 0 || bs->LocateProtocol == 0) {
    return;
  }
  if (EFI_ERROR(bs->LocateProtocol(&gop_guid, 0, (VOID **)&gop)) ||
      gop == 0 || gop->QueryMode == 0 || gop->Mode == 0) {
    uefi_con_put(con, tag);
    uefi_con_put(con, "no Graphics Output Protocol\n");
    return;
  }
  if (EFI_ERROR(gop->QueryMode(gop, gop->Mode->Mode, &size, &info)) ||
      info == 0) {
    uefi_con_put(con, tag);
    uefi_con_put(con, "GOP mode query failed\n");
    return;
  }
  /* Resolution in decimal: "1280x800" reads better than "0x500x0x320". */
  uefi_con_put(con, tag);
  uefi_con_put(con, "display ");
  uefi_con_put_dec(con, (UINT64)info->HorizontalResolution);
  uefi_con_put(con, "x");
  uefi_con_put_dec(con, (UINT64)info->VerticalResolution);
  uefi_con_put(con, " scanline ");
  uefi_con_put_dec(con, (UINT64)info->PixelsPerScanLine);
  uefi_con_put(con, "\n");
}

#endif /* NOVUS_UEFI_SYSTEM_INFO_H */
