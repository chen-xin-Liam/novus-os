/**
 * Novus OS - boot menu (M-boot).
 *
 * A small framebuffer menu shown just before the desktop would be painted. It
 * offers two ways into the system:
 *
 *   1. Novus 桌面        (default)  - the full desktop environment
 *   2. 仅命令行 (No Desktop)        - boot straight into the shell (nsh)
 *
 * The countdown length and the default item are persisted in boot.cfg through
 * boot_cfg.c: the menu starts on the remembered item, Left/Right adjusts the
 * timeout (1..30 s, saved immediately), Enter/Escape confirms the highlighted
 * item and remembers it as the next default. When the previous boot stopped
 * before boot_cfg_mark_ok(), a warning line names the last recorded boot
 * stage and D (or F1) opens a short diagnostic card with the failure count,
 * likely cause and next steps.
 *
 * A timeout selects the highlighted item (on an untouched menu that is the
 * remembered default). Up/Down move the highlight and Enter (or Escape)
 * confirms the current selection. The keyboard arrives over USB HID, which is
 * why the menu is run after net_init() has enumerated the controller.
 *
 * The menu is drawn with the ordinary renderer (nd_fill_rect / nd_text), the
 * same primitives the boot splash and the desktop use, so there is no second
 * drawing path to keep in sync. It runs on the BSP before sched_start(), with
 * interrupts enabled just long enough for the timer (countdown) and the USB
 * keyboard IRQs to be delivered.
 */

#include "kernel.h"
#include "nd.h"
#include "nd_input.h"
#include "sched.h"
#include "msr.h"
#include "fbcon.h"
#include "boot_cfg.h"

#ifndef CONFIG_NOVUS_DISPLAY
/* Without a display the menu cannot be shown; fall straight through to the
 * desktop so the rest of boot is unchanged. */
void boot_menu_select(void) { g_boot_no_desktop = 0; }
void boot_menu_finish(void) {}
#else

int g_boot_no_desktop = 0;
int g_console_session = 0;

/* The tick is calibrated to 10 ms (sched_init -> lapic_timer_calibrate), so
 * 100 ticks is one second. Kept in ticks rather than milliseconds so the
 * countdown and the timeout share one clock and stay consistent. */
#define BOOT_MENU_TICKS_PER_SEC 100u
#define BOOT_MENU_OPTION_COUNT 2u
/* Ignore key events for this many ticks (~200 ms) after the input IRQs are
 * enabled, so a synthetic/initial HID report cannot auto-confirm the menu
 * before the user has actually seen it. The countdown still runs. */
#define BOOT_MENU_INPUT_GRACE_TICKS 20u

/* Dark gradient backdrop, matching the boot splash palette. */
#define MENU_BG_TOP    0x0A0F17u
#define MENU_BG_BOTTOM 0x131C2Bu
#define MENU_CARD      0x1B2532u
#define MENU_LINE      0x33415Au
#define MENU_TEXT      0xE8EEF8u
#define MENU_DIM       0x9AA6BAu
#define MENU_ACCENT    0x4CC2FFu
#define MENU_WARN      0xFFB454u
#define MENU_SELECT    0x243043u

static const char *g_options[BOOT_MENU_OPTION_COUNT] = {
    "Novus 桌面",
    "仅命令行 (No Desktop)",
};
static const char *g_sub[BOOT_MENU_OPTION_COUNT] = {
    "完整的桌面环境与图形界面",
    "直接进入命令行 shell，不加载桌面",
};
static const char *g_short[BOOT_MENU_OPTION_COUNT] = {
    "Novus 桌面",
    "仅命令行",
};

static UINT32 boot_menu_append(char *dst, UINT32 cap, UINT32 n,
                               const char *src) {
  while (src != 0 && *src != '\0' && n + 1u < cap) {
    dst[n++] = *src++;
  }
  if (cap != 0u) {
    dst[n] = '\0';
  }
  return n;
}

static UINT32 boot_menu_append_dec(char *dst, UINT32 cap, UINT32 n,
                                   UINT32 value) {
  char   rev[10];
  UINT32 m = 0u;
  UINT32 i;

  if (value == 0u) {
    if (n + 1u < cap) {
      dst[n++] = '0';
    }
    if (cap != 0u) {
      dst[n] = '\0';
    }
    return n;
  }
  while (value != 0u && m < sizeof(rev)) {
    rev[m++] = (char)('0' + (value % 10u));
    value /= 10u;
  }
  for (i = m; i > 0u; i--) {
    if (n + 1u < cap) {
      dst[n++] = rev[i - 1u];
    }
  }
  if (cap != 0u) {
    dst[n] = '\0';
  }
  return n;
}

