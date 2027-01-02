#ifndef NOVUS_BOOT_CFG_H
#define NOVUS_BOOT_CFG_H

#include "kernel.h"

#define BOOT_CFG_TIMEOUT_DEFAULT 3u
#define BOOT_CFG_TIMEOUT_MIN     1u
#define BOOT_CFG_TIMEOUT_MAX     30u
#define BOOT_CFG_CHOICE_DESKTOP  0u
#define BOOT_CFG_CHOICE_SHELL    1u

/* Boot checkpoints stored in boot.cfg so a failed boot can say how far it
 * got before it stopped. Values are persisted: append only. */
#define BOOT_STAGE_NONE       0u
#define BOOT_STAGE_EARLY      1u
#define BOOT_STAGE_MENU       2u
#define BOOT_STAGE_DISPLAY    3u
#define BOOT_STAGE_FIRST_FRAME 4u
#define BOOT_STAGE_SHELL      5u
#define BOOT_STAGE_INSTALL    6u
#define BOOT_STAGE_MAX        BOOT_STAGE_INSTALL

/* Load /Novus/kernel/core/boot.cfg, detect an unfinished previous attempt
 * (panic/hang/power cut) and mark this attempt in progress. Call once in
 * kernel init after the persistent root is mounted and before the menu. */
void boot_cfg_init(void);

/* Record a boot checkpoint (persisted when the root is persistent). */
void boot_cfg_set_stage(UINT8 stage);

/* Mark the current boot successful: clears the failure marker and resets the
 * consecutive failure count. `stage` is the successful end checkpoint. */
void boot_cfg_mark_ok(UINT8 stage);

/* Persistent boot menu preferences with clamping on set. */
UINT8 boot_cfg_timeout_sec(void);
UINT8 boot_cfg_set_timeout_sec(UINT8 sec);
UINT8 boot_cfg_default_choice(void);
UINT8 boot_cfg_set_default_choice(UINT8 choice);

/* Previous-boot diagnostic state. prev_failed is 1 only when the previous
 * attempt never reached boot_cfg_mark_ok(). */
int   boot_cfg_prev_failed(void);
UINT8 boot_cfg_prev_stage(void);
UINT8 boot_cfg_fail_count(void);
const char *boot_cfg_stage_name(UINT8 stage);

#endif /* NOVUS_BOOT_CFG_H */
