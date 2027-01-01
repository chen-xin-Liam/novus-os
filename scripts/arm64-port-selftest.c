/*
 * Host regression tests for the ARM64 port shared layers:
 *   - arch/arm64/port/arm64_shell.c (shared Desktop/Server command engine)
 *   - arch/arm64/port/gfx.c        (framebuffer drawing + 5x7 text)
 *   - drivers/reference/display/surface.c (surface clipping/packing)
 */
#include <stdio.h>
#include <string.h>

#include "arm64_shell.h"
#include "gfx.h"

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                          \
  do {                                                                       \
    g_checks++;                                                              \
    if (!(cond)) {                                                           \
      g_failures++;                                                          \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
    }                                                                        \
  } while (0)

typedef struct {
  char lines[64][160];
  int count;
} capture_t;

static void capture_out(void *user, const char *line) {
  capture_t *cap = (capture_t *)user;
  if (cap->count < 64) {
    strncpy(cap->lines[cap->count], line, sizeof(cap->lines[0]) - 1u);
    cap->lines[cap->count][sizeof(cap->lines[0]) - 1u] = '\0';
    cap->count++;
  }
}

static void capture_reset(capture_t *cap) {
  memset(cap, 0, sizeof(*cap));
}

static int cap_has(const capture_t *cap, const char *needle) {
  int i;
  for (i = 0; i < cap->count; i++) {
    if (strstr(cap->lines[i], needle) != NULL) {
      return 1;
    }
  }
  return 0;
}

static int svc_index(const arm64_cmd_ctx_t *ctx, const char *name) {
  int i;
  for (i = 0; i < ctx->svc_count; i++) {
    if (strcmp(ctx->svcs[i].name, name) == 0) {
      return i;
    }
  }
  return -1;
}