/* Repaint the whole menu. `sel` is the highlighted option, `sec_left` the
 * countdown value still showing and `timeout_sec` the configured timeout.
 * `prev_failed` adds the previous-boot warning strip. Centred on the primary
 * output. */
static void boot_menu_paint(nd_surface_t *s, UINT32 sel, UINT32 sec_left,
                            UINT32 timeout_sec, int prev_failed,
                            UINT8 prev_stage) {
  INT32 cx = s->w / 2;
  INT32 card_w = (s->w < 480) ? (s->w - 48) : 432;
  INT32 card_h = prev_failed ? 272 : 236;
  INT32 card_x = cx - card_w / 2;
  INT32 card_y = (s->h - card_h) / 2;
  INT32 i;
  INT32 entry_h = 52;
  INT32 entry_y = card_y + 70;
  INT32 label_y = card_y + 14;
  INT32 foot_y;

  if (card_y < 8) {
    card_y = 8;
    entry_y = card_y + 70;
    label_y = card_y + 14;
  }
  foot_y = card_y + card_h - 50;

  /* Backdrop + card. */
  nd_gradient_v(s, nd_rect(0, 0, s->w, s->h), MENU_BG_TOP, MENU_BG_BOTTOM);
  nd_round_rect(s, nd_rect(card_x, card_y, card_w, card_h), 14, MENU_CARD);
  nd_round_frame(s, nd_rect(card_x, card_y, card_w, card_h), 14, 1, MENU_LINE);

  /* Title. */
  {
    const char *t = "Novus OS 启动菜单";
    INT32 tw = (INT32)nd_text_width(t, 2);
    nd_text(s, cx - tw / 2, label_y, t, MENU_TEXT, 2);
  }

  /* Two selectable entries. */
  for (i = 0; i < (INT32)BOOT_MENU_OPTION_COUNT; i++) {
    INT32 y = entry_y + i * entry_h;
    INT32 ex = card_x + 16;
    INT32 ew = card_w - 32;

    if ((UINT32)i == sel) {
      nd_round_rect(s, nd_rect(ex, y, ew, entry_h - 8), 8, MENU_SELECT);
      nd_round_frame(s, nd_rect(ex, y, ew, entry_h - 8), 8, 1, MENU_ACCENT);
    }
    {
      const char *name = g_options[i];
      nd_text(s, ex + 14, y + 4, name,
              ((UINT32)i == sel) ? MENU_ACCENT : MENU_TEXT, 1);
    }
    {
      const char *sub = g_sub[i];
      INT32 sw = (INT32)nd_text_width(sub, 1);
      if (sw > ew - 28) {
        sw = ew - 28;
      }
      nd_text_limit(s, ex + 14, y + 22, sub, (UINT32)sw, MENU_DIM, 1);
    }
  }

  /* Previous-boot warning strip: name the last recorded stage and point at
   * the D key for the short diagnostic card. */
  if (prev_failed) {
    char   line[128];
    UINT32 n = 0u;
    INT32  lw;

    line[0] = '\0';
    n = boot_menu_append(line, sizeof(line), n, "! 上次启动异常（");
    n = boot_menu_append(line, sizeof(line), n, boot_cfg_stage_name(prev_stage));
    n = boot_menu_append(line, sizeof(line), n, "）  按 D 查看诊断");
    lw = (INT32)nd_text_width(line, 1);
    if (lw > card_w - 32) {
      lw = card_w - 32;
    }
    nd_text_limit(s, cx - lw / 2, card_y + 174, line, (UINT32)lw,
                  MENU_WARN, 1);
  }

  /* Footer: navigation hint + countdown. */
  {
    const char *hint = "↑/↓ 选择   ←/→ 超时   Enter 确认";
    INT32 hw = (INT32)nd_text_width(hint, 1);
    if (hw > card_w - 20) {
      hw = card_w - 20;
    }
    nd_text_limit(s, cx - hw / 2, foot_y, hint, (UINT32)hw, MENU_DIM, 1);
  }
  {
    char   line[96];
    UINT32 n = 0u;
    INT32  lw;

    line[0] = '\0';
    n = boot_menu_append(line, sizeof(line), n, "无操作 ");
    n = boot_menu_append_dec(line, sizeof(line), n, sec_left);
    n = boot_menu_append(line, sizeof(line), n, " 秒后进入 ");
    n = boot_menu_append(line, sizeof(line), n,
                         g_short[sel < BOOT_MENU_OPTION_COUNT ? sel : 0u]);
    n = boot_menu_append(line, sizeof(line), n, "（超时 ");
    n = boot_menu_append_dec(line, sizeof(line), n, timeout_sec);
    n = boot_menu_append(line, sizeof(line), n, " 秒）");
    lw = (INT32)nd_text_width(line, 1);
    if (lw > card_w - 24) {
      lw = card_w - 24;
    }
    nd_text_limit(s, cx - lw / 2, foot_y + 20, line, (UINT32)lw,
                  MENU_DIM, 1);
  }
}

