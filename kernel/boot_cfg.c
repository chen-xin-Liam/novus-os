/**
 * Novus OS - boot menu preferences and simple boot-failure diagnostics.
 *
 * The boot menu needs three things that survive a reboot on an installed
 * system and still work on a live image:
 *
 *   - how long the countdown waits before entering the default item;
 *   - which item is the remembered default (desktop or shell-only);
 *   - whether the previous boot reached a usable desktop/shell, and if not,
 *     the last boot stage that was recorded so the menu can explain a
 *     failed boot in one short line.
 *
 * Preferences and the boot attempt marker live together in
 * /Novus/kernel/core/boot.cfg. A corrupt or missing file falls back to the
 * documented defaults instead of preventing boot (same rule as terms.cfg
 * and timezone.cfg). Writing is best effort: live media has no persistent
 * root and keeps the values in RAM only.
 */

#include "boot_cfg.h"
#include "nvus_paths.h"
#include "../fs/vfs.h"

#define BOOT_CFG_MAGIC   0x47464342u /* "BCFG" little-endian on disk */
#define BOOT_CFG_VERSION 1u
#define BOOT_CFG_STATE_OK      1u
#define BOOT_CFG_STATE_RUNNING 2u

typedef struct {
  UINT32 magic;
  UINT16 version;
  UINT8  timeout_sec;
  UINT8  default_choice;
  UINT8  state;
  UINT8  last_stage;
  UINT8  fail_count;
  UINT8  pad;
} boot_cfg_disk_t;

_Static_assert(sizeof(boot_cfg_disk_t) == 12u, "boot.cfg layout");

static boot_cfg_disk_t g_cfg;
static int   g_prev_failed;
static UINT8 g_prev_stage;
static UINT8 g_prev_fail_count;

static int boot_cfg_valid(const boot_cfg_disk_t *d) {
  if (d->magic != BOOT_CFG_MAGIC || d->version != BOOT_CFG_VERSION) {
    return 0;
  }
  if (d->timeout_sec < BOOT_CFG_TIMEOUT_MIN ||
      d->timeout_sec > BOOT_CFG_TIMEOUT_MAX) {
    return 0;
  }
  if (d->default_choice > BOOT_CFG_CHOICE_SHELL) {
    return 0;
  }
  if (d->state != BOOT_CFG_STATE_OK && d->state != BOOT_CFG_STATE_RUNNING) {
    return 0;
  }
  if (d->last_stage > BOOT_STAGE_MAX) {
    return 0;
  }
  return 1;
}

static void boot_cfg_save(void) {
  vfs_fs_t *fs;

  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  if (vfs_write_file(fs, NVUS_BOOT_CFG_FILE, &g_cfg, sizeof(g_cfg)) != 0) {
    kputs("[BOOT] cfg: write failed\n");
  }
}

void boot_cfg_init(void) {
  vfs_fs_t *fs;
  boot_cfg_disk_t disk;

  memset(&g_cfg, 0, sizeof(g_cfg));
  g_cfg.magic = BOOT_CFG_MAGIC;
  g_cfg.version = BOOT_CFG_VERSION;
  g_cfg.timeout_sec = BOOT_CFG_TIMEOUT_DEFAULT;
  g_cfg.default_choice = BOOT_CFG_CHOICE_DESKTOP;
  g_cfg.state = BOOT_CFG_STATE_OK;
  g_cfg.last_stage = BOOT_STAGE_NONE;
  g_cfg.fail_count = 0;
  g_prev_failed = 0;
  g_prev_stage = BOOT_STAGE_NONE;
  g_prev_fail_count = 0;

  if (vfs_root_persistent()) {
    fs = vfs_root();
    if (fs != NULL) {
      memset(&disk, 0, sizeof(disk));
      if (vfs_read_file(fs, NVUS_BOOT_CFG_FILE, &disk, sizeof(disk)) == 0 &&
          boot_cfg_valid(&disk)) {
        g_cfg = disk;
        if (g_cfg.state == BOOT_CFG_STATE_RUNNING) {
          /* The previous attempt never reached boot_cfg_mark_ok(). Keep the
           * last recorded stage as the diagnostic reason and count the
           * consecutive failures up to the byte limit. */
          g_prev_failed = 1;
          g_prev_stage = g_cfg.last_stage;
          if (g_cfg.fail_count < 255u) {
            g_cfg.fail_count++;
          }
          g_prev_fail_count = g_cfg.fail_count;
        } else {
          g_cfg.fail_count = 0;
        }
      }
    }
  }

  /* Mark this attempt in progress before anything that can fail. A normal
   * boot clears it through boot_cfg_mark_ok(); a panic, hang or power cut
   * leaves it set for the next boot's diagnostic. */
  g_cfg.state = BOOT_CFG_STATE_RUNNING;
  g_cfg.last_stage = BOOT_STAGE_EARLY;
  boot_cfg_save();

  kputs("[BOOT] cfg: timeout=");
  kputs_dec((UINT64)g_cfg.timeout_sec);
  kputs("s default=");
  kputs_dec((UINT64)g_cfg.default_choice);
  kputs(" prev_failed=");
  kputs_dec((UINT64)g_prev_failed);
  if (g_prev_failed != 0) {
    kputs(" stage=");
    kputs(boot_cfg_stage_name(g_prev_stage));
    kputs(" fails=");
    kputs_dec((UINT64)g_prev_fail_count);
  }
  kputs("\n");
}