static void test_shell(void) {
  arm64_cmd_ctx_t ctx;
  capture_t cap;
  int idx;

  memset(&ctx, 0, sizeof(ctx));
  capture_reset(&cap);
  arm64_shell_init(&ctx, "Desktop", 0);
  ctx.out = capture_out;
  ctx.out_user = &cap;

  CHECK(ctx.svc_count == 3);
  CHECK(strcmp(ctx.hostname, "novus-arm64") == 0);
  CHECK(strcmp(ctx.version, "0.0.2 (V0.0.2)") == 0);
  CHECK(svc_index(&ctx, "novusd") >= 0);
  CHECK(svc_index(&ctx, "watchdog") >= 0);
  CHECK(svc_index(&ctx, "wm") >= 0);
  idx = svc_index(&ctx, "wm");
  CHECK(idx >= 0 && ctx.svcs[idx].running == 1u && ctx.svcs[idx].starts == 1u);

  /* Server profile adds netd/httpd and reports itself in ver/arch/status. */
  memset(&ctx, 0, sizeof(ctx));
  capture_reset(&cap);
  arm64_shell_init(&ctx, "Server", 1);
  ctx.out = capture_out;
  ctx.out_user = &cap;
  CHECK(ctx.svc_count == 4);
  CHECK(svc_index(&ctx, "netd") >= 0 && svc_index(&ctx, "httpd") >= 0);
  ctx.current_el = 2u;
  ctx.midr = 0x410FD03400000000ULL;
  ctx.mpidr = 0x80000000ULL;
  ctx.pfr0 = 0x0011001100110011ULL;
  ctx.mem_ok = 1;
  ctx.mem_total_bytes = 1024ULL * 1024ULL * 1024ULL;
  ctx.mem_free_bytes = 512ULL * 1024ULL * 1024ULL;
  ctx.mem_desc_count = 9u;
  ctx.fb_ok = 1;
  ctx.fb_w = 1920u;
  ctx.fb_h = 1080u;
  ctx.fb_stride = 7680u;
  ctx.fb_bpp = 32u;
  ctx.uptime_ms = 12345u;
  ctx.time_ok = 1;
  ctx.year = 2027u;
  ctx.month = 1u;
  ctx.day = 1u;
  ctx.hour = 9u;
  ctx.minute = 5u;
  ctx.second = 3u;

  CHECK(arm64_shell_execute(&ctx, "ver") == ARM64_ACT_NONE);
  CHECK(cap.count == 1);
  CHECK(strcmp(cap.lines[0], "Novus OS 0.0.2 (V0.0.2) ARM64 Server") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "uname") == ARM64_ACT_NONE);
  CHECK(cap.count == 1);
  CHECK(strcmp(cap.lines[0], "NovusOS novus-arm64 0.0.2 AArch64") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "arch") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "aarch64 (AArch64 / ARMv8-A) edition=Server") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "hostname") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "novus-arm64") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "hostname  edge-01 ") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "edge-01") == 0);
  CHECK(strcmp(ctx.hostname, "edge-01") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "  STATUS") == ARM64_ACT_NONE);
  CHECK(cap.count == 3);
  CHECK(strcmp(cap.lines[0], "edition=Server host=edge-01 services=4/4") == 0);
  CHECK(strcmp(cap.lines[1], "arch=AArch64 EL2 mem=512/1024 MiB free") == 0);
  CHECK(strcmp(cap.lines[2], "display=1920x1080 32-bit uptime=12s") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "cpu") == ARM64_ACT_NONE);
  CHECK(cap.count == 2);
  CHECK(strcmp(cap.lines[0],
               "EL2 MIDR=0x410FD03400000000 MPIDR=0x0000000080000000") == 0);
  CHECK(strcmp(cap.lines[1], "PFR0=0x0011001100110011") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "mem") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0],
               "memory 1024 MiB total, 512 MiB free, 9 descriptors") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "fb") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "framebuffer 1920x1080 32-bit stride=7680") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "time") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "2027-01-01 09:05:03") == 0);

  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "uptime") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "up 12s (345 ms)") == 0);

  /* Headless / missing-hardware branches. */
  ctx.mem_ok = 0;
  ctx.fb_ok = 0;
  ctx.time_ok = 0;
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "mem") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "memory map unavailable") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "fb") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "framebuffer: headless (no GOP surface)") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "time") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "time: firmware RTC unavailable") == 0);

  /* Service lifecycle + accounting. */
  idx = svc_index(&ctx, "watchdog");
  CHECK(idx >= 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "service stop watchdog") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "service stopped") == 0);
  CHECK(ctx.svcs[idx].running == 0u);
  arm64_shell_tick_services(&ctx);
  CHECK(ctx.svcs[idx].events == 0u);
  CHECK(ctx.svcs[svc_index(&ctx, "novusd")].events == 1u);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "service start watchdog") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "service started") == 0);
  CHECK(ctx.svcs[idx].running == 1u && ctx.svcs[idx].starts == 2u);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "service restart watchdog") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "service restarted") == 0);
  CHECK(ctx.svcs[idx].starts == 3u);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "service stop nope") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "service: unknown service") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "service") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "usage: service <start|stop|restart> <name>") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "services") == ARM64_ACT_NONE);
  CHECK(cap.count == 4);
  CHECK(cap_has(&cap, "novusd: running starts=1"));
  CHECK(cap_has(&cap, "netd: running starts=1"));

  /* Theme / accent / window actions. */
  ctx.theme = 0;
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "theme") == ARM64_ACT_THEME);
  CHECK(ctx.theme == 1);
  CHECK(strcmp(cap.lines[0], "theme: light") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "theme") == ARM64_ACT_THEME);
  CHECK(ctx.theme == 0);
  CHECK(strcmp(cap.lines[0], "theme: dark") == 0);

  ctx.accent = 0;
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "accent") == ARM64_ACT_ACCENT);
  CHECK(ctx.accent == 1);
  ctx.accent = 4;
  CHECK(arm64_shell_execute(&ctx, "accent") == ARM64_ACT_ACCENT);
  CHECK(ctx.accent == 0);

  CHECK(arm64_shell_execute(&ctx, "open about") == ARM64_ACT_OPEN_ABOUT);
  CHECK(arm64_shell_execute(&ctx, "open terminal") == ARM64_ACT_OPEN_TERMINAL);
  CHECK(arm64_shell_execute(&ctx, "open settings") == ARM64_ACT_OPEN_SETTINGS);
  CHECK(arm64_shell_execute(&ctx, "open system") == ARM64_ACT_OPEN_SYSTEM);
  CHECK(arm64_shell_execute(&ctx, "OPEN SETTINGS") == ARM64_ACT_OPEN_SETTINGS);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "open nope") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "usage: open <about|terminal|settings|system>") == 0);
  CHECK(arm64_shell_execute(&ctx, "about") == ARM64_ACT_OPEN_ABOUT);
  CHECK(arm64_shell_execute(&ctx, "close") == ARM64_ACT_CLOSE);
  CHECK(arm64_shell_execute(&ctx, "clear") == ARM64_ACT_CLEAR);
  CHECK(arm64_shell_execute(&ctx, "reboot") == ARM64_ACT_REBOOT);
  CHECK(arm64_shell_execute(&ctx, "poweroff") == ARM64_ACT_POWEROFF);
  CHECK(arm64_shell_execute(&ctx, "shutdown") == ARM64_ACT_POWEROFF);
  CHECK(arm64_shell_execute(&ctx, "halt") == ARM64_ACT_HALT);

  /* Echo preserves the rest of the line; unknown command is reported. */
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "  ECHO   Hello ARM64 World ") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "Hello ARM64 World ") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "frobnicate") == ARM64_ACT_NONE);
  CHECK(strcmp(cap.lines[0], "unknown command: frobnicate (try help)") == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "   ") == ARM64_ACT_NONE);
  CHECK(cap.count == 0);
  capture_reset(&cap);
  CHECK(arm64_shell_execute(&ctx, "help") == ARM64_ACT_NONE);
  CHECK(cap.count == 7);
  CHECK(cap_has(&cap, "reboot poweroff halt"));
  CHECK(cap_has(&cap, "echo <text> clear close"));

  capture_reset(&cap);
  arm64_shell_emit(&ctx, "direct");
  CHECK(cap.count == 1 && strcmp(cap.lines[0], "direct") == 0);
  arm64_shell_emit(NULL, "ignored");
}

