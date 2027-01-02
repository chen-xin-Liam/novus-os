/**
 * Novus OS - touch configuration persistence (see touch_cfg.h).
 */

#include "kernel.h"
#include "touch_cfg.h"
#include "nvus_paths.h"
#include "vfs.h"
#include "nd_touch.h"

static UINT16 cfg_rd16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static void cfg_wr16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

void touch_cfg_pack(const UINT8 *cfg_ptr, UINT8 *buf) {
  const nd_touch_config_t *c = (const nd_touch_config_t *)cfg_ptr;
  UINT32 i;

  for (i = 0u; i < TOUCH_CFG_BYTES; i++) {
    buf[i] = 0u;
  }
  buf[0] = (UINT8)'T';
  buf[1] = (UINT8)'C';
  buf[2] = (UINT8)'F';
  buf[3] = (UINT8)'G';
  buf[4] = (UINT8)TOUCH_CFG_VERSION;
  buf[5] = (UINT8)((c->enabled != 0u ? 0x01u : 0u) |
                   (c->two_finger_scroll != 0u ? 0x02u : 0u) |
                   (c->pinch_zoom != 0u ? 0x04u : 0u) |
                   (c->edge_swipe != 0u ? 0x08u : 0u) |
                   ((c->mode & 0x03u) << 4));
  buf[6] = (UINT8)(c->orientation & 0x03u);
  buf[7] = (UINT8)((c->invert_x != 0u ? 0x01u : 0u) |
                   (c->invert_y != 0u ? 0x02u : 0u));
  cfg_wr16(buf + 8, c->long_press_ms);
  cfg_wr16(buf + 10, c->tap_slop);
  cfg_wr16(buf + 12, c->swipe_threshold);
  cfg_wr16(buf + 14, c->edge_width);
  cfg_wr16(buf + 16, c->scroll_step);
  cfg_wr16(buf + 18, c->pinch_step);
}

int touch_cfg_unpack(const UINT8 *buf, UINT32 len, void *cfg_out) {
  nd_touch_config_t c;
  UINT8 flags;

  if (buf == NULL || cfg_out == NULL || len < 20u) {
    return -1;
  }
  if (buf[0] != 'T' || buf[1] != 'C' || buf[2] != 'F' || buf[3] != 'G') {
    return -1;
  }
  if (buf[4] != (UINT8)TOUCH_CFG_VERSION) {
    return -1;
  }
  flags = buf[5];
  if ((flags & 0xE0u) != 0u) {
    return -1;
  }
  c.enabled = (UINT8)((flags & 0x01u) != 0u ? 1u : 0u);
  c.two_finger_scroll = (UINT8)((flags & 0x02u) != 0u ? 1u : 0u);
  c.pinch_zoom = (UINT8)((flags & 0x04u) != 0u ? 1u : 0u);
  c.edge_swipe = (UINT8)((flags & 0x08u) != 0u ? 1u : 0u);
  c.mode = (UINT8)((flags >> 4) & 0x03u);
  c.orientation = (UINT8)(buf[6] & 0x03u);
  if (buf[6] > 3u) {
    return -1;
  }
  if ((buf[7] & 0xFCu) != 0u) {
    return -1;
  }
  c.invert_x = (UINT8)((buf[7] & 0x01u) != 0u ? 1u : 0u);
  c.invert_y = (UINT8)((buf[7] & 0x02u) != 0u ? 1u : 0u);
  c.long_press_ms = cfg_rd16(buf + 8);
  c.tap_slop = cfg_rd16(buf + 10);
  c.swipe_threshold = cfg_rd16(buf + 12);
  c.edge_width = cfg_rd16(buf + 14);
  c.scroll_step = cfg_rd16(buf + 16);
  c.pinch_step = cfg_rd16(buf + 18);
  if (!nd_touch_config_valid(&c)) {
    return -1;
  }
  *(nd_touch_config_t *)cfg_out = c;
  return 0;
}

void touch_cfg_init(void) {
  vfs_fs_t *fs;
  UINT8 buf[TOUCH_CFG_BYTES];
  nd_touch_config_t c;

  nd_touch_config_reset();
  nd_touch_stats_reset();
  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  if (vfs_read_file(fs, NVUS_TOUCH_CFG_FILE, buf, sizeof(buf)) == 0) {
    if (touch_cfg_unpack(buf, sizeof(buf), &c) == 0) {
      (void)nd_touch_config_set(&c);
    }
  }
}

int touch_cfg_save(void) {
  vfs_fs_t *fs;
  UINT8 buf[TOUCH_CFG_BYTES];

  if (!vfs_root_persistent()) {
    return 0; /* live media: values stay in RAM */
  }
  fs = vfs_root();
  if (fs == NULL) {
    return -1;
  }
  touch_cfg_pack((const UINT8 *)nd_touch_config(), buf);
  if (vfs_write_file(fs, NVUS_TOUCH_CFG_FILE, buf, sizeof(buf)) != 0) {
    return -1;
  }
  return 0;
}
