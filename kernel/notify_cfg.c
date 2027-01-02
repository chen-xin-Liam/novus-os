/**
 * Novus OS - persisted per-application notification permissions.
 */
#include "notify_cfg.h"
#include "nvus_paths.h"
#include "nd_notify.h"
#include "../fs/vfs.h"
#include "kernel.h"

#define NOTIFY_CFG_MAGIC   0x4746434Eu /* "NCFG" little-endian on disk */
#define NOTIFY_CFG_VERSION 1u

typedef struct {
  UINT32 magic;
  UINT16 version;
  UINT8  count;
  UINT8  pad;
  UINT8  perm[ND_NOTIFY_APP_COUNT];
  UINT8  reserved[2];
} notify_cfg_disk_t;

_Static_assert(sizeof(notify_cfg_disk_t) == NOTIFY_CFG_BYTES,
               "notify.cfg layout");

static int notify_cfg_valid(const notify_cfg_disk_t *d) {
  UINT32 i;

  if (d->magic != NOTIFY_CFG_MAGIC || d->version != NOTIFY_CFG_VERSION ||
      d->count != ND_NOTIFY_APP_COUNT) {
    return 0;
  }
  for (i = 0u; i < ND_NOTIFY_APP_COUNT; i++) {
    if (d->perm[i] > ND_NOTIFY_PERM_DENY) {
      return 0;
    }
  }
  return 1;
}

static void notify_cfg_fill(notify_cfg_disk_t *d) {
  UINT32 i;

  memset(d, 0, sizeof(*d));
  d->magic = NOTIFY_CFG_MAGIC;
  d->version = NOTIFY_CFG_VERSION;
  d->count = (UINT8)ND_NOTIFY_APP_COUNT;
  for (i = 0u; i < ND_NOTIFY_APP_COUNT; i++) {
    d->perm[i] = nd_notify_perm(i);
  }
}

int notify_cfg_save(void) {
  notify_cfg_disk_t d;
  vfs_fs_t *fs;

  if (!vfs_root_persistent()) {
    return 0;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return -1;
  }
  notify_cfg_fill(&d);
  if (vfs_write_file(fs, NVUS_NOTIFY_CFG_FILE, &d, sizeof(d)) != 0) {
    kputs("[NOTIFY] cfg: write failed\n");
    return -1;
  }
  return 0;
}

void notify_cfg_init(void) {
  vfs_fs_t *fs;
  notify_cfg_disk_t disk;
  UINT32 i;

  nd_notify_init();
  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  memset(&disk, 0, sizeof(disk));
  if (vfs_read_file(fs, NVUS_NOTIFY_CFG_FILE, &disk, sizeof(disk)) != 0 ||
      !notify_cfg_valid(&disk)) {
    return;
  }
  for (i = 0u; i < ND_NOTIFY_APP_COUNT; i++) {
    (void)nd_notify_set_perm(i, disk.perm[i]);
  }
  kputs("[NOTIFY] cfg: loaded app permissions\n");
}

int notify_cfg_set_perm(UINT32 app, UINT8 mode) {
  int rc = nd_notify_set_perm(app, mode);

  if (rc < 0) {
    return -1;
  }
  if (rc > 0) {
    (void)notify_cfg_save();
  }
  return rc;
}

int notify_cfg_reset_perms(void) {
  int rc = nd_notify_perm_reset();

  if (rc > 0) {
    (void)notify_cfg_save();
  }
  return rc;
}
