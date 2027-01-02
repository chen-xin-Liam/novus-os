#include "nd_multimon.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

static nd_mm_output_t g_outs[ND_MM_MAX_OUTPUTS];
static UINT32         g_count;
static UINT32         g_topology = ND_MM_MODE_CLONE;

static int dim_ok(UINT32 w, UINT32 h) {
  return w >= 320u && h >= 200u && w <= 8192u && h <= 4320u;
}

static int refresh_ok(UINT32 mhz) {
  return mhz == 0u || (mhz >= 1000u && mhz <= 1000000u);
}

static int rects_overlap(INT32 ax, INT32 ay, UINT32 aw, UINT32 ah,
                         INT32 bx, INT32 by, UINT32 bw, UINT32 bh) {
  INT64 ax1 = (INT64)ax + (INT64)aw;
  INT64 ay1 = (INT64)ay + (INT64)ah;
  INT64 bx1 = (INT64)bx + (INT64)bw;
  INT64 by1 = (INT64)by + (INT64)bh;

  return ax < bx1 && bx < ax1 && ay < by1 && by < ay1;
}

void nd_mm_reset(void) {
  UINT32 i;

  for (i = 0u; i < ND_MM_MAX_OUTPUTS; i++) {
    UINT32 k;

    g_outs[i].present = 0u;
    g_outs[i].enabled = 0u;
    g_outs[i].primary = 0u;
    g_outs[i].digital = 0u;
    g_outs[i].phys_width = 0u;
    g_outs[i].phys_height = 0u;
    g_outs[i].width = 0u;
    g_outs[i].height = 0u;
    g_outs[i].refresh_mhz = 0u;
    g_outs[i].pref_width = 0u;
    g_outs[i].pref_height = 0u;
    g_outs[i].pref_refresh_mhz = 0u;
    g_outs[i].x = 0;
    g_outs[i].y = 0;
    g_outs[i].mode_count = 0u;
    for (k = 0u; k < ND_MM_MAX_MODES; k++) {
      g_outs[i].modes[k].width = 0u;
      g_outs[i].modes[k].height = 0u;
      g_outs[i].modes[k].refresh_mhz = 0u;
    }
  }
  g_count = 0u;
  g_topology = ND_MM_MODE_CLONE;
}

int nd_mm_add_mode(UINT32 index, UINT32 w, UINT32 h, UINT32 refresh_mhz) {
  nd_mm_output_t *o;
  UINT32          i;

  if (index >= g_count || !dim_ok(w, h) || !refresh_ok(refresh_mhz)) {
    return -1;
  }
  o = &g_outs[index];
  for (i = 0u; i < o->mode_count; i++) {
    if (o->modes[i].width == w && o->modes[i].height == h &&
        o->modes[i].refresh_mhz == refresh_mhz) {
      return 0;
    }
  }
  if (o->mode_count >= ND_MM_MAX_MODES) {
    return -1;
  }
  o->modes[o->mode_count].width = w;
  o->modes[o->mode_count].height = h;
  o->modes[o->mode_count].refresh_mhz = refresh_mhz;
  o->mode_count++;
  return 0;
}

int nd_mm_add_output(UINT32 phys_w, UINT32 phys_h, int digital, int primary,
                     UINT32 cur_w, UINT32 cur_h, UINT32 refresh_mhz,
                     UINT32 pref_w, UINT32 pref_h, UINT32 pref_refresh_mhz) {
  nd_mm_output_t *o;
  UINT32          idx, i;
  int             have_primary = 0;

  if (g_count >= ND_MM_MAX_OUTPUTS || !dim_ok(phys_w, phys_h)) {
    return -1;
  }
  if (cur_w == 0u || cur_h == 0u) {
    cur_w = phys_w;
    cur_h = phys_h;
  }
  if (!dim_ok(cur_w, cur_h) || !refresh_ok(refresh_mhz) ||
      !refresh_ok(pref_refresh_mhz)) {
    return -1;
  }
  for (i = 0u; i < g_count; i++) {
    if (g_outs[i].primary) {
      have_primary = 1;
    }
  }
  idx = g_count++;
  o = &g_outs[idx];
  o->present = 1u;
  o->digital = (UINT8)(digital ? 1u : 0u);
  o->primary = (UINT8)((primary || !have_primary) ? 1u : 0u);
  if (o->primary) {
    for (i = 0u; i < idx; i++) {
      g_outs[i].primary = 0u;
    }
  }
  o->enabled = o->primary;
  o->phys_width = phys_w;
  o->phys_height = phys_h;
  o->width = cur_w;
  o->height = cur_h;
  o->refresh_mhz = refresh_mhz;
  o->pref_width = pref_w;
  o->pref_height = pref_h;
  o->pref_refresh_mhz = pref_refresh_mhz;
  o->x = 0;
  o->y = 0;
  o->mode_count = 0u;
  if (nd_mm_add_mode(idx, cur_w, cur_h, refresh_mhz) != 0) {
    return -1;
  }
  if (pref_w != 0u && pref_h != 0u && dim_ok(pref_w, pref_h)) {
    (void)nd_mm_add_mode(idx, pref_w, pref_h, pref_refresh_mhz);
  }
  return (int)idx;
}

