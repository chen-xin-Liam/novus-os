/**
 * Novus OS - shared ARM64 UEFI platform layer implementation.
 */
#include "platform.h"
#include "console.h"
#include "gop_fb.h"

static void arm64_zero(void *dst, UINTN n) {
  UINT8 *d = (UINT8 *)dst;
  while (n-- != 0u) {
    *d++ = 0;
  }
}

int arm64_platform_init(arm64_platform_t *p, EFI_HANDLE image,
                        EFI_SYSTEM_TABLE *st) {
  EFI_GUID pointer_guid = EFI_SIMPLE_POINTER_PROTOCOL_GUID;

  if (p == 0 || st == 0) {
    return -1;
  }
  arm64_zero(p, sizeof(*p));
  p->image = image;
  p->st = st;
  p->bs = st->BootServices;
  p->rt = (EFI_RUNTIME_SERVICES *)st->RuntimeServices;
  p->in = (EFI_SIMPLE_TEXT_INPUT_PROTOCOL *)st->ConIn;
  p->out = st->ConOut;
  p->firmware_revision = st->FirmwareRevision;

  if (p->bs != 0 && p->bs->SetWatchdogTimer != 0) {
    (void)p->bs->SetWatchdogTimer(0u, 0u, 0u, (CHAR16 *)0);
  }

  p->counter_hz = arm64_read_cntfrq_el0();
  if (p->counter_hz == 0u || p->counter_hz > 1000000000ULL) {
    p->counter_hz = 1000000u; /* safe fallback: never divide by zero */
  }
  p->counter_boot = arm64_read_cntvct_el0();
  arm64_cpu_info(&p->cpu);
  if (p->bs != 0) {
    (void)uefi_memory_summary(p->bs, &p->mem);
    if (p->bs->LocateProtocol != 0) {
      VOID *ptr = 0;
      if (!EFI_ERROR(p->bs->LocateProtocol(&pointer_guid, 0, &ptr)) &&
          ptr != 0) {
        p->pointer = (EFI_SIMPLE_POINTER_PROTOCOL *)ptr;
      }
    }
  }
  return 0;
}

void arm64_platform_puts(arm64_platform_t *p, const char *s) {
  if (p != 0 && p->out != 0) {
    uefi_con_put(p->out, s);
  }
}

void arm64_platform_put_dec(arm64_platform_t *p, UINT64 v) {
  if (p != 0 && p->out != 0) {
    uefi_con_put_dec(p->out, v);
  }
}

void arm64_platform_put_hex(arm64_platform_t *p, UINT64 v) {
  if (p != 0 && p->out != 0) {
    uefi_con_put_hex(p->out, v);
  }
}

void arm64_platform_put_hex32(arm64_platform_t *p, UINT32 v) {
  if (p != 0 && p->out != 0) {
    uefi_con_put_hex(p->out, (UINT64)v);
  }
}

void arm64_platform_report_cpu(arm64_platform_t *p, const char *tag) {
  arm64_platform_puts(p, tag);
  arm64_platform_puts(p, "EL");
  arm64_platform_put_dec(p, p->cpu.current_el);
  arm64_platform_puts(p, " MIDR=");
  arm64_platform_put_hex(p, p->cpu.midr_el1);
  arm64_platform_puts(p, " MPIDR=");
  arm64_platform_put_hex(p, p->cpu.mpidr_el1);
  arm64_platform_puts(p, " PFR0=");
  arm64_platform_put_hex(p, p->cpu.id_aa64pfr0);
  arm64_platform_puts(p, "\n");
}

void arm64_platform_report_mem(arm64_platform_t *p, const char *tag) {
  if (p->out == 0) {
    return;
  }
  if (!p->mem.ok) {
    arm64_platform_puts(p, tag);
    arm64_platform_puts(p, "memory map unavailable\n");
    return;
  }
  arm64_platform_puts(p, tag);
  arm64_platform_puts(p, "memory ");
  arm64_platform_put_dec(p, p->mem.total_bytes / (1024u * 1024u));
  arm64_platform_puts(p, " MiB total, ");
  arm64_platform_put_dec(p, p->mem.conventional / (1024u * 1024u));
  arm64_platform_puts(p, " MiB free, ");
  arm64_platform_put_dec(p, p->mem.descriptor_count);
  arm64_platform_puts(p, " descriptors\n");
}

void arm64_platform_report_display(arm64_platform_t *p, const char *tag) {
  if (!p->gop_ok) {
    arm64_platform_puts(p, tag);
    arm64_platform_puts(p, "display unavailable (no GOP mode)\n");
    return;
  }
  arm64_platform_puts(p, tag);
  arm64_platform_puts(p, "display ");
  arm64_platform_put_dec(p, p->fb.width);
  arm64_platform_puts(p, "x");
  arm64_platform_put_dec(p, p->fb.height);
  arm64_platform_puts(p, " ");
  arm64_platform_put_dec(p, p->fb.bpp);
  arm64_platform_puts(p, "-bit stride=");
  arm64_platform_put_dec(p, p->fb.stride);
  arm64_platform_puts(p, "\n");
}

