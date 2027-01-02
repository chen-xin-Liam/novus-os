/**
 * Novus OS - animation profile persistence (see nd_anim_cfg.h).
 */

#include "kernel.h"
#include "nd_anim_cfg.h"
#include "nd_anim.h"
#include "nvus_paths.h"
#include "vfs.h"

#define ANIM_CFG_MAGIC   0x47464341u /* "ACFG" little-endian on disk */
#define ANIM_CFG_VERSION 1u

typedef struct {
  UINT32 magic;
  UINT16 version;
  UINT8  level;
  UINT8  window;
  UINT8  transition;
  UINT8  widget;
  UINT8  duration_pct;
  UINT8  pad[5];
} anim_cfg_disk_t;

_Static_assert(sizeof(anim_cfg_disk_t) == ANIM_CFG_BYTES,
               "anim.cfg layout");

static int anim_cfg_to_runtime(const anim_cfg_disk_t *d) {
  nd_anim_cfg_t c;

  memset(&c, 0, sizeof(c));
  c.version = 1u;
  c.level = d->level;
  c.window = d->window;
  c.transition = d->transition;
  c.widget = d->widget;
  c.duration_pct = d->duration_pct;
  return nd_anim_apply_cfg(&c);
}

int anim_cfg_save(void) {
  anim_cfg_disk_t d;
  const nd_anim_cfg_t *c = nd_anim_cfg();
  vfs_fs_t *fs;

  if (!vfs_root_persistent()) {
    return 0;
  }
  fs = vfs_root();
  if (fs == 0) {
    return -1;
  }
  memset(&d, 0, sizeof(d));
  d.magic = ANIM_CFG_MAGIC;
  d.version = ANIM_CFG_VERSION;
  d.level = c->level;
  d.window = c->window;
  d.transition = c->transition;
  d.widget = c->widget;
  d.duration_pct = c->duration_pct;
  if (vfs_write_file(fs, NVUS_ANIM_CFG_FILE, &d, sizeof(d)) != 0) {
    kputs("[ANIM] cfg: write failed\n");
    return -1;
  }
  return 0;
}

void anim_cfg_init(void) {
  vfs_fs_t *fs;
  anim_cfg_disk_t disk;

  nd_anim_init();
  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == 0) {
    return;
  }
  memset(&disk, 0, sizeof(disk));
  if (vfs_read_file(fs, NVUS_ANIM_CFG_FILE, &disk, sizeof(disk)) != 0) {
    return;
  }
  if (disk.magic != ANIM_CFG_MAGIC || disk.version != ANIM_CFG_VERSION ||
      !anim_cfg_to_runtime(&disk)) {
    kputs("[ANIM] cfg: invalid anim.cfg, using defaults\n");
    nd_anim_init();
    return;
  }
  kputs("[ANIM] cfg: loaded motion profile\n");
}

int anim_cfg_set_level(UINT32 level) {
  int rc = nd_anim_set_level(level);

  if (rc > 0) {
    (void)anim_cfg_save();
  }
  return rc;
}

int anim_cfg_set_enabled(UINT32 cat, UINT32 on) {
  int rc = nd_anim_set_enabled(cat, on);

  if (rc > 0) {
    (void)anim_cfg_save();
  }
  return rc;
}

int anim_cfg_reset(void) {
  int rc = nd_anim_reset();

  if (rc > 0) {
    (void)anim_cfg_save();
  }
  return rc;
}