/* Short diagnostic card shown when the previous boot did not finish. It is
 * intentionally text-only and self-contained (no disk I/O while drawing) so
 * it can be shown from the pre-scheduler boot path. */
static void boot_menu_paint_diag(nd_surface_t *s, UINT8 stage,
                                 UINT8 fail_count) {
  INT32 cx = s->w / 2;
  INT32 card_w = (s->w < 480) ? (s->w - 48) : 432;
  INT32 card_h = 296;
  INT32 card_x;
  INT32 card_y;
  INT32 x;
  INT32 y;
  char  line[128];
  UINT32 n;

  if (card_h > s->h - 16) {
    card_h = s->h - 16;
  }
  card_x = cx - card_w / 2;
  card_y = (s->h - card_h) / 2;
  if (card_y < 8) {
    card_y = 8;
  }

  nd_gradient_v(s, nd_rect(0, 0, s->w, s->h), MENU_BG_TOP, MENU_BG_BOTTOM);
  nd_round_rect(s, nd_rect(card_x, card_y, card_w, card_h), 14, MENU_CARD);
  nd_round_frame(s, nd_rect(card_x, card_y, card_w, card_h), 14, 1, MENU_LINE);

  {
    const char *t = "启动故障简易诊断";
    INT32 tw = (INT32)nd_text_width(t, 2);
    nd_text(s, cx - tw / 2, card_y + 16, t, MENU_WARN, 2);
  }

  x = card_x + 22;
  y = card_y + 64;
  nd_text_limit(s, x, y, "上次启动未正常完成", (UINT32)(card_w - 44),
                MENU_WARN, 1);

  y += 28;
  n = 0u;
  line[0] = '\0';
  n = boot_menu_append(line, sizeof(line), n, "最后记录阶段：");
  n = boot_menu_append(line, sizeof(line), n, boot_cfg_stage_name(stage));
  nd_text_limit(s, x, y, line, (UINT32)(card_w - 44), MENU_TEXT, 1);

  y += 24;
  n = 0u;
  line[0] = '\0';
  n = boot_menu_append(line, sizeof(line), n, "连续失败次数：");
  n = boot_menu_append_dec(line, sizeof(line), n, fail_count);
  n = boot_menu_append(line, sizeof(line), n, " 次");
  nd_text_limit(s, x, y, line, (UINT32)(card_w - 44), MENU_TEXT, 1);

  y += 32;
  nd_text_limit(s, x, y, "可能原因：此阶段初始化失败、卡死或断电。",
                (UINT32)(card_w - 44), MENU_DIM, 1);
  y += 24;
  nd_text_limit(s, x, y, "建议：返回后选择「仅命令行」进入 nsh，",
                (UINT32)(card_w - 44), MENU_DIM, 1);
  y += 24;
  nd_text_limit(s, x, y, "      查看日志或排查硬件后再重启。",
                (UINT32)(card_w - 44), MENU_DIM, 1);
  y += 24;
  nd_text_limit(s, x, y, "日志：/Novus/logs/boot/kernel.0",
                (UINT32)(card_w - 44), MENU_DIM, 1);
  y += 28;
  nd_text_limit(s, x, y, "按 Enter / Esc / D 返回启动菜单",
                (UINT32)(card_w - 44), MENU_ACCENT, 1);
}