void boot_cfg_set_stage(UINT8 stage) {
  if (stage > BOOT_STAGE_MAX) {
    stage = BOOT_STAGE_MAX;
  }
  if (g_cfg.last_stage == stage) {
    return;
  }
  g_cfg.last_stage = stage;
  boot_cfg_save();
}

void boot_cfg_mark_ok(UINT8 stage) {
  if (stage > BOOT_STAGE_MAX) {
    stage = BOOT_STAGE_MAX;
  }
  if (g_cfg.state == BOOT_CFG_STATE_OK && g_cfg.fail_count == 0u &&
      g_cfg.last_stage == stage) {
    return;
  }
  g_cfg.state = BOOT_CFG_STATE_OK;
  g_cfg.last_stage = stage;
  g_cfg.fail_count = 0;
  boot_cfg_save();
}

UINT8 boot_cfg_timeout_sec(void) {
  return g_cfg.timeout_sec;
}

UINT8 boot_cfg_set_timeout_sec(UINT8 sec) {
  if (sec < BOOT_CFG_TIMEOUT_MIN) {
    sec = BOOT_CFG_TIMEOUT_MIN;
  } else if (sec > BOOT_CFG_TIMEOUT_MAX) {
    sec = BOOT_CFG_TIMEOUT_MAX;
  }
  if (g_cfg.timeout_sec != sec) {
    g_cfg.timeout_sec = sec;
    boot_cfg_save();
  }
  return g_cfg.timeout_sec;
}

UINT8 boot_cfg_default_choice(void) {
  return g_cfg.default_choice;
}

UINT8 boot_cfg_set_default_choice(UINT8 choice) {
  choice = (choice == BOOT_CFG_CHOICE_SHELL) ? BOOT_CFG_CHOICE_SHELL
                                              : BOOT_CFG_CHOICE_DESKTOP;
  if (g_cfg.default_choice != choice) {
    g_cfg.default_choice = choice;
    boot_cfg_save();
  }
  return g_cfg.default_choice;
}

int boot_cfg_prev_failed(void) {
  return g_prev_failed;
}

UINT8 boot_cfg_prev_stage(void) {
  return g_prev_stage;
}

UINT8 boot_cfg_fail_count(void) {
  return g_prev_fail_count;
}

const char *boot_cfg_stage_name(UINT8 stage) {
  switch (stage) {
    case BOOT_STAGE_EARLY:      return "内核初始化";
    case BOOT_STAGE_MENU:       return "引导菜单";
    case BOOT_STAGE_DISPLAY:    return "图形/桌面初始化";
    case BOOT_STAGE_FIRST_FRAME:return "首帧绘制";
    case BOOT_STAGE_SHELL:      return "命令行会话";
    case BOOT_STAGE_INSTALL:    return "安装程序";
    default:                    return "未知阶段";
  }
}