UINT32 nd_mm_count(void) { return g_count; }

UINT32 nd_mm_topology(void) { return g_topology; }

const nd_mm_output_t *nd_mm_output(UINT32 index) {
  if (index >= g_count) {
    return NULL;
  }
  return &g_outs[index];
}

int nd_mm_enabled_count(void) {
  UINT32 i;
  int    n = 0;

  for (i = 0u; i < g_count; i++) {
    if (g_outs[i].present && g_outs[i].enabled) {
      n++;
    }
  }
  return n;
}

int nd_mm_any_enabled(void) { return nd_mm_enabled_count() > 0; }

int nd_mm_primary_index(void) {
  UINT32 i;

  for (i = 0u; i < g_count; i++) {
    if (g_outs[i].present && g_outs[i].primary && g_outs[i].enabled) {
      return (int)i;
    }
  }
  return -1;
}

/* Keep the extended desktop canonical: the top-left of the union of enabled
 * outputs sits at (0,0), so canvas and pointer coordinates never have to
 * carry a negative origin. Clone mode does not touch stored positions, which
 * lets a switch to extend restore the previous arrangement. */
static void normalize_layout(void) {
  INT32  min_x = 0, min_y = 0;
  UINT32 i;
  int    any = 0;

  if (g_topology != ND_MM_MODE_EXTEND) {
    return;
  }
  for (i = 0u; i < g_count; i++) {
    if (g_outs[i].present && g_outs[i].enabled) {
      if (!any || g_outs[i].x < min_x) {
        min_x = g_outs[i].x;
      }
      if (!any || g_outs[i].y < min_y) {
        min_y = g_outs[i].y;
      }
      any = 1;
    }
  }
  if (!any || (min_x == 0 && min_y == 0)) {
    return;
  }
  for (i = 0u; i < g_count; i++) {
    if (g_outs[i].present && g_outs[i].enabled) {
      g_outs[i].x -= min_x;
      g_outs[i].y -= min_y;
    }
  }
}

/* A resolution change or topology switch can make two monitors overlap. Move
 * the later one to the right of everything placed before it rather than
 * silently leaving two viewports drawing the same desktop area. */
static void resolve_overlaps(void) {
  UINT32 i;

  if (g_topology != ND_MM_MODE_EXTEND) {
    return;
  }
  for (i = 0u; i < g_count; i++) {
    UINT32 j;
    int    moved = 1;

    if (!g_outs[i].present || !g_outs[i].enabled) {
      continue;
    }
    while (moved) {
      moved = 0;
      for (j = 0u; j < i; j++) {
        if (!g_outs[j].present || !g_outs[j].enabled) {
          continue;
        }
        if (rects_overlap(g_outs[i].x, g_outs[i].y, g_outs[i].width,
                          g_outs[i].height, g_outs[j].x, g_outs[j].y,
                          g_outs[j].width, g_outs[j].height)) {
          INT32 max_right = g_outs[j].x + (INT32)g_outs[j].width;

          for (j = 0u; j < i; j++) {
            INT32 r;

            if (!g_outs[j].present || !g_outs[j].enabled) {
              continue;
            }
            r = g_outs[j].x + (INT32)g_outs[j].width;
            if (r > max_right) {
              max_right = r;
            }
          }
          g_outs[i].x = max_right;
          g_outs[i].y = 0;
          moved = 1;
          break;
        }
      }
    }
  }
  normalize_layout();
}

int nd_mm_set_topology(UINT32 mode) {
  if (mode != ND_MM_MODE_CLONE && mode != ND_MM_MODE_EXTEND) {
    return -1;
  }
  g_topology = mode;
  if (mode == ND_MM_MODE_EXTEND) {
    resolve_overlaps();
  }
  return 0;
}

