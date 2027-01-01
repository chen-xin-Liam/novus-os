/**
 * Novus OS - ARM64 shared command engine.
 *
 * The desktop terminal window and the headless server console both execute
 * the same command set through this module. It is deliberately free of
 * UEFI calls so the host selftest can exercise it directly.
 */
#ifndef NOVUS_ARM64_PORT_SHELL_H
#define NOVUS_ARM64_PORT_SHELL_H

#include "uefi.h"

#define ARM64_SVC_MAX 4
#define ARM64_HOSTNAME_MAX 32

typedef enum {
  ARM64_ACT_NONE = 0,
  ARM64_ACT_REBOOT,
  ARM64_ACT_POWEROFF,
  ARM64_ACT_HALT,
  ARM64_ACT_CLEAR,
  ARM64_ACT_THEME,
  ARM64_ACT_ACCENT,
  ARM64_ACT_OPEN_ABOUT,
  ARM64_ACT_OPEN_TERMINAL,
  ARM64_ACT_OPEN_SETTINGS,
  ARM64_ACT_OPEN_SYSTEM,
  ARM64_ACT_CLOSE
} arm64_action_t;

typedef struct {
  char   name[16];
  UINT8  running;
  UINT64 starts;
  UINT64 events;
} arm64_svc_t;

typedef void (*arm64_out_fn)(void *user, const char *line);

typedef struct {
  const char *edition;       /* "Desktop" or "Server" */
  const char *version;       /* "0.0.2 (V0.0.2)" */
  int         server_edition;
  char        hostname[ARM64_HOSTNAME_MAX];
  int         theme;         /* 0 dark, 1 light */
  int         accent;        /* 0..4 */
  arm64_svc_t svcs[ARM64_SVC_MAX];
  int         svc_count;
  arm64_out_fn out;
  void       *out_user;

  /* Live hardware snapshot, refreshed by the front end before execute. */
  UINT64 current_el;
  UINT64 midr;
  UINT64 mpidr;
  UINT64 pfr0;
  UINT64 mem_total_bytes;
  UINT64 mem_free_bytes;
  UINT64 mem_desc_count;
  int    mem_ok;
  UINT32 fb_w;
  UINT32 fb_h;
  UINT32 fb_stride;
  UINT8  fb_bpp;
  int    fb_ok;
  UINT64 uptime_ms;
  int    time_ok;
  UINT32 year, month, day, hour, minute, second;
} arm64_cmd_ctx_t;

void arm64_shell_init(arm64_cmd_ctx_t *ctx, const char *edition, int server);
void arm64_shell_emit(arm64_cmd_ctx_t *ctx, const char *text);
int  arm64_shell_execute(arm64_cmd_ctx_t *ctx, const char *line);
void arm64_shell_tick_services(arm64_cmd_ctx_t *ctx);

#endif /* NOVUS_ARM64_PORT_SHELL_H */
