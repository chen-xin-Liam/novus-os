/**
 * Novus OS - touch screen / touch pad gesture recognition.
 *
 * Raw contacts (already mapped to screen pixels) go in; pointer, wheel and
 * key events come out through a callback. The recogniser is independent of
 * the kernel input queue so the exact same state machine is exercised by the
 * host self test and by nd_input.c:
 *
 *   - tap            one finger down + up inside the slop  -> left click
 *   - long press     held past long_press_ms without moving -> right click
 *   - drag           moved past the slop while down         -> left-drag
 *   - edge swipe     swipe inward from the left/right edge  -> back / forward
 *   - two-finger     scroll (wheel), pinch (Ctrl+wheel),
 *     gestures       horizontal swipe (back/forward) and tap (right click)
 *
 * The coordinate mapper rotates/inverts the digitizer's logical rectangle so
 * a tablet panel mounted in portrait or upside down still lands under the
 * finger. All settings live in one global config; touch_cfg.c persists it.
 */

#ifndef NOVUS_ND_TOUCH_H
#define NOVUS_ND_TOUCH_H

#include "uefi.h"

#define ND_TOUCH_MAX_CONTACTS 10u

/* What the HID descriptor said this device is. */
#define ND_TOUCH_KIND_NONE   0u
#define ND_TOUCH_KIND_PAD    1u
#define ND_TOUCH_KIND_SCREEN 2u

/* Touch operating mode.
 *   AUTO: touch screens use the gesture recogniser, touch pads keep the
 *         historical absolute-pointer behaviour.
 *   FULL: every touch-capable HID device (screen or pad) is gesture driven.
 *   POINTER: direct absolute pointer only, gestures bypassed. */
#define ND_TOUCH_MODE_AUTO    0u
#define ND_TOUCH_MODE_FULL    1u
#define ND_TOUCH_MODE_POINTER 2u

/* Output events handed to the consumer. */
#define ND_TOUCH_OUT_MOVE   1u
#define ND_TOUCH_OUT_BUTTON 2u
#define ND_TOUCH_OUT_WHEEL  3u
#define ND_TOUCH_OUT_KEY    4u

typedef struct {
  INT32 x;
  INT32 y;
  UINT8 id;
  UINT8 pad[3];
} nd_touch_contact_t;

typedef struct {
  UINT16 long_press_ms;   /* 200..1500, default 500 */
  UINT16 tap_slop;        /* 4..48 px, default 14 */
  UINT16 swipe_threshold; /* 16..240 px, default 56 */
  UINT16 edge_width;      /* 8..96 px, default 24 */
  UINT16 scroll_step;     /* 8..96 px per wheel notch, default 28 */
  UINT16 pinch_step;      /* 8..96 px per pinch notch, default 24 */
  UINT8  enabled;         /* master switch, default 1 */
  UINT8  two_finger_scroll;
  UINT8  pinch_zoom;
  UINT8  edge_swipe;
  UINT8  mode;            /* ND_TOUCH_MODE_* */
  UINT8  orientation;     /* 0=0, 1=90, 2=180, 3=270 clockwise */
  UINT8  invert_x;
  UINT8  invert_y;
} nd_touch_config_t;

typedef struct {
  UINT32 screens;           /* touch screens reported by HID */
  UINT32 pads;              /* touch pads reported by HID */
  UINT32 frames;            /* contact frames processed */
  UINT32 active_contacts;
  UINT32 max_contacts;
  UINT32 taps;
  UINT32 long_presses;
  UINT32 drags;
  UINT32 swipes;
  UINT32 scroll_notches;
  UINT32 pinch_notches;
  UINT32 edge_backs;
  UINT32 edge_forwards;
  UINT32 two_finger_taps;
} nd_touch_stats_t;

typedef struct {
  UINT8  kind;
  UINT8  button; /* ND_BUTTON_* for BUTTON */
  UINT8  mods;   /* ND_MOD_* for WHEEL/KEY */
  UINT8  down;   /* 1 press, 0 release for BUTTON */
  INT32  x;
  INT32  y;
  INT32  value;  /* wheel notches */
  UINT32 key;
} nd_touch_out_t;

typedef void (*nd_touch_emit_fn)(void *user, const nd_touch_out_t *ev);

/* Recogniser states. */
#define ND_TOUCH_ST_IDLE    0u
#define ND_TOUCH_ST_PENDING 1u
#define ND_TOUCH_ST_DRAG    2u
#define ND_TOUCH_ST_LONG    3u
#define ND_TOUCH_ST_EDGE    4u
#define ND_TOUCH_ST_MULTI   5u
#define ND_TOUCH_ST_WAIT_UP 6u

typedef struct {
  nd_touch_emit_fn emit;
  void   *user;
  UINT8   state;
  UINT8   edge_dir;      /* 1 back, 2 forward */
  UINT8   edge_fired;
  UINT32  start_ms;
  INT32   start_x, start_y;
  INT32   last_x, last_y;
  UINT32  screen_w, screen_h;
  /* multi-finger gesture state */
  UINT8   m_have;
  UINT8   m_tap_ok;
  UINT8   m_scrolled;
  UINT8   m_pinched;
  UINT8   m_swiped;
  UINT32  m_start_ms;
  INT32   m_start_mx, m_start_my;
  INT32   m_last_mx, m_last_my;
  INT32   m_last_dist;
  INT32   m_acc_x, m_acc_y, m_acc_d;
  INT32   m_wait_x, m_wait_y;
  UINT32  m_wait_ms;
  UINT8   m_wait_tap;
} nd_touch_state_t;

/* Global configuration and statistics. */
const nd_touch_config_t *nd_touch_config(void);
void nd_touch_config_defaults(nd_touch_config_t *cfg);
int  nd_touch_config_valid(const nd_touch_config_t *cfg);
int  nd_touch_config_set(const nd_touch_config_t *cfg);
void nd_touch_config_reset(void);

const nd_touch_stats_t *nd_touch_stats(void);
void nd_touch_stats_reset(void);
void nd_touch_note_kind(UINT8 kind);

/* Map a raw digitizer coordinate through the configured rotation/inversion
 * into screen pixels. Ranges may be given in any order; equal limits map to
 * pixel 0. Coordinates are clamped to [0, w-1] x [0, h-1]. */
void nd_touch_map_point(INT32 raw_x, INT32 raw_y,
                        INT32 x_min, INT32 x_max,
                        INT32 y_min, INT32 y_max,
                        INT32 w, INT32 h,
                        INT32 *out_x, INT32 *out_y);

/* Recogniser lifecycle. Call nd_touch_state_init once, then feed every report
 * (including all-fingers-up frames) to nd_touch_frame and call nd_touch_tick
 * from the timer tick so a held finger reaches long-press without waiting for
 * another report. */
void nd_touch_state_init(nd_touch_state_t *st, nd_touch_emit_fn emit,
                         void *user);
void nd_touch_frame(nd_touch_state_t *st, UINT32 now_ms,
                    const nd_touch_contact_t *contacts, int n,
                    UINT32 screen_w, UINT32 screen_h);
void nd_touch_tick(nd_touch_state_t *st, UINT32 now_ms);
void nd_touch_cancel(nd_touch_state_t *st);
int  nd_touch_uses_gestures(UINT8 kind);

#endif /* NOVUS_ND_TOUCH_H */
