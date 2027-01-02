/**
 * Novus OS - built-in application table (M8).
 *
 * The blobs are generated at build time by xxd from the Rust flat
 * binaries (see "M8 application images" in tools/tools.mk), so this file
 * is only the table: no parsing, no filesystem, no allocator.
 */

#include "apps.h"
#include "boot_menu.h"
#if CONFIG_NOVUS_APPS
#include "apps_blobs.h"
#endif
#include "nuc.h"
#include "nwm.h"
#include "sched.h"
#include "kernel.h"
#include "session.h"
#include "install.h"
#include "sysapps.h"
#if CONFIG_NOVUS_WIN32
#include "win32_blobs.h"
#include "pe.h"
#include "pe32.h"
#endif

typedef struct {
  const char          *name;
  const unsigned char *data;
  const unsigned int  *size;
  const unsigned int  *bss;   /* .bss bytes not carried by the flat blob */
} app_t;

#if CONFIG_NOVUS_APPS
static const app_t g_apps[] = {
#ifdef NOVUS_APP_fileman
    {"fileman", k_app_fileman, &k_app_fileman_len, &k_app_fileman_bss},
#endif
#ifdef NOVUS_APP_taskman
    {"taskman", k_app_taskman, &k_app_taskman_len, &k_app_taskman_bss},
#endif
#ifdef NOVUS_APP_settings
    {"settings", k_app_settings, &k_app_settings_len, &k_app_settings_bss},
#endif
#ifdef NOVUS_APP_netman
    {"netman", k_app_netman, &k_app_netman_len, &k_app_netman_bss},
#endif
#ifdef NOVUS_APP_session
    {"session", k_app_session, &k_app_session_len, &k_app_session_bss},
#endif
#ifdef NOVUS_APP_setup
    {"setup", k_app_setup, &k_app_setup_len, &k_app_setup_bss},
#endif
#ifdef NOVUS_APP_nsh
    {"nsh", k_app_nsh, &k_app_nsh_len, &k_app_nsh_bss},
#endif
#ifdef NOVUS_APP_devmgmt
    {"devmgmt", k_app_devmgmt, &k_app_devmgmt_len, &k_app_devmgmt_bss},
#endif
#if defined(NOVUS_APP_novusd) && CONFIG_NOVUS_NOVUSD
    {"novusd", k_app_novusd, &k_app_novusd_len, &k_app_novusd_bss},
#endif
#ifdef NOVUS_APP_dwm
    {"dwm", k_app_dwm, &k_app_dwm_len, &k_app_dwm_bss},
#endif
    /* 图形应用最小示例：docs/应用图形化开发指南.md 的配套程序。
     * 追加在表尾，前面的索引不动 —— /apps 的顺序和 spawn 的 ID 都吃索引。 */
#ifdef NOVUS_APP_hello
    {"hello", k_app_hello, &k_app_hello_len, &k_app_hello_bss},
#endif
#ifdef NOVUS_APP_imgview
    {"imgview", k_app_imgview, &k_app_imgview_len, &k_app_imgview_bss},
#endif
    /* 首次开机引导：持久盘上没有账户时由 kmain 拉起。 */
#ifdef NOVUS_APP_oobe
    {"oobe", k_app_oobe, &k_app_oobe_len, &k_app_oobe_bss},
#endif
#ifdef NOVUS_APP_browser
    {"browser", k_app_browser, &k_app_browser_len, &k_app_browser_bss},
#endif
    /* 应用套件（每行一个 commit）：新条目一律追加在表尾。 */
#ifdef NOVUS_APP_calc
    {"calc", k_app_calc, &k_app_calc_len, &k_app_calc_bss},
#endif
#ifdef NOVUS_APP_notepad
    {"notepad", k_app_notepad, &k_app_notepad_len, &k_app_notepad_bss},
#endif
#ifdef NOVUS_APP_paint
    {"paint", k_app_paint, &k_app_paint_len, &k_app_paint_bss},
#endif
#ifdef NOVUS_APP_charmap
    {"charmap", k_app_charmap, &k_app_charmap_len, &k_app_charmap_bss},
#endif
#ifdef NOVUS_APP_fontview
    {"fontview", k_app_fontview, &k_app_fontview_len, &k_app_fontview_bss},
#endif
#ifdef NOVUS_APP_clock
    {"clock", k_app_clock, &k_app_clock_len, &k_app_clock_bss},
#endif
#ifdef NOVUS_APP_perfmon
    {"perfmon", k_app_perfmon, &k_app_perfmon_len, &k_app_perfmon_bss},
#endif
#ifdef NOVUS_APP_eventvwr
    {"eventvwr", k_app_eventvwr, &k_app_eventvwr_len, &k_app_eventvwr_bss},
#endif
#ifdef NOVUS_APP_resmon
    {"resmon", k_app_resmon, &k_app_resmon_len, &k_app_resmon_bss},
#endif
#ifdef NOVUS_APP_services
    {"services", k_app_services, &k_app_services_len, &k_app_services_bss},
#endif
#ifdef NOVUS_APP_regedit
    {"regedit", k_app_regedit, &k_app_regedit_len, &k_app_regedit_bss},
#endif
#ifdef NOVUS_APP_diskmgmt
    {"diskmgmt", k_app_diskmgmt, &k_app_diskmgmt_len, &k_app_diskmgmt_bss},
#endif
#ifdef NOVUS_APP_cleandisk
    {"cleandisk", k_app_cleandisk, &k_app_cleandisk_len, &k_app_cleandisk_bss},
#endif
#ifdef NOVUS_APP_firewall
    {"firewall", k_app_firewall, &k_app_firewall_len, &k_app_firewall_bss},
#endif
#ifdef NOVUS_APP_cmd
    {"cmd", k_app_cmd, &k_app_cmd_len, &k_app_cmd_bss},
#endif
#ifdef NOVUS_APP_control
    {"control", k_app_control, &k_app_control_len, &k_app_control_bss},
#endif
#ifdef NOVUS_APP_winver
    {"winver", k_app_winver, &k_app_winver_len, &k_app_winver_bss},
#endif
#ifdef NOVUS_APP_taskbar
    {"taskbar", k_app_taskbar, &k_app_taskbar_len, &k_app_taskbar_bss},
#endif
#ifdef NOVUS_APP_calendar
    {"calendar", k_app_calendar, &k_app_calendar_len, &k_app_calendar_bss},
#endif
#ifdef NOVUS_APP_dxdiag
    {"dxdiag", k_app_dxdiag, &k_app_dxdiag_len, &k_app_dxdiag_bss},
#endif
#ifdef NOVUS_APP_unitconv
    {"unitconv", k_app_unitconv, &k_app_unitconv_len, &k_app_unitconv_bss},
#endif
#ifdef NOVUS_APP_stopwatch
    {"stopwatch", k_app_stopwatch, &k_app_stopwatch_len, &k_app_stopwatch_bss},
#endif
#ifdef NOVUS_APP_worldclock
    {"worldclock", k_app_worldclock, &k_app_worldclock_len, &k_app_worldclock_bss},
#endif
#ifdef NOVUS_APP_colorpick
    {"colorpick", k_app_colorpick, &k_app_colorpick_len, &k_app_colorpick_bss},
#endif
#ifdef NOVUS_APP_game2048
    {"game2048", k_app_game2048, &k_app_game2048_len, &k_app_game2048_bss},
#endif
#ifdef NOVUS_APP_minesweeper
    {"minesweeper", k_app_minesweeper, &k_app_minesweeper_len, &k_app_minesweeper_bss},
#endif
#ifdef NOVUS_APP_hashtool
    {"hashtool", k_app_hashtool, &k_app_hashtool_len, &k_app_hashtool_bss},
#endif
#ifdef NOVUS_APP_base64tool
    {"base64tool", k_app_base64tool, &k_app_base64tool_len, &k_app_base64tool_bss},
#endif
#ifdef NOVUS_APP_timer
    {"timer", k_app_timer, &k_app_timer_len, &k_app_timer_bss},
#endif
#ifdef NOVUS_APP_display
    {"display", k_app_display, &k_app_display_len, &k_app_display_bss},
#endif
#ifdef NOVUS_APP_snake
    {"snake", k_app_snake, &k_app_snake_len, &k_app_snake_bss},
#endif
#ifdef NOVUS_APP_life
    {"life", k_app_life, &k_app_life_len, &k_app_life_bss},
#endif
#ifdef NOVUS_APP_tictactoe
    {"tictactoe", k_app_tictactoe, &k_app_tictactoe_len, &k_app_tictactoe_bss},
#endif
#ifdef NOVUS_APP_tetris
    {"tetris", k_app_tetris, &k_app_tetris_len, &k_app_tetris_bss},
#endif
#ifdef NOVUS_APP_random
    {"random", k_app_random, &k_app_random_len, &k_app_random_bss},
#endif
#ifdef NOVUS_APP_hexdump
    {"hexdump", k_app_hexdump, &k_app_hexdump_len, &k_app_hexdump_bss},
#endif
#ifdef NOVUS_APP_roman
    {"roman", k_app_roman, &k_app_roman_len, &k_app_roman_bss},
#endif
#ifdef NOVUS_APP_prime
    {"prime", k_app_prime, &k_app_prime_len, &k_app_prime_bss},
#endif
#ifdef NOVUS_APP_percent
    {"percent", k_app_percent, &k_app_percent_len, &k_app_percent_bss},
#endif
#ifdef NOVUS_APP_epoch
    {"epoch", k_app_epoch, &k_app_epoch_len, &k_app_epoch_bss},
#endif
#ifdef NOVUS_APP_bmi
    {"bmi", k_app_bmi, &k_app_bmi_len, &k_app_bmi_bss},
#endif
#ifdef NOVUS_APP_todo
    {"todo", k_app_todo, &k_app_todo_len, &k_app_todo_bss},
#endif
#ifdef NOVUS_APP_counter
    {"counter", k_app_counter, &k_app_counter_len, &k_app_counter_bss},
#endif
#ifdef NOVUS_APP_loan
    {"loan", k_app_loan, &k_app_loan_len, &k_app_loan_bss},
#endif
#ifdef NOVUS_APP_wordcount
    {"wordcount", k_app_wordcount, &k_app_wordcount_len, &k_app_wordcount_bss},
#endif
#ifdef NOVUS_APP_morse
    {"morse", k_app_morse, &k_app_morse_len, &k_app_morse_bss},
#endif
#ifdef NOVUS_APP_age
    {"age", k_app_age, &k_app_age_len, &k_app_age_bss},
#endif
#ifdef NOVUS_APP_pomodoro
    {"pomodoro", k_app_pomodoro, &k_app_pomodoro_len, &k_app_pomodoro_bss},
#endif
#ifdef NOVUS_APP_sortviz
    {"sortviz", k_app_sortviz, &k_app_sortviz_len, &k_app_sortviz_bss},
#endif
#ifdef NOVUS_APP_help
    {"help", k_app_help, &k_app_help_len, &k_app_help_bss},
#endif
#ifdef NOVUS_APP_pdfview
    {"pdfview", k_app_pdfview, &k_app_pdfview_len, &k_app_pdfview_bss},
#endif
};