int nd_mm_enable(UINT32 index, int enabled) {
  nd_mm_output_t *o;
  UINT32          i;
  INT32           max_right = 0;
  int             have = 0;

  if (index >= g_count || !g_outs[index].present) {
    return -1;
  }
  o = &g_outs[index];
  if (enabled) {
    if (o->enabled) {
      return 0;
    }
    o->enabled = 1u;
    for (i = 0u; i < g_count; i++) {
      if (i != index && g_outs[i].present && g_outs[i].enabled) {
        INT32 r = g_outs[i].x + (INT32)g_outs[i].width;

        if (!have || r > max_right) {
          max_right = r;
        }
        have = 1;
      }
    }
    /* A newly enabled output starts to the right of the existing desktop
     * (the user can then place it left/above/below or free-position it). */
    o->x = have ? max_right : 0;
    o->y = 0;
    if (g_topology == ND_MM_MODE_EXTEND) {
      resolve_overlaps();
    }
    return 0;
  }
  if (o->primary || !o->enabled) {
    return o->primary ? -1 : 0;
  }
  if (nd_mm_enabled_count() <= 1) {
    return -1;
  }
  o->enabled = 0u;
  if (g_topology == ND_MM_MODE_EXTEND) {
    normalize_layout();
  }
  return 0;
}

int nd_mm_set_primary(UINT32 index) {
  UINT32 i;

  if (index >= g_count || !g_outs[index].present) {
    return -1;
  }
  if (!g_outs[index].enabled) {
    if (nd_mm_enable(index, 1) != 0) {
      return -1;
    }
  }
  for (i = 0u; i < g_count; i++) {
    g_outs[i].primary = (UINT8)(i == index ? 1u : 0u);
  }
  return 0;
}

int nd_mm_set_resolution(UINT32 index, UINT32 w, UINT32 h,
                         UINT32 refresh_mhz) {
  nd_mm_output_t *o;
  UINT32          i;
  int             found = -1;
  UINT32          best_refresh = 0u;

  if (index >= g_count || !g_outs[index].present) {
    return -1;
  }
  o = &g_outs[index];
  for (i = 0u; i < o->mode_count; i++) {
    if (o->modes[i].width != w || o->modes[i].height != h) {
      continue;
    }
    if (refresh_mhz != 0u) {
      if (o->modes[i].refresh_mhz == refresh_mhz) {
        found = (int)i;
        break;
      }
    } else if (found < 0 || o->modes[i].refresh_mhz > best_refresh) {
      found = (int)i;
      best_refresh = o->modes[i].refresh_mhz;
    }
  }
  if (found < 0) {
    return -1;
  }
  o->width = w;
  o->height = h;
  o->refresh_mhz = o->modes[found].refresh_mhz;
  if (g_topology == ND_MM_MODE_EXTEND) {
    resolve_overlaps();
  }
  return 0;
}

int nd_mm_set_position(UINT32 index, INT32 x, INT32 y) {
  nd_mm_output_t *o;
  UINT32          i;

  if (index >= g_count || !g_outs[index].present || !g_outs[index].enabled) {
    return -1;
  }
  if (x < -16384 || y < -16384 || x > 16384 || y > 16384) {
    return -1;
  }
  o = &g_outs[index];
  for (i = 0u; i < g_count; i++) {
    if (i == index || !g_outs[i].present || !g_outs[i].enabled) {
      continue;
    }
    if (rects_overlap(x, y, o->width, o->height, g_outs[i].x, g_outs[i].y,
                      g_outs[i].width, g_outs[i].height)) {
      return -1;
    }
  }
  o->x = x;
  o->y = y;
  normalize_layout();
  return 0;
}

int nd_mm_place_relative(UINT32 index, UINT32 rel) {
  nd_mm_output_t *o;
  const nd_mm_output_t *base;
  INT32           bx, by, nx, ny;
  UINT32          i;
  UINT32          base_index = 0u;

  if (index >= g_count || !g_outs[index].present || !g_outs[index].enabled ||
      rel > ND_MM_REL_BELOW) {
    return -1;
  }
  if (g_outs[index].primary) {
    for (i = 0u; i < g_count; i++) {
      if (i != index && g_outs[i].present && g_outs[i].enabled) {
        base_index = i;
        break;
      }
    }
  } else {
    int p = nd_mm_primary_index();

    if (p < 0) {
      return -1;
    }
    base_index = (UINT32)p;
  }
  if (base_index == index) {
    return -1;
  }
  base = &g_outs[base_index];
  o = &g_outs[index];
  bx = base->x;
  by = base->y;
  switch (rel) {
    case ND_MM_REL_RIGHT:
      nx = bx + (INT32)base->width;
      ny = by;
      break;
    case ND_MM_REL_LEFT:
      nx = bx - (INT32)o->width;
      ny = by;
      break;
    case ND_MM_REL_ABOVE:
      nx = bx;
      ny = by - (INT32)o->height;
      break;
    default:
      nx = bx;
      ny = by + (INT32)base->height;
      break;
  }
  for (i = 0u; i < g_count; i++) {
    if (i == index || !g_outs[i].present || !g_outs[i].enabled) {
      continue;
    }
    if (rects_overlap(nx, ny, o->width, o->height, g_outs[i].x, g_outs[i].y,
                      g_outs[i].width, g_outs[i].height)) {
      return -1;
    }
  }
  o->x = nx;
  o->y = ny;
  normalize_layout();
  return 0;
}

