/**
 * Novus OS - multi-monitor topology, modes and relative layout.
 *
 * The display stack keeps one table of outputs, each with the modes the
 * firmware/EDID advertised, a selected logical resolution and refresh rate,
 * an enable flag, and a position on the extended desktop. Clone mode makes
 * every enabled output show the whole primary canvas; extend mode gives each
 * output a viewport at its layout position. The module is pure state: the
 * HAL binds scanouts and blits pixels, while CRTC/sysinfo/settings read and
 * mutate this table. Host tests link this file without any hardware.
 */

#ifndef NOVUS_ND_MULTIMON_H
#define NOVUS_ND_MULTIMON_H

#include "uefi.h"

#define ND_MM_MAX_OUTPUTS 4u
#define ND_MM_MAX_MODES   12u

#define ND_MM_MODE_CLONE  0u
#define ND_MM_MODE_EXTEND 1u

#define ND_MM_REL_RIGHT 0u
#define ND_MM_REL_LEFT  1u
#define ND_MM_REL_ABOVE 2u
#define ND_MM_REL_BELOW 3u

/* One selectable output timing. refresh_mhz is millihertz (60000 = 60.000 Hz);
 * 0 means the firmware exposed the resolution without a timing refresh rate
 * (GOP has no refresh field and the monitor supplied no matching EDID DTD). */
typedef struct {
  UINT32 width;
  UINT32 height;
  UINT32 refresh_mhz;
} nd_mode_t;

typedef struct {
  UINT8  present;          /* output physically exists */
  UINT8  enabled;          /* compositor drives this output */
  UINT8  primary;          /* clone canvas / logical origin owner */
  UINT8  digital;          /* DP/eDP/HDMI vs VGA */
  UINT32 phys_width;       /* firmware scanout pixels */
  UINT32 phys_height;
  UINT32 width;            /* selected logical resolution */
  UINT32 height;
  UINT32 refresh_mhz;      /* selected refresh, 0 unknown */
  UINT32 pref_width;       /* EDID preferred timing */
  UINT32 pref_height;
  UINT32 pref_refresh_mhz;
  INT32  x;                /* layout position on the extended desktop */
  INT32  y;
  UINT32 mode_count;
  nd_mode_t modes[ND_MM_MAX_MODES];
} nd_mm_output_t;

void              nd_mm_reset(void);
int               nd_mm_add_output(UINT32 phys_w, UINT32 phys_h, int digital,
                                   int primary, UINT32 cur_w, UINT32 cur_h,
                                   UINT32 refresh_mhz, UINT32 pref_w,
                                   UINT32 pref_h, UINT32 pref_refresh_mhz);
int               nd_mm_add_mode(UINT32 index, UINT32 w, UINT32 h,
                                 UINT32 refresh_mhz);
UINT32            nd_mm_count(void);
UINT32            nd_mm_topology(void);
const nd_mm_output_t *nd_mm_output(UINT32 index);

int nd_mm_enabled_count(void);
int nd_mm_any_enabled(void);
int nd_mm_primary_index(void);

int nd_mm_set_topology(UINT32 mode);
int nd_mm_enable(UINT32 index, int enabled);
int nd_mm_set_primary(UINT32 index);
int nd_mm_set_resolution(UINT32 index, UINT32 w, UINT32 h, UINT32 refresh_mhz);
int nd_mm_set_position(UINT32 index, INT32 x, INT32 y);
int nd_mm_place_relative(UINT32 index, UINT32 rel);
int nd_mm_auto_layout(void);

/* Logical desktop bounds. Origin is always (0,0); width/height are the
 * primary resolution in clone mode and the bounding box of enabled outputs in
 * extend mode. Returns 0 when there is no output. */
int nd_mm_canvas_size(UINT32 *width, UINT32 *height);

/* Area of the logical desktop shown on output `index`, in desktop pixels.
 * Disabled outputs return -1. In clone mode every enabled output maps the
 * whole canvas. */
int nd_mm_view(UINT32 index, INT32 *x, INT32 *y, UINT32 *w, UINT32 *h);

/* Frame period in microseconds for an output's selected refresh, or 0 when
 * unknown. Keeps pacing decisions out of the hardware layer. */
UINT32 nd_mm_frame_us(UINT32 index);

#endif /* NOVUS_ND_MULTIMON_H */
