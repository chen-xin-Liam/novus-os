/**
 * Novus OS - global hotkey table persistence (see hotkey_cfg.h).
 */

#include "kernel.h"
#include "hotkey_cfg.h"
#include "nvus_paths.h"
#include "nd_hotkey.h"
#include "vfs.h"

void hotkey_cfg_init(void) {
  vfs_fs_t *fs;
  char      buf[HOTKEY_CFG_BYTES];

  nd_hotkey_reset_all();
  nd_hotkey_set_capture(0);
  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  if (vfs_read_file(fs, NVUS_HOTKEY_CFG_FILE, buf, sizeof(buf)) == 0) {
    (void)nd_hotkey_parse_config(buf, sizeof(buf));
  }
}

int hotkey_cfg_save(void) {
  vfs_fs_t *fs;
  char      buf[HOTKEY_CFG_BYTES];
  UINT32    i;

  if (!vfs_root_persistent()) {
    return 0; /* live media: values stay in RAM */
  }
  fs = vfs_root();
  if (fs == NULL) {
    return -1;
  }
  for (i = 0u; i < sizeof(buf); i++) {
    buf[i] = '\0';
  }
  (void)nd_hotkey_serialize(buf, sizeof(buf));
  if (vfs_write_file(fs, NVUS_HOTKEY_CFG_FILE, buf, sizeof(buf)) != 0) {
    return -1;
  }
  return 0;
}