/* These positions are also the IDs sent by sysinfo's spawn request and the
 * ordering shown in /apps. Keep the table order aligned with those clients;
 * names, image bytes, and generated lengths must remain one row per image. */
UINT32 apps_count(void) { return (UINT32)(sizeof(g_apps) / sizeof(g_apps[0])); }

const char *apps_name(UINT32 i) {
  if (i >= apps_count()) {
    return 0;
  }
  return g_apps[i].name;
}

UINT32 apps_size(UINT32 i) {
  if (i >= apps_count()) {
    return 0;
  }
  return *g_apps[i].size;
}

UINT32 apps_bss(UINT32 i) {
  return i < apps_count() ? *g_apps[i].bss : 0u;
}

const UINT8 *apps_data(UINT32 i) {
  if (i >= apps_count()) {
    return 0;
  }
  return g_apps[i].data;
}

int apps_find(const char *name) {
  UINT32 i;

  for (i = 0; i < apps_count(); i++) {
    const char *a = g_apps[i].name;
    const char *b = name;

    while (*a != '\0' && *a == *b) {
      a++;
      b++;
    }
    if (*a == '\0' && *b == '\0') {
      return (int)i;
    }
  }
  return -1;
}

static int name_is(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

#if CONFIG_NOVUS_APPS
/* Two applications are allowed before a session exists, and both are
 * bootstrap paths: the login window itself, and the installer (a machine
 * being installed has no account yet). Names, not table positions - the
 * setup app shifted every index once already. */
static int app_is_bootstrap(const char *name) {
  /* The text console shell is the login surface on a text-only system
   * (server edition / no-desktop boot): it must start before anyone has
   * logged in, because it is what asks for the account. */
  return name_is(name, "session") || name_is(name, "setup") ||
         name_is(name, "oobe") ||
         (g_console_session != 0 && name_is(name, "nsh"));
}
#endif

int apps_launch(UINT32 i) {
  int rc;

  if (i >= apps_count()) {
    return -1;
  }
  /* Every other built-in app requires an authenticated session and a
   * single live instance by name. */
  if (!app_is_bootstrap(g_apps[i].name) && !session_logged_in()) {
    return APPS_EAUTH;
  }
  if (name_is(g_apps[i].name, "setup") && !install_available()) {
    return -1;
  }
  if (sched_find_name(g_apps[i].name) != 0) {
    return APPS_ERUNNING;
  }
  kputs("[APPS] launching ");
  kputs(g_apps[i].name);
  kputs(" (");
  kputs_hex(*g_apps[i].size);
  kputs(" bytes)\n");
  /* The blobs are linked at 0x400000, which is where nuc_spawn_blob maps
   * them; entry offset 0 is `_start`, forced by the linker script. */
  /* The system tree first. /Novus/bin/<name>.nuc holds the same image that
   * is embedded below, written out at boot; running the file means there is
   * one definition of the program and it is a file the user can see. The
   * embedded copy is still the answer when the medium has none (read-only
   * ISO, or a volume the seed could not write). */
  rc = sysapps_spawn(g_apps[i].name);
  if (rc == 0) {
    kputs("[APPS] image from " SYSAPP_DIR "\n");
  } else {
    if (rc != SYSAPP_ENOFILE) {
      kputs("[APPS] " SYSAPP_DIR " load failed, falling back to the "
            "embedded image\n");
    }
    rc = nuc_spawn_blob(g_apps[i].name, g_apps[i].data, *g_apps[i].size, 0,
                        apps_bss(i));
  }
  if (rc != 0) {
    kputs("[APPS] spawn failed: ");
    kputs_hex((UINT64)(INT64)rc);
    kputs("\n");
    return rc;
  }
  /* Only the process the kernel started as the installer may drive the
   * destructive path; the pid is the capability. */
  if (name_is(g_apps[i].name, "setup")) {
    task_t *t = sched_find_name("setup");

    install_authorize((t != 0) ? t->pid : 0);
  }
  return 0;
}

int apps_launch_name(const char *name) {
  int i = apps_find(name);
  int w;

  if (i >= 0) {
    return apps_launch((UINT32)i);
  }
  w = apps_win32_find(name);
  if (w >= 0) {
    return apps_win32_launch((UINT32)w);
  }
  w = apps_wow32_find(name);
  if (w >= 0) {
    return apps_wow32_launch((UINT32)w);
  }
  return -1;
}

int apps_launch_service(const char *name) {
  int i = apps_find(name);

  if (i < 0) {
    return -1;
  }
  if (sched_find_name(name) != 0) {
    return APPS_ERUNNING;
  }
  kputs("[APPS] launching service ");
  kputs(name);
  kputs("\n");
  /* Same rule as a normal launch: the file in /Novus/bin is the one
   * definition of the program, the embedded blob is the fallback. Running
   * the embedded copy for services meant the same name could execute
   * different bytes depending on who started it. */
  {
    int rc = sysapps_spawn(g_apps[i].name);

    if (rc != 0) {
      rc = nuc_spawn_blob(g_apps[i].name, g_apps[i].data, *g_apps[i].size, 0,
                        apps_bss(i));
    }
    return rc;
  }
}

#else /* !CONFIG_NOVUS_APPS */

UINT32 apps_count(void) { return 0; }
const char *apps_name(UINT32 i) { (void)i; return 0; }
UINT32 apps_size(UINT32 i) { (void)i; return 0; }
const UINT8 *apps_data(UINT32 i) { (void)i; return 0; }
int apps_find(const char *name) { (void)name; return -1; }
int apps_launch(UINT32 i) { (void)i; return -1; }
int apps_launch_service(const char *name) { (void)name; return -1; }
int apps_launch_name(const char *name) { (void)name; return -1; }

#endif /* CONFIG_NOVUS_APPS */

/* ---- deferred launch ---------------------------------------------------
 *
 * The shell used to call apps_launch_name() straight from the timer tick
 * that carried the click. That path reads the image out of the file system
 * and builds a page table, both with interrupts off, so one click on a dock
 * icon froze the machine for the length of the read. The request is parked
 * here instead and serviced from a context where blocking work is legal.
 */
/* One slot per tick was not enough: the shell calls apps_defer_launch() from
 * the widget handlers, and two handlers can run inside the same tick (a fast
 * second click after the first one, or a double click that lands on two
 * different dock icons). The second request used to be rejected and the icon
 * simply did nothing. A small ring keeps every request of a tick and still
 * bounds the state to a fixed size. */
#define APPS_DEFER_SLOTS 4
#define APPS_DEFER_NAME  32

static char   g_defer_name[APPS_DEFER_SLOTS][APPS_DEFER_NAME];
static UINT32 g_defer_head;   /* next entry to service */
static UINT32 g_defer_tail;   /* next free entry */
static UINT32 g_defer_count;

int apps_defer_launch(const char *name) {
  UINTN i = 0u;
  char *dst;

  if (name == 0 || g_defer_count >= APPS_DEFER_SLOTS) {
    return -1;
  }
  dst = g_defer_name[g_defer_tail];
  while (name[i] != '\0' && i + 1u < APPS_DEFER_NAME) {
    dst[i] = name[i];
    i++;
  }
  dst[i] = '\0';
  g_defer_tail = (g_defer_tail + 1u) % APPS_DEFER_SLOTS;
  g_defer_count++;
  return 0;
}

int apps_service_deferred(void) {
  char name[APPS_DEFER_NAME];
  int  rc = 0;

  while (g_defer_count != 0u) {
    memcpy(name, g_defer_name[g_defer_head], sizeof(name));
    g_defer_head = (g_defer_head + 1u) % APPS_DEFER_SLOTS;
    g_defer_count--;
    rc = apps_launch_name(name);
    if (rc == APPS_ERUNNING) {
      task_t *t = sched_find_name(name);

      if (t != 0) {
        (void)nwm_activate_owner(t->pid);
      }
    } else if (rc != 0) {
      kputs("[APPS] deferred launch failed: ");
      kputs(name);
      kputs("\n");
    }
  }
  return rc;
}

#if CONFIG_NOVUS_WIN32

/* Compatibility images are a separate table: adding one must not shift a
 * NUC index, which the sysinfo /apps page and every spawn client rely on. */
static const app_t g_win32[] = {
    {"hello.exe", k_app_hello_exe, &k_app_hello_exe_len},
    {"window.exe", k_app_window_exe, &k_app_window_exe_len},
    /* Console self-test for the loader's TEB and the TLS calls: it prints
     * one line per check and exits, so it is the fastest way to tell
     * whether a loader or scheduler change broke the thread block. */
    {"tlsdemo.exe", k_app_tlsdemo_exe, &k_app_tlsdemo_exe_len},
    /* Console self-test for the message loop: posted messages, timers,
     * coordinate conversion and text measurement, one check per line. */
    {"msgdemo.exe", k_app_msgdemo_exe, &k_app_msgdemo_exe_len},
    /* Console self-test for the file calls and the library calls: it writes
     * a file, reads it back, enumerates the directory, deletes it, and asks
     * for the three built-in DLLs. */
    {"fileio.exe", k_app_fileio_exe, &k_app_fileio_exe_len},
    /* Console self-test for the socket surface: the ws2_32 handshake, the
     * address conversions, and the honest failure a transport call gets
     * while the kernel has no network stack. */
    {"wsdemo.exe", k_app_wsdemo_exe, &k_app_wsdemo_exe_len},
    /* Dialog controls: a window with STATIC, BUTTON and EDIT children, the
     * click path into WM_COMMAND and typing into an edit. */
    {"ctrldemo.exe", k_app_ctrldemo_exe, &k_app_ctrldemo_exe_len},
    {"menudemo.exe", k_app_menudemo_exe, &k_app_menudemo_exe_len},
    /* ISO C++98 standard-library functional test, compiled from the
     * unmodified sample against the project's own C++98 headers. Exercises
     * containers, strings, streams, exceptions, RTTI and CRT from /exe. */
    {"cpp98test.exe", k_app_cpp98test_exe, &k_app_cpp98test_exe_len},
    /* A normal cross-compiled console program linked against msvcrt's
     * default CRT startup (not -nostdlib): printf/snprintf/malloc/string. */
    {"crtsample.exe", k_app_crtsample_exe, &k_app_crtsample_exe_len},
    /* Writes an embedded sampledll.dll to C:\sampledll.dll, loads it with
     * LoadLibraryA, resolves its exports with GetProcAddress and calls them. */
    {"dlltest.exe", k_app_dlltest_exe, &k_app_dlltest_exe_len},
    {"resdemo.exe", k_app_resdemo_exe, &k_app_resdemo_exe_len},
    /* Typing into an edit: caret movement with the arrow keys, insertion in
     * the middle, Tab between controls, and a button that prints what the
     * buffer holds so the serial log can be checked against the keystrokes. */
    {"editdemo.exe", k_app_editdemo_exe, &k_app_editdemo_exe_len},
    /* The reported version and the compatibility mode: default Windows 11,
     * switched to Windows 7 and XP through the registry, both calls checked
     * against each other in every mode. */
    {"verdemo.exe", k_app_verdemo_exe, &k_app_verdemo_exe_len},
    /* Win32 compatibility verification panel: registry v2 (wide keys/values,
     * enumerate/delete/query info), Unicode file system (FindFirstFileW,
     * Chinese filenames, copy/move/delete, attributes, temp file, full path),
     * events/mutex/semaphore, wide environment/system calls, shlwapi/shell
     * path helpers and CommandLineToArgvW. Prints PASS/FAIL to the console
     * and draws the same rows in a window for the QEMU screenshot. */
    {"compatdemo.exe", k_app_compatdemo_exe, &k_app_compatdemo_exe_len},
    /* WPS Office compatibility self-test: Unicode window/message/GDI path,
     * zh-CN/en-US locale info, shell known folders, OLE/IMM32/uxtheme/DWM/
     * winmm and the Kingsoft registry layout. */
    {"wpsdemo.exe", k_app_wpsdemo_exe, &k_app_wpsdemo_exe_len},
    /* Not runnable, and here to say so out loud: a real 32-bit PE image and a
     * 16-bit .COM. Opening either has to produce the loader's one honest
     * rejection line rather than a silent nothing. */
    {"hello32.exe", k_app_hello32_exe, &k_app_hello32_exe_len},
    {"dosdemo.com", k_app_dosdemo_com, &k_app_dosdemo_com_len},
};

UINT32 apps_win32_count(void) {
  return (UINT32)(sizeof(g_win32) / sizeof(g_win32[0]));
}

const char *apps_win32_name(UINT32 i) {
  if (i >= apps_win32_count()) {
    return 0;
  }
  return g_win32[i].name;
}

UINT32 apps_win32_size(UINT32 i) {
  if (i >= apps_win32_count()) {
    return 0;
  }
  return *g_win32[i].size;
}

int apps_win32_find(const char *name) {
  UINT32 i;

  for (i = 0; i < apps_win32_count(); i++) {
    if (name_is(g_win32[i].name, name)) {
      return (int)i;
    }
  }
  return -1;
}

int apps_win32_launch(UINT32 i) {
  int rc;

  if (i >= apps_win32_count()) {
    return -1;
  }
  if (!session_logged_in()) {
    return APPS_EAUTH;
  }
  if (sched_find_name(g_win32[i].name) != 0) {
    return APPS_ERUNNING;
  }
  kputs("[APPS] launching ");
  kputs(g_win32[i].name);
  kputs(" (");
  kputs_hex(*g_win32[i].size);
  kputs(" bytes)\n");
  rc = pe_load(g_win32[i].name, g_win32[i].data, *g_win32[i].size);
  if (rc != 0) {
    kputs("[APPS] win32 spawn failed: ");
    kputs_hex((UINT64)(INT64)rc);
    kputs("\n");
  }
  return rc;
}

/* ---- PE32 images, executed by the WOW32 compatibility executor -------- */

static const app_t g_wow32[] = {
    {"wowdemo.exe", k_app_wowdemo32_exe, &k_app_wowdemo32_exe_len},
};

UINT32 apps_wow32_count(void) {
  return (UINT32)(sizeof(g_wow32) / sizeof(g_wow32[0]));
}

const char *apps_wow32_name(UINT32 i) {
  return (i < apps_wow32_count()) ? g_wow32[i].name : 0;
}

UINT32 apps_wow32_size(UINT32 i) {
  return (i < apps_wow32_count()) ? *g_wow32[i].size : 0u;
}

int apps_wow32_find(const char *name) {
  UINT32 i;

  for (i = 0u; i < apps_wow32_count(); i++) {
    if (name_is(g_wow32[i].name, name)) return (int)i;
  }
  return -1;
}

int apps_wow32_launch(UINT32 i) {
  int rc;

  if (i >= apps_wow32_count()) return -1;
  if (!session_logged_in()) return APPS_EAUTH;
  if (sched_find_name(g_wow32[i].name) != 0) return APPS_ERUNNING;
  kputs("[APPS] launching PE32 ");
  kputs(g_wow32[i].name);
  kputs(" (");
  kputs_hex(*g_wow32[i].size);
  kputs(" bytes)\n");
  rc = pe32_load(g_wow32[i].name, g_wow32[i].data, *g_wow32[i].size);
  if (rc != 0) {
    kputs("[APPS] WOW32 spawn failed: ");
    kputs_hex((UINT64)(INT64)rc);
    kputs("\n");
  }
  return rc;
}

#else /* !CONFIG_NOVUS_WIN32 */

UINT32 apps_win32_count(void) { return 0; }
const char *apps_win32_name(UINT32 i) { (void)i; return 0; }
UINT32 apps_win32_size(UINT32 i) { (void)i; return 0; }
int apps_win32_find(const char *name) { (void)name; return -1; }
int apps_win32_launch(UINT32 i) { (void)i; return -1; }
UINT32 apps_wow32_count(void) { return 0; }
const char *apps_wow32_name(UINT32 i) { (void)i; return 0; }
UINT32 apps_wow32_size(UINT32 i) { (void)i; return 0; }
int apps_wow32_find(const char *name) { (void)name; return -1; }
int apps_wow32_launch(UINT32 i) { (void)i; return -1; }

#endif /* CONFIG_NOVUS_WIN32 */
