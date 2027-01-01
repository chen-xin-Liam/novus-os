/**
 * Novus OS - Dock shell configuration.
 *
 * The dock is drawn by the kernel shell (graphics/nd_demo.c), so its
 * settings live next to the theme: a small runtime record read by the
 * layout on every rebuild and exposed to ring-3 clients through sysinfo.
 * A version counter lets the shell notice changes without polling fields.
 */

#ifndef NOVUS_ND_DOCK_H
#define NOVUS_ND_DOCK_H

#include "uefi.h"

typedef enum {
  ND_DOCK_ALIGN_CENTER = 0,
  ND_DOCK_ALIGN_LEFT = 1,
  ND_DOCK_ALIGN_RIGHT = 2
} nd_dock_align_t;

typedef enum {
  ND_DOCK_SIZE_SMALL = 0,
  ND_DOCK_SIZE_MEDIUM = 1,
  ND_DOCK_SIZE_LARGE = 2
} nd_dock_size_t;

typedef enum {
  ND_DOCK_GLASS = 0,
  ND_DOCK_FROSTED = 1,
  ND_DOCK_SOLID = 2
} nd_dock_opacity_t;

/* sysinfo_dock_t.id values; the same ids work over IPC and in-process. */
enum {
  ND_DOCK_SET_ALIGN = 0,
  ND_DOCK_SET_SIZE = 1,
  ND_DOCK_SET_OPACITY = 2,
  ND_DOCK_SET_AUTO_HIDE = 3,
  ND_DOCK_SET_SHOW_SEARCH = 4,
  ND_DOCK_SET_SHOW_TRAY = 5,
  ND_DOCK_SET_SHOW_CLOCK = 6,
  ND_DOCK_SET_SHOW_DOTS = 7,
  ND_DOCK_SET_RESET = 8
};

typedef struct {
  UINT32 version;
  UINT8  align;        /* nd_dock_align_t */
  UINT8  size;         /* nd_dock_size_t */
  UINT8  opacity;      /* nd_dock_opacity_t */
  UINT8  auto_hide;    /* 0/1 */
  UINT8  show_search;  /* 0/1 */
  UINT8  show_tray;    /* 0/1 */
  UINT8  show_clock;   /* 0/1 */
  UINT8  show_dots;    /* 0/1 */
  UINT8  pad[4];
} nd_dock_cfg_t;

const nd_dock_cfg_t *nd_dock_cfg(void);
UINT32 nd_dock_version(void);
/* 860, 1000 or 1160 permille of the base dock geometry. */
UINT32 nd_dock_scale(void);
/* Apply one ND_DOCK_SET_* value. Returns 1 when accepted. */
int    nd_dock_set(UINT32 id, UINT32 value);
void   nd_dock_reset(void);

#endif /* NOVUS_ND_DOCK_H */