void boot_menu_select(void) {
  /* The menu runs on the BSP, in ring 0, before sched_start() has entered
   * ring 3. The LAPIC timer ISR is already armed (sched_init), and we enable
   * interrupts here so the keyboard IRQs (PS/2 line 1/12, USB HID) can be
   * delivered and decoded by nd_input_poll(). This is safe because
   * sched_tick() gates every subsystem heartbeat (WM / sysinfo / net / update
   * daemon) behind g_sched_started, which is still 0 while the menu is up; a
   * timer tick during the menu only advances the tick counter. A device IRQ
   * merely appends bytes to a ring and trap_dispatch returns the same kernel
   * frame. Tasks do already exist at this point (the idle, spin and NX probe
   * tasks were created just above), so the guarantee rests on two guards in
   * sched.c: sched_tick() only asks for a reschedule once g_sched_started is
   * set, and sched_switch_frame() returns the incoming frame untouched until
   * then. Without them the first tick after cpu_sti() enters the idle task
   * and this menu never returns. */
  nd_surface_t *s = nd_screen();
  UINT8  timeout_sec = boot_cfg_timeout_sec();
  UINT32 timeout_ticks = (UINT32)timeout_sec * BOOT_MENU_TICKS_PER_SEC;
  UINT32 sel = (UINT32)boot_cfg_default_choice();
  UINT32 chosen = 0u;
  UINT32 start_tick = (UINT32)sched_ticks();
  UINT32 grace_until = start_tick + BOOT_MENU_INPUT_GRACE_TICKS;
  UINT32 last_poll_tick = start_tick;
  UINT32 last_paint_sec = (UINT32)-1;
  UINT32 last_paint_sel = (UINT32)-1;
  UINT32 last_paint_timeout = 0u;
  int    prev_failed = boot_cfg_prev_failed();
  UINT8  prev_stage = boot_cfg_prev_stage();
  UINT8  fail_count = boot_cfg_fail_count();
  int    confirmed = 0;
  int    timed_out = 0;
  int    diag_view = 0;

  boot_cfg_set_stage(BOOT_STAGE_MENU);
  if (sel >= BOOT_MENU_OPTION_COUNT) {
    sel = 0u;
  }
  kputs("[BOOT] menu: entered\n");
  if (s == 0) {
    s = nd_splash_surface();
    kputs("[BOOT] menu: nd_screen null, splash used\n");
  }
  g_boot_no_desktop = 0;
  if (s == 0) {
    kputs("[BOOT] menu: no surface, default desktop\n");
    return; /* no drawable output: keep the desktop default */
  }
  if (prev_failed) {
    kputs("[BOOT] diag: previous boot failed stage=");
    kputs(boot_cfg_stage_name(prev_stage));
    kputs(" count=");
    kputs_dec((UINT64)fail_count);
    kputs(" (D shows details)\n");
  }

  nd_input_init();
  kputs("[BOOT] menu: input armed, enabling interrupts\n");
  cpu_sti(); /* safe: see the comment above this function */

  /* The menu owns the screen from here: the frame the text console was
   * drawing on is about to be covered by the backdrop, and a log line
   * painted after that would sit on top of the menu. */
  fbcon_end();

  /* Paint the initial frame immediately so the menu is visible at once. */
  boot_menu_paint(s, sel, timeout_sec, timeout_sec, prev_failed, prev_stage);
  last_paint_sec = timeout_sec;
  last_paint_sel = sel;
  last_paint_timeout = timeout_sec;

  while (!confirmed) {
    UINT32 now = (UINT32)sched_ticks();
    UINT32 elapsed;
    UINT32 sec_left;
    nd_event_t ev;

    if (diag_view) {
      /* Diagnostic card pauses the countdown until the user returns. */
      if (now != last_poll_tick) {
        nd_input_poll();
        while (nd_input_pop(&ev)) {
          if (ev.type != ND_EV_KEY || now < grace_until) {
            continue;
          }
          if (ev.key == ND_KEY_ENTER || ev.key == ND_KEY_ESC ||
              ev.key == ND_KEY_F1 || ev.key == 'D' || ev.key == 'd') {
            diag_view = 0;
            start_tick = now;
            last_paint_sec = (UINT32)-1;
            last_paint_sel = (UINT32)-1;
            last_paint_timeout = 0u;
            boot_menu_paint(s, sel, timeout_sec, timeout_sec, prev_failed,
                            prev_stage);
            last_paint_sec = timeout_sec;
            last_paint_sel = sel;
            last_paint_timeout = timeout_sec;
          }
        }
        last_poll_tick = now;
      }
      continue;
    }

    elapsed = (now > start_tick) ? (now - start_tick) : 0u;
    if (elapsed >= timeout_ticks) {
      chosen = sel; /* timeout: enter the highlighted/remembered item */
      timed_out = 1;
      confirmed = 1;
      break;
    }

    /* Decode the keyboard ring at most once per tick: 100 Hz polling is far
     * more than enough for menu navigation and keeps the IRQ ring quiet. */
    if (now != last_poll_tick) {
      nd_input_poll();
      while (nd_input_pop(&ev)) {
        if (ev.type != ND_EV_KEY) {
          continue;
        }
        if (now < grace_until) {
          continue; /* ignore the initial synthetic HID report */
        }
        if (ev.key == ND_KEY_UP) {
          sel = (sel + BOOT_MENU_OPTION_COUNT - 1u) % BOOT_MENU_OPTION_COUNT;
        } else if (ev.key == ND_KEY_DOWN) {
          sel = (sel + 1u) % BOOT_MENU_OPTION_COUNT;
        } else if (ev.key == ND_KEY_ENTER || ev.key == ND_KEY_ESC) {
          chosen = sel;
          confirmed = 1;
        } else if (ev.key == ND_KEY_LEFT || ev.key == ND_KEY_RIGHT) {
          UINT8 next = timeout_sec;

          if (ev.key == ND_KEY_LEFT) {
            next = (timeout_sec > BOOT_CFG_TIMEOUT_MIN)
                       ? (UINT8)(timeout_sec - 1u)
                       : BOOT_CFG_TIMEOUT_MIN;
          } else {
            next = (timeout_sec < BOOT_CFG_TIMEOUT_MAX)
                       ? (UINT8)(timeout_sec + 1u)
                       : BOOT_CFG_TIMEOUT_MAX;
          }
          if (next != timeout_sec) {
            timeout_sec = boot_cfg_set_timeout_sec(next);
            timeout_ticks = (UINT32)timeout_sec * BOOT_MENU_TICKS_PER_SEC;
            start_tick = now; /* restart countdown with the new timeout */
            kputs("[BOOT] menu: timeout=");
            kputs_dec((UINT64)timeout_sec);
            kputs("s\n");
          }
        } else if (prev_failed &&
                   (ev.key == 'D' || ev.key == 'd' || ev.key == ND_KEY_F1)) {
          diag_view = 1;
          boot_menu_paint_diag(s, prev_stage, fail_count);
          last_paint_sec = (UINT32)-1;
          last_paint_sel = (UINT32)-1;
          last_paint_timeout = 0u;
          kputs("[BOOT] diag: shown\n");
        }
      }
      last_poll_tick = now;
    }
    if (confirmed || diag_view) {
      continue;
    }

    /* Round up to whole seconds so the last second still shows "1". */
    elapsed = (now > start_tick) ? (now - start_tick) : 0u;
    sec_left = ((timeout_ticks > elapsed ? timeout_ticks - elapsed : 0u) +
                99u) / 100u;

    /* Repaint only when the visible state actually changes. */
    if (sec_left != last_paint_sec || sel != last_paint_sel ||
        timeout_sec != last_paint_timeout) {
      boot_menu_paint(s, sel, sec_left, timeout_sec, prev_failed, prev_stage);
      last_paint_sec = sec_left;
      last_paint_sel = sel;
      last_paint_timeout = timeout_sec;
    }
  }

  /* Remember the item that was actually chosen (confirm or timeout) so the
   * next boot starts on it. On a timeout an untouched menu already equals the
   * saved default, making set_default_choice a no-op write. */
  boot_cfg_set_default_choice((UINT8)chosen);
  g_boot_no_desktop = (chosen == 1u) ? 1 : 0;
  /* The menu covered the boot frame, mark and all. Everything after this
   * paints on the splash again, so mark it for one repaint instead of
   * leaving the board logo off the screen for the rest of the boot. */
  nd_boot_splash_mark_dirty();
  kputs("[BOOT] menu: selection=");
  kputs_hex(chosen);
  kputs(" no_desktop=");
  kputs_hex((UINT64)g_boot_no_desktop);
  kputs(" timeout=");
  kputs_dec((UINT64)timeout_sec);
  kputs(" timed_out=");
  kputs_hex((UINT64)timed_out);
  kputs("\n");
}

void boot_menu_finish(void) {
  /* Clear the visible framebuffer (boot splash surface) before ending the
   * splash, so the bare shell starts on a clean, neutral screen. */
  nd_surface_t *s = nd_screen();
  if (s == 0) {
    s = nd_splash_surface();
  }
  if (s != 0) {
    nd_clear(s, MENU_BG_TOP);
  }
  nd_boot_splash_end();
}

#endif /* CONFIG_NOVUS_DISPLAY */