int arm64_platform_gop_init(arm64_platform_t *p, UINT32 want_w,
                            UINT32 want_h) {
  EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
  EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
  UINT32 mode = 0;

  p->gop_ok = 0;
  if (p->bs == 0 || p->bs->LocateProtocol == 0) {
    return -1;
  }
  if (EFI_ERROR(p->bs->LocateProtocol(&gop_guid, 0, (VOID **)&gop)) ||
      gop == 0) {
    return -1;
  }
  if (ref_gop_pick_mode(gop, want_w, want_h, &mode) != REF_OK) {
    return -1;
  }
  if (ref_gop_attach(gop, mode, 0, &p->fb) != REF_OK) {
    return -1;
  }
  p->gop = gop;
  p->gop_ok = 1;
  return 0;
}

int arm64_platform_poll_key(arm64_platform_t *p, EFI_INPUT_KEY *key) {
  if (p == 0 || p->in == 0 || p->in->ReadKeyStroke == 0 || key == 0) {
    return 0;
  }
  key->ScanCode = 0;
  key->UnicodeChar = 0;
  if (EFI_ERROR(p->in->ReadKeyStroke(p->in, key))) {
    return 0;
  }
  return (key->ScanCode != 0u || key->UnicodeChar != 0u) ? 1 : 0;
}

int arm64_platform_poll_pointer(arm64_platform_t *p, INT32 *dx, INT32 *dy,
                                int *left, int *right) {
  EFI_SIMPLE_POINTER_STATE state;

  *dx = 0;
  *dy = 0;
  *left = 0;
  *right = 0;
  if (p == 0 || p->pointer == 0 || p->pointer->GetState == 0) {
    return 0;
  }
  state.RelativeMovementX = 0;
  state.RelativeMovementY = 0;
  state.RelativeMovementZ = 0;
  state.LeftButton = FALSE;
  state.RightButton = FALSE;
  if (EFI_ERROR(p->pointer->GetState(p->pointer, &state))) {
    return 0;
  }
  *dx = state.RelativeMovementX;
  *dy = state.RelativeMovementY;
  *left = state.LeftButton ? 1 : 0;
  *right = state.RightButton ? 1 : 0;
  /* Report every successful poll so a button release with zero movement is
   * not lost; callers compare against their previous state. */
  return 1;
}

UINT64 arm64_platform_ticks(const arm64_platform_t *p) {
  return arm64_read_cntvct_el0() - p->counter_boot;
}

UINT64 arm64_platform_uptime_ms(const arm64_platform_t *p) {
  UINT64 ticks = arm64_platform_ticks(p);
  UINT64 hz = p->counter_hz;

  if (hz == 0u) {
    return 0u;
  }
  return (ticks / hz) * 1000u + ((ticks % hz) * 1000u) / hz;
}

void arm64_platform_time(arm64_platform_t *p, UINT32 *year, UINT32 *month,
                         UINT32 *day, UINT32 *hour, UINT32 *minute,
                         UINT32 *second, int *ok) {
  EFI_TIME t;

  *year = 1970;
  *month = 1;
  *day = 1;
  *hour = 0;
  *minute = 0;
  *second = 0;
  *ok = 0;
  if (p == 0 || p->rt == 0 || p->rt->GetTime == 0) {
    return;
  }
  arm64_zero(&t, sizeof(t));
  if (EFI_ERROR(p->rt->GetTime(&t, 0))) {
    return;
  }
  *year = t.Year;
  *month = t.Month;
  *day = t.Day;
  *hour = t.Hour;
  *minute = t.Minute;
  *second = t.Second;
  *ok = (t.Year >= 2000u && t.Month >= 1u && t.Month <= 12u &&
         t.Day >= 1u && t.Day <= 31u && t.Hour < 24u && t.Minute < 60u &&
         t.Second < 60u) ? 1 : 0;
}

void arm64_platform_columns_rows(arm64_platform_t *p, UINT32 *cols,
                                 UINT32 *rows) {
  UINTN c = 80u, r = 25u;

  *cols = 80u;
  *rows = 25u;
  if (p != 0 && p->out != 0 && p->out->QueryMode != 0 &&
      p->out->Mode != 0) {
    if (!EFI_ERROR(p->out->QueryMode(p->out, (UINTN)p->out->Mode->Mode, &c,
                                     &r))) {
      if (c != 0u) {
        *cols = (UINT32)c;
      }
      if (r != 0u) {
        *rows = (UINT32)r;
      }
    }
  }
}

void arm64_platform_clear(arm64_platform_t *p) {
  if (p != 0 && p->out != 0 && p->out->ClearScreen != 0) {
    (void)p->out->ClearScreen(p->out);
    if (p->out->SetCursorPosition != 0) {
      (void)p->out->SetCursorPosition(p->out, 0u, 0u);
    }
  }
}

void arm64_platform_stall(arm64_platform_t *p, UINTN microseconds) {
  if (p != 0 && p->bs != 0 && p->bs->Stall != 0) {
    (void)p->bs->Stall(microseconds);
  }
}

void arm64_platform_reset(arm64_platform_t *p, EFI_RESET_TYPE type) {
  if (p != 0 && p->rt != 0 && p->rt->ResetSystem != 0) {
    (void)p->rt->ResetSystem(type, EFI_SUCCESS, 0u, (VOID *)0);
  }
  for (;;) {
    arm64_wfi();
  }
}
