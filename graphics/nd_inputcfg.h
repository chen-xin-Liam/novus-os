/**
 * Novus OS - mouse and keyboard input configuration (core state).
 *
 * Pure, allocation-free state shared by the input decoder (graphics/nd_input.c)
 * and the sysinfo service. Persistence lives in kernel/input_cfg.c.
 *
 * Settings:
 *   speed          pointer speed percent, 20..400 (100 = 1:1)
 *   accel          acceleration strength percent, 0..100 (0 = off)
 *   repeat_delay   key repeat delay in ms, 100..2000 (after first repeat,
 *                  the repeat interval is ND_INPUTCFG_REPEAT_INTERVAL_MS)
 *   swap_buttons   swap left and right mouse buttons
 */

#ifndef NOVUS_ND_INPUTCFG_H
#define NOVUS_ND_INPUTCFG_H

#include "uefi.h"

#define ND_INPUTCFG_SPEED_MIN        20u
#define ND_INPUTCFG_SPEED_MAX        400u
#define ND_INPUTCFG_SPEED_DEFAULT    100u
#define ND_INPUTCFG_SPEED_STEP       10u

#define ND_INPUTCFG_ACCEL_MIN        0u
#define ND_INPUTCFG_ACCEL_MAX        100u
#define ND_INPUTCFG_ACCEL_DEFAULT    0u
#define ND_INPUTCFG_ACCEL_STEP       10u

#define ND_INPUTCFG_REPEAT_MIN_MS    100u
#define ND_INPUTCFG_REPEAT_MAX_MS    2000u
#define ND_INPUTCFG_REPEAT_DEFAULT_MS 500u
#define ND_INPUTCFG_REPEAT_STEP_MS   50u
#define ND_INPUTCFG_REPEAT_INTERVAL_MS 40u

#define ND_INPUTCFG_ID_SPEED         0u
#define ND_INPUTCFG_ID_ACCEL         1u
#define ND_INPUTCFG_ID_REPEAT_DELAY  2u
#define ND_INPUTCFG_ID_SWAP_BUTTONS  3u

#define ND_INPUTCFG_OK     0
#define ND_INPUTCFG_EINVAL (-1)

typedef struct {
  UINT32 speed;            /* percent 20..400 */
  UINT32 accel;            /* percent 0..100 */
  UINT32 repeat_delay_ms;  /* ms 100..2000 */
  UINT32 swap_buttons;     /* 0 or 1 */
  UINT32 version;
} nd_inputcfg_t;

/* Restore defaults and drop any fractional pointer-movement remainder. */
void nd_inputcfg_reset(void);

const nd_inputcfg_t *nd_inputcfg_get(void);
UINT32 nd_inputcfg_version(void);

/* Individual setters return ND_INPUTCFG_OK or ND_INPUTCFG_EINVAL. */
int nd_inputcfg_set_speed(UINT32 percent);
int nd_inputcfg_set_accel(UINT32 percent);
int nd_inputcfg_set_repeat_delay(UINT32 ms);
int nd_inputcfg_set_swap_buttons(int on);

/* Generic setter keyed by ND_INPUTCFG_ID_*. */
int nd_inputcfg_set(UINT32 id, UINT32 value);

/* Repeat delay rounded up to 10 ms scheduler ticks, and the fixed interval. */
UINT32 nd_inputcfg_repeat_ticks(void);
UINT32 nd_inputcfg_repeat_interval_ticks(void);

/* Swap the low two button bits when swap_buttons is enabled. */
UINT8 nd_inputcfg_map_buttons(UINT8 buttons);

/* Scale a relative pointer movement by speed and acceleration. Fractional
 * pixels are carried across calls in a small remainder so slow speeds still
 * move the pointer instead of truncating every sample to zero. Absolute
 * pointers must not call this. */
void nd_inputcfg_move(INT32 dx, INT32 dy, INT32 *out_dx, INT32 *out_dy);
void nd_inputcfg_move_clear(void);

/* Parse/serialise the fixed text config image. parse returns the number of
 * accepted key/value lines; serialize returns the text length written. */
int nd_inputcfg_parse_config(const char *text, UINT32 len);
UINT32 nd_inputcfg_serialize(char *out, UINT32 cap);

#endif /* NOVUS_ND_INPUTCFG_H */
