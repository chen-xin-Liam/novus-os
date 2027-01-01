/**
 * Novus OS - ARM64 Server Edition front end.
 *
 * Headless PE32+/AArch64 UEFI application: reports CPU/memory/firmware over
 * the firmware text console (serial on QEMU virt / AAVMF), starts the
 * software service supervisor and exposes a management shell over ConIn.
 * No GOP mode is required.
 */
#include "platform.h"
#include "arm64_shell.h"

#define SERVER_TAG "[ARM64-SERVER] "

static void server_console_out(void *user, const char *line) {
  arm64_platform_t *p = (arm64_platform_t *)user;
  arm64_platform_puts(p, line);
  arm64_platform_puts(p, "\n");
}

static void server_refresh(arm64_cmd_ctx_t *ctx, arm64_platform_t *p) {
  int ok;
  ctx->current_el = p->cpu.current_el;
  ctx->midr = p->cpu.midr_el1;
  ctx->mpidr = p->cpu.mpidr_el1;
  ctx->pfr0 = p->cpu.id_aa64pfr0;
  ctx->mem_ok = p->mem.ok;
  ctx->mem_total_bytes = p->mem.total_bytes;
  ctx->mem_free_bytes = p->mem.conventional;
  ctx->mem_desc_count = p->mem.descriptor_count;
  ctx->fb_ok = p->gop_ok ? 1 : 0;
  ctx->fb_w = p->gop_ok ? p->fb.width : 0u;
  ctx->fb_h = p->gop_ok ? p->fb.height : 0u;
  ctx->fb_stride = p->gop_ok ? p->fb.stride : 0u;
  ctx->fb_bpp = p->gop_ok ? p->fb.bpp : 0u;
  ctx->uptime_ms = arm64_platform_uptime_ms(p);
  arm64_platform_time(p, &ctx->year, &ctx->month, &ctx->day, &ctx->hour,
                      &ctx->minute, &ctx->second, &ok);
  ctx->time_ok = ok;
}

static void server_banner(arm64_platform_t *p) {
  UINT32 cols = 80u, rows = 25u;

  arm64_platform_puts(p, "\nNovus OS: ARM64 (AArch64) Server Edition\n");
  arm64_platform_puts(p, SERVER_TAG "edition: server (headless text console)\n");
  arm64_platform_puts(p, SERVER_TAG "image: NOVUS-ARM64-SERVER.EFI\n");
  arm64_platform_puts(p, SERVER_TAG "firmware: UEFI revision 0x");
  arm64_platform_put_hex32(p, p->firmware_revision);
  arm64_platform_puts(p, "\n");
  arm64_platform_report_cpu(p, "[ARM64] ");
  arm64_platform_report_mem(p, "[ARM64] ");
  arm64_platform_columns_rows(p, &cols, &rows);
  arm64_platform_puts(p, SERVER_TAG "console ");
  arm64_platform_put_dec(p, cols);
  arm64_platform_puts(p, "x");
  arm64_platform_put_dec(p, rows);
  arm64_platform_puts(p, " text cells, pointer ");
  arm64_platform_puts(p, p->pointer != 0 ? "present" : "not present");
  arm64_platform_puts(p, "\n");
  arm64_platform_puts(p, SERVER_TAG "services: novusd watchdog netd httpd\n");
  arm64_platform_puts(p, SERVER_TAG
                      "commands: help status services service time mem cpu reboot\n");
}

static UINT64 server_run_loop(arm64_platform_t *p, arm64_cmd_ctx_t *ctx) {
  char line[96];
  UINT32 len = 0u;
  UINT64 last_tick = arm64_platform_uptime_ms(p);
  UINT64 last_clock = last_tick;

  arm64_platform_puts(p, "novus-arm64-server> ");
  for (;;) {
    EFI_INPUT_KEY key;
    UINT64 now = arm64_platform_uptime_ms(p);

    if (now - last_tick >= 1000u) {
      last_tick = now;
      arm64_shell_tick_services(ctx);
    }
    if (now - last_clock >= 1000u) {
      last_clock = now;
      server_refresh(ctx, p);
    }
#ifdef NOVUS_ARM64_SMOKE
    if (now >= 1500u) {
      return 0u;
    }
#endif
    if (!arm64_platform_poll_key(p, &key)) {
      arm64_platform_stall(p, 8000u);
      continue;
    }
    if (key.UnicodeChar == 0x0Du || key.UnicodeChar == 0x0Au) {
      arm64_platform_puts(p, "\n");
      line[len] = '\0';
      if (len != 0u) {
        int action;
        server_refresh(ctx, p);
        action = arm64_shell_execute(ctx, line);
        if (action == ARM64_ACT_CLEAR) {
          arm64_platform_clear(p);
          server_banner(p);
        } else if (action == ARM64_ACT_REBOOT) {
          arm64_platform_puts(p, SERVER_TAG "rebooting\n");
#ifdef NOVUS_ARM64_SMOKE
          return (UINT64)ARM64_ACT_REBOOT;
#else
          arm64_platform_reset(p, EfiResetCold);
#endif
        } else if (action == ARM64_ACT_POWEROFF) {
          arm64_platform_puts(p, SERVER_TAG "powering off\n");
#ifdef NOVUS_ARM64_SMOKE
          return (UINT64)ARM64_ACT_POWEROFF;
#else
          arm64_platform_reset(p, EfiResetShutdown);
#endif
        } else if (action == ARM64_ACT_HALT) {
          arm64_platform_puts(p, SERVER_TAG "halted\n");
#ifdef NOVUS_ARM64_SMOKE
          return (UINT64)ARM64_ACT_HALT;
#else
          for (;;) {
            arm64_wfi();
          }
#endif
        }
      }
      len = 0u;
      arm64_platform_puts(p, "novus-arm64-server> ");
    } else if (key.UnicodeChar == 0x08u || key.UnicodeChar == 0x7Fu) {
      if (len > 0u) {
        len--;
        arm64_platform_puts(p, "\b \b");
      }
    } else if (key.UnicodeChar >= 0x20u && key.UnicodeChar < 0x7Fu &&
               len + 1u < sizeof(line)) {
      line[len++] = (char)key.UnicodeChar;
      {
        char ch[2];
        ch[0] = (char)key.UnicodeChar;
        ch[1] = '\0';
        arm64_platform_puts(p, ch);
      }
    }
  }
}

static EFI_STATUS server_edition_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st) {
  arm64_platform_t p;
  arm64_cmd_ctx_t ctx;

  if (arm64_platform_init(&p, image, st) != 0) {
    return EFI_INVALID_PARAMETER;
  }
  arm64_platform_clear(&p);
  arm64_shell_init(&ctx, "Server", 1);
  ctx.out = server_console_out;
  ctx.out_user = &p;
  server_refresh(&ctx, &p);
  server_banner(&p);

#ifdef NOVUS_ARM64_SMOKE
  arm64_shell_execute(&ctx, "status");
  arm64_shell_execute(&ctx, "services");
  arm64_shell_execute(&ctx, "service stop watchdog");
  arm64_shell_execute(&ctx, "service start watchdog");
  arm64_shell_execute(&ctx, "uname");
  (void)server_run_loop(&p, &ctx);
  server_refresh(&ctx, &p);
  arm64_shell_emit(&ctx, "[ARM64-SMOKE] server ok");
  return EFI_SUCCESS;
#else
  arm64_platform_puts(&p, SERVER_TAG "ready\n");
  (void)server_run_loop(&p, &ctx);
  return EFI_SUCCESS;
#endif
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
  return server_edition_main(ImageHandle, SystemTable);
}
