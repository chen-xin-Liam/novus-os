/**
 * Novus OS - Dock shell configuration (runtime state).
 */

#include "uefi.h"
#include "nd_dock.h"

static nd_dock_cfg_t g_cfg = {
    1u,
    ND_DOCK_ALIGN_CENTER,
    ND_DOCK_SIZE_MEDIUM,
    ND_DOCK_GLASS,
    0u, /* auto_hide */
    1u, /* show_search */
    1u, /* show_tray */
    1u, /* show_clock */
    1u, /* show_dots */
    {0u, 0u, 0u, 0u}
};

const nd_dock_cfg_t *nd_dock_cfg(void) { return &g_cfg; }
UINT32 nd_dock_version(void) { return g_cfg.version; }

UINT32 nd_dock_scale(void) {
  switch (g_cfg.size) {
    case ND_DOCK_SIZE_SMALL: return 860u;
    case ND_DOCK_SIZE_LARGE: return 1160u;
    default: return 1000u;
  }
}

void nd_dock_reset(void) {
  UINT32 version = g_cfg.version;

  g_cfg.align = ND_DOCK_ALIGN_CENTER;
  g_cfg.size = ND_DOCK_SIZE_MEDIUM;
  g_cfg.opacity = ND_DOCK_GLASS;
  g_cfg.auto_hide = 0u;
  g_cfg.show_search = 1u;
  g_cfg.show_tray = 1u;
  g_cfg.show_clock = 1u;
  g_cfg.show_dots = 1u;
  g_cfg.version = version + 1u;
}

int nd_dock_set(UINT32 id, UINT32 value) {
  switch (id) {
    case ND_DOCK_SET_ALIGN:
      if (value > (UINT32)ND_DOCK_ALIGN_RIGHT) return 0;
      g_cfg.align = (UINT8)value;
      break;
    case ND_DOCK_SET_SIZE:
      if (value > (UINT32)ND_DOCK_SIZE_LARGE) return 0;
      g_cfg.size = (UINT8)value;
      break;
    case ND_DOCK_SET_OPACITY:
      if (value > (UINT32)ND_DOCK_SOLID) return 0;
      g_cfg.opacity = (UINT8)value;
      break;
    case ND_DOCK_SET_AUTO_HIDE:
      g_cfg.auto_hide = value ? 1u : 0u;
      break;
    case ND_DOCK_SET_SHOW_SEARCH:
      g_cfg.show_search = value ? 1u : 0u;
      break;
    case ND_DOCK_SET_SHOW_TRAY:
      g_cfg.show_tray = value ? 1u : 0u;
      break;
    case ND_DOCK_SET_SHOW_CLOCK:
      g_cfg.show_clock = value ? 1u : 0u;
      break;
    case ND_DOCK_SET_SHOW_DOTS:
      g_cfg.show_dots = value ? 1u : 0u;
      break;
    case ND_DOCK_SET_RESET:
      nd_dock_reset();
      return 1;
    default:
      return 0;
  }
  g_cfg.version++;
  return 1;
}