static UINT32 pixel(const ref_surface_t *s, UINT32 x, UINT32 y) {
  const UINT8 *p = s->pixels + (size_t)y * s->stride + (size_t)x * 4u;
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16);
}

static UINT32 rgb16(UINT8 r, UINT8 g, UINT8 b) {
  /* REF_FMT_RGBX8 packs r in byte 0, g in byte 1, b in byte 2. */
  return (UINT32)r | ((UINT32)g << 8) | ((UINT32)b << 16);
}

static void test_gfx(void) {
  static UINT8 pixels[320u * 200u * 4u + 16u];
  static UINT8 pixels2[320u * 200u * 4u + 16u];
  ref_surface_t s;
  ref_color_t red = gfx_rgb(255, 0, 0);
  ref_color_t green = gfx_rgb(0, 255, 0);
  ref_color_t blue = gfx_rgb(0, 0, 255);
  ref_color_t white = gfx_rgb(255, 255, 255);
  ref_color_t black = gfx_rgb(0, 0, 0);
  UINT32 x, y, lit, min_x = 0xFFFFFFFFu, max_x = 0;

  memset(pixels, 0, sizeof(pixels));
  memset(pixels + 320u * 200u * 4u, 0xAB, 16u);
  CHECK(ref_surface_init(&s, pixels, 320u, 200u, 320u * 4u, 32u, REF_FMT_RGBX8) != 0);

  gfx_clear(&s, black);
  CHECK(pixel(&s, 0, 0) == rgb16(0, 0, 0));
  CHECK(pixel(&s, 319, 199) == rgb16(0, 0, 0));

  /* Negative coordinates and over-size fills are clipped to the surface. */
  gfx_fill(&s, -10, -10, 20, 20, red);
  CHECK(pixel(&s, 0, 0) == rgb16(255, 0, 0));
  CHECK(pixel(&s, 9, 9) == rgb16(255, 0, 0));
  CHECK(pixel(&s, 15, 15) == rgb16(0, 0, 0));
  gfx_fill(&s, 315, 195, 50, 50, green);
  CHECK(pixel(&s, 319, 199) == rgb16(0, 255, 0));
  CHECK(pixel(&s, 314, 194) == rgb16(0, 0, 0));
  for (x = 0; x < 16u; x++) {
    CHECK(pixels[320u * 200u * 4u + x] == 0xAB);
  }

  /* Frame leaves the interior untouched. */
  gfx_clear(&s, black);
  gfx_frame(&s, 10, 10, 40, 30, 2, white);
  CHECK(pixel(&s, 10, 10) == rgb16(255, 255, 255));
  CHECK(pixel(&s, 49, 10) == rgb16(255, 255, 255));
  CHECK(pixel(&s, 10, 39) == rgb16(255, 255, 255));
  CHECK(pixel(&s, 49, 39) == rgb16(255, 255, 255));
  CHECK(pixel(&s, 30, 25) == rgb16(0, 0, 0));
  CHECK(pixel(&s, 9, 25) == rgb16(0, 0, 0));
  CHECK(pixel(&s, 50, 25) == rgb16(0, 0, 0));

  /* Rounded rectangle: corners stay background, interior and edges fill. */
  gfx_clear(&s, black);
  gfx_round_rect(&s, 20, 20, 60, 40, 10, blue);
  CHECK(pixel(&s, 20, 20) == rgb16(0, 0, 0));
  CHECK(pixel(&s, 50, 40) == rgb16(0, 0, 255));
  CHECK(pixel(&s, 50, 20) == rgb16(0, 0, 255));
  CHECK(pixel(&s, 20, 40) == rgb16(0, 0, 255));
  CHECK(pixel(&s, 79, 59) == rgb16(0, 0, 0));
  gfx_round_rect(&s, 100, 20, 10, 10, 0, red);
  CHECK(pixel(&s, 100, 20) == rgb16(255, 0, 0));

  /* Vertical gradient interpolates top to bottom. */
  gfx_clear(&s, black);
  gfx_gradient(&s, 0, 100, black, white);
  CHECK(pixel(&s, 5, 0) == rgb16(0, 0, 0));
  CHECK(pixel(&s, 5, 99) == rgb16(252, 252, 252));
  CHECK(pixel(&s, 5, 50) == rgb16(127, 127, 127));
  CHECK(pixel(&s, 5, 49) < pixel(&s, 5, 50));

  /* Text metrics. */
  CHECK(gfx_text_w("ABC", 2u) == 36u);
  CHECK(gfx_text_w("A\nBC", 2u) == 24u);
  CHECK(gfx_text_h(2u) == 16u);
  CHECK(gfx_text_h(0u) == 8u);
  CHECK(gfx_text_w(0, 1u) == 0u);

  /* Glyph rendering lights pixels inside its box only. */
  gfx_clear(&s, black);
  gfx_text(&s, 5, 5, "N", white, 1u);
  lit = 0;
  for (y = 0; y < 20u; y++) {
    for (x = 0; x < 20u; x++) {
      if (pixel(&s, x, y) != 0u) {
        lit++;
        CHECK(x >= 5u && x < 10u && y >= 5u && y < 12u);
      }
    }
  }
  CHECK(lit > 0u);

  /* Unsupported bytes render as '?' without touching outside the surface. */
  gfx_clear(&s, black);
  gfx_text(&s, -3, -3, "\x01", white, 1u);
  gfx_text(&s, 318, 198, "###", white, 2u);

  /* Centering equals drawing at cx - width/2. */
  CHECK(ref_surface_init(&s, pixels, 320u, 200u, 320u * 4u, 32u, REF_FMT_RGBX8) != 0);
  {
    ref_surface_t s2;
    CHECK(ref_surface_init(&s2, pixels2, 320u, 200u, 320u * 4u, 32u,
                           REF_FMT_RGBX8) != 0);
    gfx_clear(&s, black);
    gfx_clear(&s2, black);
    gfx_text_center(&s, 100, 20, "AB", white, 2u);
    gfx_text(&s2, 88, 20, "AB", white, 2u);
    CHECK(memcmp(pixels, pixels2, 320u * 200u * 4u) == 0);
    CHECK(gfx_text_w("AB", 2u) == 24u);
    for (y = 0; y < 40u; y++) {
      for (x = 0; x < 160u; x++) {
        if (pixel(&s, x, y) != 0u) {
          if (x < min_x) {
            min_x = x;
          }
          if (x > max_x) {
            max_x = x;
          }
        }
      }
    }
    CHECK(min_x >= 88u && max_x < 112u);
    CHECK(min_x < max_x);
  }
}

int main(void) {
  test_shell();
  test_gfx();
  if (g_failures != 0) {
    printf("[FAIL] arm64-port-selftest: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
  }
  printf("[PASS] arm64-port-selftest: %d checks passed\n", g_checks);
  return 0;
}
