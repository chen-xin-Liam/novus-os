/**
 * Novus OS - central animation scheduler and motion profile.
 *
 * Every timed motion in the UI (WM window reveal, shell overlay/dock
 * transitions, widget hover/press) goes through one fixed-size job table.
 * The table is ticked once per scheduler tick (100 Hz) from the WM tick or
 * the no-WM shell tick, so a machine with animations disabled spends zero
 * frames and zero jobs on motion: nd_anim_start() refuses the job and
 * callers render the final state immediately.
 *
 * The profile is tiered so low-end devices can turn motion off entirely:
 *   OFF      - all categories off, 0 ms durations
 *   LOW      - window fade only, half duration (transition/widget off)
 *   STANDARD - window + transition + widget animations, authored duration
 *   FULL     - all categories on, slightly longer duration (130%)
 * Window, transition and widget categories can be toggled individually at
 * any non-OFF level; the configuration is persisted by nd_anim_cfg.c.
 */

#ifndef NOVUS_ND_ANIM_H
#define NOVUS_ND_ANIM_H

#include "uefi.h"

#define ND_ANIM_MAX_JOBS 16u
#define ND_ANIM_TICK_MS  10u

typedef enum {
  ND_ANIM_LEVEL_OFF = 0,
  ND_ANIM_LEVEL_LOW = 1,
  ND_ANIM_LEVEL_STANDARD = 2,
  ND_ANIM_LEVEL_FULL = 3,
  ND_ANIM_LEVEL_COUNT = 4
} nd_anim_level_t;

typedef enum {
  ND_ANIM_CAT_WINDOW = 0,
  ND_ANIM_CAT_TRANSITION = 1,
  ND_ANIM_CAT_WIDGET = 2,
  ND_ANIM_CAT_COUNT = 3
} nd_anim_cat_t;

#define ND_ANIM_PCT_OFF      0u
#define ND_ANIM_PCT_LOW      50u
#define ND_ANIM_PCT_STANDARD 100u
#define ND_ANIM_PCT_FULL     130u

/* Job id namespaces owned by the UI layers. The scheduler treats ids as
 * opaque; these constants keep the three callers from colliding. */
#define ND_ANIM_ID_WINDOW_BASE 0x1000u /* + WM window slot */
#define ND_ANIM_ID_WIDGET_BASE 0x2000u /* + nvgui pool slot */
#define ND_ANIM_ID_SHELL_DOCK  0x3000u

typedef struct {
  UINT32 version;
  UINT8  level;        /* nd_anim_level_t */
  UINT8  window;       /* 0/1 category switch */
  UINT8  transition;   /* 0/1 */
  UINT8  widget;       /* 0/1 */
  UINT8  duration_pct; /* 0 (OFF) .. 200 */
  UINT8  pad[3];
} nd_anim_cfg_t;

typedef struct {
  UINT32 started;
  UINT32 completed;
  UINT32 cancelled;
  UINT32 skipped;  /* refused because the category is off */
  UINT32 dropped;  /* table full: caller snapped to the final frame */
  UINT32 max_active;
} nd_anim_stats_t;

/* Reset runtime state and profile to STANDARD. */
void nd_anim_init(void);

/* Restore the STANDARD profile; returns 1 when anything changed. */
int nd_anim_reset(void);

const nd_anim_cfg_t *nd_anim_cfg(void);
UINT32 nd_anim_version(void);
const nd_anim_stats_t *nd_anim_stats(void);
UINT32 nd_anim_active(void);
UINT32 nd_anim_now(void);

/* Apply a profile. level must be < ND_ANIM_LEVEL_COUNT; at OFF all
 * category switches/duration are normalised to 0; otherwise pct must be
 * 25..200 and switches 0/1. Returns 1 accepted, 0 invalid. */
int nd_anim_apply_cfg(const nd_anim_cfg_t *cfg);

/* Switch the tier preset. Returns 1 changed, 0 unchanged, -1 invalid. */
int nd_anim_set_level(UINT32 level);

/* Toggle one category at a non-OFF level. Returns 1 changed, 0 unchanged
 * (including when the master level is OFF), -1 bad category. */
int nd_anim_set_enabled(UINT32 cat, UINT32 on);

/* Effective state and scaled duration of a category. */
int    nd_anim_enabled(UINT32 cat);
UINT32 nd_anim_duration_ms(UINT32 cat, UINT32 base_ms);
UINT32 nd_anim_ticks(UINT32 cat, UINT32 base_ms);

/* Start/restart a timed job. Returns 1 when the job is scheduled, 0 when
 * the category is disabled, base_ms is zero, the id is zero or the table
 * is full (caller must snap to the final state). */
int nd_anim_start(UINT32 id, UINT32 cat, UINT32 base_ms);

/* 0..999 while running, 1000 when finished or unknown (including when the
 * category was disabled or the job was cancelled). Expired jobs are
 * retired here as well as in nd_anim_tick(). */
UINT32 nd_anim_progress(UINT32 id);

int  nd_anim_cancel(UINT32 id);
UINT32 nd_anim_clear(void);

/* Advance the scheduler clock by one 10 ms tick and retire expired jobs.
 * Returns the number of jobs still active. */
UINT32 nd_anim_tick(void);

/* Ease-out cubic on a 0..1000 scale (shared by shell/WM transitions). */
UINT32 nd_anim_ease_out(UINT32 p);

#endif /* NOVUS_ND_ANIM_H */
