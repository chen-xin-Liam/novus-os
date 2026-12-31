/**
 * Novus OS - ARM64 shared command engine implementation.
 */
#include "arm64_shell.h"


static int sh_streq(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    if (*a != *b) {
      return 0;
    }
    a++;
    b++;
  }
  return *a == *b;
}

static char sh_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static void sh_copy(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;
  if (cap == 0u) {
    return;
  }
  while (src[i] != '\0' && i + 1u < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static char *sh_append(char *p, const char *end, const char *s) {
  while (*s != '\0' && p < end) {
    *p++ = *s++;
  }
  if (p < end) {
    *p = '\0';
  }
  return p;
}

static char *sh_append_dec(char *p, const char *end, UINT64 v) {
  char tmp[24];
  UINT32 i = 0, j;
  if (v == 0u) {
    return sh_append(p, end, "0");
  }
  while (v != 0u && i < 20u) {
    tmp[i++] = (char)('0' + (char)(v % 10u));
    v /= 10u;
  }
  for (j = 0; j < i && p < end - 1; j++) {
    *p++ = tmp[i - 1u - j];
  }
  if (p < end) {
    *p = '\0';
  }
  return p;
}

static char *sh_append_hex(char *p, const char *end, UINT64 v, UINT32 digits) {
  static const char hex[] = "0123456789ABCDEF";
  UINT32 i;
  for (i = 0; i < digits && p < end - 1; i++) {
    UINT32 shift = (digits - 1u - i) * 4u;
    *p++ = hex[(v >> shift) & 0xFu];
  }
  if (p < end) {
    *p = '\0';
  }
  return p;
}

static char *sh_append_pad2(char *p, const char *end, UINT32 v) {
  char tmp[8];
  UINT32 i = 0;
  if (v > 99u) {
    v = 99u;
  }
  if (v < 10u) {
    tmp[i++] = '0';
  }
  if (v >= 10u) {
    tmp[i++] = (char)('0' + (char)(v / 10u));
  }
  tmp[i++] = (char)('0' + (char)(v % 10u));
  tmp[i] = '\0';
  return sh_append(p, end, tmp);
}

void arm64_shell_emit(arm64_cmd_ctx_t *ctx, const char *text) {
  if (ctx != 0 && ctx->out != 0) {
    ctx->out(ctx->out_user, text);
  }
}

static arm64_svc_t *svc_find(arm64_cmd_ctx_t *ctx, const char *name,
                             int *index) {
  int i;
  for (i = 0; i < ctx->svc_count; i++) {
    if (sh_streq(ctx->svcs[i].name, name)) {
      if (index != 0) {
        *index = i;
      }
      return &ctx->svcs[i];
    }
  }
  return 0;
}

static arm64_svc_t *svc_add(arm64_cmd_ctx_t *ctx, const char *name,
                            UINT8 running) {
  arm64_svc_t *s;
  if (ctx->svc_count >= ARM64_SVC_MAX) {
    return 0;
  }
  s = &ctx->svcs[ctx->svc_count++];
  sh_copy(s->name, (UINT32)sizeof(s->name), name);
  s->running = running;
  s->starts = running ? 1u : 0u;
  s->events = 0u;
  return s;
}

void arm64_shell_init(arm64_cmd_ctx_t *ctx, const char *edition, int server) {
  UINT32 i;
  UINT8 *b = (UINT8 *)ctx;

  /* Callers populate hardware fields before calling init? Preserve live
   * snapshot fields while resetting command state. */
  for (i = 0; i < (UINT32)sizeof(*ctx); i++) {
    b[i] = 0;
  }
  ctx->edition = edition;
  ctx->version = "0.0.2 (V0.0.2)";
  ctx->server_edition = server;
  sh_copy(ctx->hostname, ARM64_HOSTNAME_MAX, "novus-arm64");
  ctx->theme = 0;
  ctx->accent = 0;
  ctx->svc_count = 0;
  svc_add(ctx, "novusd", 1u);
  svc_add(ctx, "watchdog", 1u);
  if (server) {
    svc_add(ctx, "netd", 1u);
    svc_add(ctx, "httpd", 1u);
  } else {
    svc_add(ctx, "wm", 1u);
  }
}

void arm64_shell_tick_services(arm64_cmd_ctx_t *ctx) {
  int i;
  for (i = 0; i < ctx->svc_count; i++) {
    if (ctx->svcs[i].running) {
      ctx->svcs[i].events++;
    }
  }
}

static void emit_help(arm64_cmd_ctx_t *ctx) {
  arm64_shell_emit(ctx, "Commands:");
  arm64_shell_emit(ctx, "  help ver uname arch cpu mem fb");
  arm64_shell_emit(ctx, "  time uptime hostname [name]");
  arm64_shell_emit(ctx, "  status services service <start|stop|restart> <name>");
  arm64_shell_emit(ctx, "  theme accent open <about|terminal|settings|system>");
  arm64_shell_emit(ctx, "  echo <text> clear close");
  arm64_shell_emit(ctx, "  reboot poweroff halt");
}

static void emit_status(arm64_cmd_ctx_t *ctx) {
  char line[160] = "";
  char *p, *end = line + sizeof(line) - 1u;
  int i, running = 0;

  for (i = 0; i < ctx->svc_count; i++) {
    if (ctx->svcs[i].running) {
      running++;
    }
  }
  p = line;
  p = sh_append(p, end, "edition=");
  p = sh_append(p, end, ctx->edition);
  p = sh_append(p, end, " host=");
  p = sh_append(p, end, ctx->hostname);
  p = sh_append(p, end, " services=");
  p = sh_append_dec(p, end, (UINT64)running);
  p = sh_append(p, end, "/");
  p = sh_append_dec(p, end, (UINT64)ctx->svc_count);
  arm64_shell_emit(ctx, line);

  p = line;
  p = sh_append(p, end, "arch=AArch64 EL");
  p = sh_append_dec(p, end, ctx->current_el);
  p = sh_append(p, end, " mem=");
  if (ctx->mem_ok) {
    p = sh_append_dec(p, end, ctx->mem_free_bytes / (1024u * 1024u));
    p = sh_append(p, end, "/");
    p = sh_append_dec(p, end, ctx->mem_total_bytes / (1024u * 1024u));
    p = sh_append(p, end, " MiB free");
  } else {
    p = sh_append(p, end, "unavailable");
  }
  arm64_shell_emit(ctx, line);

  p = line;
  p = sh_append(p, end, "display=");
  if (ctx->fb_ok) {
    p = sh_append_dec(p, end, ctx->fb_w);
    p = sh_append(p, end, "x");
    p = sh_append_dec(p, end, ctx->fb_h);
    p = sh_append(p, end, " ");
    p = sh_append_dec(p, end, ctx->fb_bpp);
    p = sh_append(p, end, "-bit");
  } else {
    p = sh_append(p, end, "headless");
  }
  p = sh_append(p, end, " uptime=");
  p = sh_append_dec(p, end, ctx->uptime_ms / 1000u);
  p = sh_append(p, end, "s");
  arm64_shell_emit(ctx, line);
}

static void emit_services(arm64_cmd_ctx_t *ctx) {
  char line[96] = "";
  int i;
  for (i = 0; i < ctx->svc_count; i++) {
    char *p = line;
    char *end = line + sizeof(line) - 1u;
    p = sh_append(p, end, ctx->svcs[i].name);
    p = sh_append(p, end, ": ");
    p = sh_append(p, end, ctx->svcs[i].running ? "running" : "stopped");
    p = sh_append(p, end, " starts=");
    p = sh_append_dec(p, end, ctx->svcs[i].starts);
    p = sh_append(p, end, " events=");
    p = sh_append_dec(p, end, ctx->svcs[i].events);
    arm64_shell_emit(ctx, line);
  }
}

static void emit_cpu(arm64_cmd_ctx_t *ctx) {
  char line[120] = "";
  char *p = line;
  char *end = line + sizeof(line) - 1u;
  p = sh_append(p, end, "EL");
  p = sh_append_dec(p, end, ctx->current_el);
  p = sh_append(p, end, " MIDR=0x");
  p = sh_append_hex(p, end, ctx->midr, 16u);
  p = sh_append(p, end, " MPIDR=0x");
  p = sh_append_hex(p, end, ctx->mpidr, 16u);
  arm64_shell_emit(ctx, line);
  p = line;
  p = sh_append(p, end, "PFR0=0x");
  p = sh_append_hex(p, end, ctx->pfr0, 16u);
  arm64_shell_emit(ctx, line);
}

static void emit_mem(arm64_cmd_ctx_t *ctx) {
  char line[120] = "";
  char *p = line;
  char *end = line + sizeof(line) - 1u;
  if (!ctx->mem_ok) {
    arm64_shell_emit(ctx, "memory map unavailable");
    return;
  }
  p = sh_append(p, end, "memory ");
  p = sh_append_dec(p, end, ctx->mem_total_bytes / (1024u * 1024u));
  p = sh_append(p, end, " MiB total, ");
  p = sh_append_dec(p, end, ctx->mem_free_bytes / (1024u * 1024u));
  p = sh_append(p, end, " MiB free, ");
  p = sh_append_dec(p, end, ctx->mem_desc_count);
  p = sh_append(p, end, " descriptors");
  arm64_shell_emit(ctx, line);
}

static void emit_fb(arm64_cmd_ctx_t *ctx) {
  char line[120] = "";
  char *p = line;
  char *end = line + sizeof(line) - 1u;
  if (!ctx->fb_ok) {
    arm64_shell_emit(ctx, "framebuffer: headless (no GOP surface)");
    return;
  }
  p = sh_append(p, end, "framebuffer ");
  p = sh_append_dec(p, end, ctx->fb_w);
  p = sh_append(p, end, "x");
  p = sh_append_dec(p, end, ctx->fb_h);
  p = sh_append(p, end, " ");
  p = sh_append_dec(p, end, ctx->fb_bpp);
  p = sh_append(p, end, "-bit stride=");
  p = sh_append_dec(p, end, ctx->fb_stride);
  arm64_shell_emit(ctx, line);
}

static void emit_time(arm64_cmd_ctx_t *ctx) {
  char line[64] = "";
  char *p = line;
  char *end = line + sizeof(line) - 1u;
  if (!ctx->time_ok) {
    arm64_shell_emit(ctx, "time: firmware RTC unavailable");
    return;
  }
  p = sh_append_dec(p, end, ctx->year);
  p = sh_append(p, end, "-");
  p = sh_append_pad2(p, end, ctx->month);
  p = sh_append(p, end, "-");
  p = sh_append_pad2(p, end, ctx->day);
  p = sh_append(p, end, " ");
  p = sh_append_pad2(p, end, ctx->hour);
  p = sh_append(p, end, ":");
  p = sh_append_pad2(p, end, ctx->minute);
  p = sh_append(p, end, ":");
  p = sh_append_pad2(p, end, ctx->second);
  arm64_shell_emit(ctx, line);
}

static void trim_leading(char **s) {
  while (**s == ' ' || **s == '\t') {
    (*s)++;
  }
}

static void copy_word(char *dst, UINT32 cap, char **src) {
  UINT32 i = 0;
  trim_leading(src);
  while (**src != '\0' && **src != ' ' && **src != '\t' && i + 1u < cap) {
    dst[i++] = **src;
    (*src)++;
  }
  dst[i] = '\0';
}

int arm64_shell_execute(arm64_cmd_ctx_t *ctx, const char *line) {
  char cmd[20];
  char arg1[32];
  char arg2[32];
  const char *rest;
  char *p;
  UINT32 i;

  if (ctx == 0 || line == 0) {
    return ARM64_ACT_NONE;
  }
  p = (char *)line;
  trim_leading(&p);
  if (*p == '\0') {
    return ARM64_ACT_NONE;
  }
  copy_word(cmd, (UINT32)sizeof(cmd), &p);
  for (i = 0; cmd[i] != '\0'; i++) {
    cmd[i] = sh_lower(cmd[i]);
  }
  trim_leading(&p);
  rest = p;

  if (sh_streq(cmd, "help")) {
    emit_help(ctx);
  } else if (sh_streq(cmd, "ver") || sh_streq(cmd, "version")) {
    char buf[96] = "";
    char *q = buf;
    char *end = buf + sizeof(buf) - 1u;
    q = sh_append(q, end, "Novus OS ");
    q = sh_append(q, end, ctx->version);
    q = sh_append(q, end, " ARM64 ");
    q = sh_append(q, end, ctx->edition);
    arm64_shell_emit(ctx, buf);
  } else if (sh_streq(cmd, "uname")) {
    arm64_shell_emit(ctx, "NovusOS novus-arm64 0.0.2 AArch64");
  } else if (sh_streq(cmd, "arch")) {
    char buf[96] = "";
    char *q = buf;
    char *end = buf + sizeof(buf) - 1u;
    q = sh_append(q, end, "aarch64 (AArch64 / ARMv8-A) edition=");
    q = sh_append(q, end, ctx->edition);
    arm64_shell_emit(ctx, buf);
  } else if (sh_streq(cmd, "cpu")) {
    emit_cpu(ctx);
  } else if (sh_streq(cmd, "mem")) {
    emit_mem(ctx);
  } else if (sh_streq(cmd, "fb")) {
    emit_fb(ctx);
  } else if (sh_streq(cmd, "time")) {
    emit_time(ctx);
  } else if (sh_streq(cmd, "uptime")) {
    char buf[64] = "";
    char *q = buf;
    char *end = buf + sizeof(buf) - 1u;
    q = sh_append(q, end, "up ");
    q = sh_append_dec(q, end, ctx->uptime_ms / 1000u);
    q = sh_append(q, end, "s (");
    q = sh_append_dec(q, end, ctx->uptime_ms % 1000u);
    q = sh_append(q, end, " ms)");
    arm64_shell_emit(ctx, buf);
  } else if (sh_streq(cmd, "hostname")) {
    char hname[ARM64_HOSTNAME_MAX];
    UINT32 n;
    if (*p == '\0') {
      arm64_shell_emit(ctx, ctx->hostname);
    } else {
      sh_copy(hname, ARM64_HOSTNAME_MAX, p);
      n = (UINT32)0;
      while (hname[n] != '\0') {
        n++;
      }
      while (n > 0u && (hname[n - 1u] == ' ' || hname[n - 1u] == '\t')) {
        hname[--n] = '\0';
      }
      if (n > 0u) {
        sh_copy(ctx->hostname, ARM64_HOSTNAME_MAX, hname);
      }
      arm64_shell_emit(ctx, ctx->hostname);
    }
  } else if (sh_streq(cmd, "status")) {
    emit_status(ctx);
  } else if (sh_streq(cmd, "services")) {
    emit_services(ctx);
  } else if (sh_streq(cmd, "service")) {
    int idx = -1;
    arm64_svc_t *svc;
    copy_word(arg1, (UINT32)sizeof(arg1), &p);
    copy_word(arg2, (UINT32)sizeof(arg2), &p);
    for (i = 0; arg1[i] != '\0'; i++) {
      arg1[i] = sh_lower(arg1[i]);
    }
    for (i = 0; arg2[i] != '\0'; i++) {
      arg2[i] = sh_lower(arg2[i]);
    }
    if (arg1[0] == '\0' || arg2[0] == '\0') {
      arm64_shell_emit(ctx, "usage: service <start|stop|restart> <name>");
    } else {
      svc = svc_find(ctx, arg2, &idx);
      if (svc == 0) {
        arm64_shell_emit(ctx, "service: unknown service");
      } else if (sh_streq(arg1, "start")) {
        if (!svc->running) {
          svc->running = 1u;
          svc->starts++;
        }
        arm64_shell_emit(ctx, "service started");
      } else if (sh_streq(arg1, "stop")) {
        svc->running = 0u;
        arm64_shell_emit(ctx, "service stopped");
      } else if (sh_streq(arg1, "restart")) {
        svc->running = 1u;
        svc->starts++;
        arm64_shell_emit(ctx, "service restarted");
      } else if (sh_streq(arg1, "status")) {
        arm64_shell_emit(ctx, svc->running ? "running" : "stopped");
      } else {
        arm64_shell_emit(ctx, "usage: service <start|stop|restart> <name>");
      }
      (void)idx;
    }
  } else if (sh_streq(cmd, "theme")) {
    ctx->theme = ctx->theme ? 0 : 1;
    arm64_shell_emit(ctx, ctx->theme ? "theme: light" : "theme: dark");
    return ARM64_ACT_THEME;
  } else if (sh_streq(cmd, "accent")) {
    ctx->accent = (ctx->accent + 1) % 5;
    arm64_shell_emit(ctx, "accent: cycled");
    return ARM64_ACT_ACCENT;
  } else if (sh_streq(cmd, "open")) {
    copy_word(arg1, (UINT32)sizeof(arg1), &p);
    for (i = 0; arg1[i] != '\0'; i++) {
      arg1[i] = sh_lower(arg1[i]);
    }
    if (sh_streq(arg1, "about")) {
      return ARM64_ACT_OPEN_ABOUT;
    } else if (sh_streq(arg1, "terminal")) {
      return ARM64_ACT_OPEN_TERMINAL;
    } else if (sh_streq(arg1, "settings")) {
      return ARM64_ACT_OPEN_SETTINGS;
    } else if (sh_streq(arg1, "system")) {
      return ARM64_ACT_OPEN_SYSTEM;
    } else {
      arm64_shell_emit(ctx, "usage: open <about|terminal|settings|system>");
    }
  } else if (sh_streq(cmd, "about")) {
    return ARM64_ACT_OPEN_ABOUT;
  } else if (sh_streq(cmd, "close")) {
    return ARM64_ACT_CLOSE;
  } else if (sh_streq(cmd, "echo")) {
    arm64_shell_emit(ctx, rest);
  } else if (sh_streq(cmd, "clear")) {
    return ARM64_ACT_CLEAR;
  } else if (sh_streq(cmd, "reboot")) {
    return ARM64_ACT_REBOOT;
  } else if (sh_streq(cmd, "poweroff") || sh_streq(cmd, "shutdown")) {
    return ARM64_ACT_POWEROFF;
  } else if (sh_streq(cmd, "halt")) {
    return ARM64_ACT_HALT;
  } else {
    char buf[96] = "";
    char *q = buf;
    char *end = buf + sizeof(buf) - 1u;
    q = sh_append(q, end, "unknown command: ");
    q = sh_append(q, end, cmd);
    q = sh_append(q, end, " (try help)");
    arm64_shell_emit(ctx, buf);
  }
  return ARM64_ACT_NONE;
}
