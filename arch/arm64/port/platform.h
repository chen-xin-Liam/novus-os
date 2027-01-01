/**
 * Novus OS - shared ARM64 UEFI platform layer for the desktop and server
 * editions.
 *
 * Both images boot as PE32+/AArch64 UEFI applications built from the same
 * platform, graphics and command modules; only the front end differs.
 */
#ifndef NOVUS_ARM64_PORT_PLATFORM_H
#define NOVUS_ARM64_PORT_PLATFORM_H

#include "uefi.h"
#include "cpu.h"
#include "system_info.h"
#include "ref_display.h"

typedef struct {
  EFI_HANDLE                        image;
  EFI_SYSTEM_TABLE                 *st;
  EFI_BOOT_SERVICES                *bs;
  EFI_RUNTIME_SERVICES             *rt;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *in;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *out;
  EFI_SIMPLE_POINTER_PROTOCOL      *pointer;
  EFI_GRAPHICS_OUTPUT_PROTOCOL     *gop;
  arm64_cpu_info_t                  cpu;
  uefi_memory_summary_t             mem;
  UINT64                            counter_hz;
  UINT64                            counter_boot;
  UINT32                            firmware_revision;
  BOOLEAN                           gop_ok;
  ref_surface_t                     fb;
} arm64_platform_t;

int  arm64_platform_init(arm64_platform_t *p, EFI_HANDLE image,
                         EFI_SYSTEM_TABLE *st);
void arm64_platform_puts(arm64_platform_t *p, const char *s);
void arm64_platform_put_dec(arm64_platform_t *p, UINT64 v);
void arm64_platform_put_hex(arm64_platform_t *p, UINT64 v);
void arm64_platform_put_hex32(arm64_platform_t *p, UINT32 v);
void arm64_platform_report_cpu(arm64_platform_t *p, const char *tag);
void arm64_platform_report_mem(arm64_platform_t *p, const char *tag);
void arm64_platform_report_display(arm64_platform_t *p, const char *tag);

int  arm64_platform_gop_init(arm64_platform_t *p, UINT32 want_w, UINT32 want_h);
int  arm64_platform_poll_key(arm64_platform_t *p, EFI_INPUT_KEY *key);
int  arm64_platform_poll_pointer(arm64_platform_t *p, INT32 *dx, INT32 *dy,
                                 int *left, int *right);
UINT64 arm64_platform_ticks(const arm64_platform_t *p);
UINT64 arm64_platform_uptime_ms(const arm64_platform_t *p);
void arm64_platform_time(arm64_platform_t *p, UINT32 *year, UINT32 *month,
                         UINT32 *day, UINT32 *hour, UINT32 *minute,
                         UINT32 *second, int *ok);
void arm64_platform_columns_rows(arm64_platform_t *p, UINT32 *cols, UINT32 *rows);
void arm64_platform_clear(arm64_platform_t *p);
void arm64_platform_stall(arm64_platform_t *p, UINTN microseconds);
void arm64_platform_reset(arm64_platform_t *p, EFI_RESET_TYPE type);

#endif /* NOVUS_ARM64_PORT_PLATFORM_H */