int nd_mm_auto_layout(void) {
  int    p = nd_mm_primary_index();
  INT32  curx = 0;
  UINT32 i;

  if (p < 0) {
    return -1;
  }
  g_outs[p].x = 0;
  g_outs[p].y = 0;
  curx = (INT32)g_outs[p].width;
  for (i = 0u; i < g_count; i++) {
    if ((int)i == p || !g_outs[i].present || !g_outs[i].enabled) {
      continue;
    }
    g_outs[i].x = curx;
    g_outs[i].y = 0;
    curx += (INT32)g_outs[i].width;
  }
  return 0;
}

int nd_mm_canvas_size(UINT32 *width, UINT32 *height) {
  INT32  min_x = 0, min_y = 0, max_x = 0, max_y = 0;
  UINT32 i;
  int    any = 0;

  if (g_count == 0u) {
    return -1;
  }
  if (g_topology == ND_MM_MODE_CLONE) {
    int p = nd_mm_primary_index();

    if (p < 0) {
      return -1;
    }
    if (width != NULL) {
      *width = g_outs[p].width;
    }
    if (height != NULL) {
      *height = g_outs[p].height;
    }
    return 0;
  }
  for (i = 0u; i < g_count; i++) {
    INT32 x1, y1;

    if (!g_outs[i].present || !g_outs[i].enabled) {
      continue;
    }
    x1 = g_outs[i].x + (INT32)g_outs[i].width;
    y1 = g_outs[i].y + (INT32)g_outs[i].height;
    if (!any) {
      min_x = g_outs[i].x;
      min_y = g_outs[i].y;
      max_x = x1;
      max_y = y1;
      any = 1;
    } else {
      if (g_outs[i].x < min_x) min_x = g_outs[i].x;
      if (g_outs[i].y < min_y) min_y = g_outs[i].y;
      if (x1 > max_x) max_x = x1;
      if (y1 > max_y) max_y = y1;
    }
  }
  if (!any || max_x <= min_x || max_y <= min_y) {
    return -1;
  }
  if (width != NULL) {
    *width = (UINT32)(max_x - min_x);
  }
  if (height != NULL) {
    *height = (UINT32)(max_y - min_y);
  }
  return 0;
}

int nd_mm_view(UINT32 index, INT32 *x, INT32 *y, UINT32 *w, UINT32 *h) {
  INT32  min_x = 0, min_y = 0;
  UINT32 i;
  int    any = 0;
  UINT32 cw, ch;

  if (index >= g_count || !g_outs[index].present || !g_outs[index].enabled) {
    return -1;
  }
  if (nd_mm_canvas_size(&cw, &ch) != 0) {
    return -1;
  }
  if (g_topology == ND_MM_MODE_CLONE) {
    if (x != NULL) *x = 0;
    if (y != NULL) *y = 0;
    if (w != NULL) *w = cw;
    if (h != NULL) *h = ch;
    return 0;
  }
  for (i = 0u; i < g_count; i++) {
    if (!g_outs[i].present || !g_outs[i].enabled) {
      continue;
    }
    if (!any || g_outs[i].x < min_x) min_x = g_outs[i].x;
    if (!any || g_outs[i].y < min_y) min_y = g_outs[i].y;
    any = 1;
  }
  if (x != NULL) *x = g_outs[index].x - min_x;
  if (y != NULL) *y = g_outs[index].y - min_y;
  if (w != NULL) *w = g_outs[index].width;
  if (h != NULL) *h = g_outs[index].height;
  return 0;
}

UINT32 nd_mm_frame_us(UINT32 index) {
  UINT32 r;

  if (index >= g_count || !g_outs[index].present) {
    return 0u;
  }
  r = g_outs[index].refresh_mhz;
  if (r < 1000u || r > 1000000u) {
    return 0u;
  }
  return (UINT32)((1000000000ULL + (UINT64)r / 2u) / (UINT64)r);
}
