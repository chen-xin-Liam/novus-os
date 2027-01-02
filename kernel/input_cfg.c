/**
 * Novus OS - mouse and keyboard input settings persistence.
 */

#include "kernel.h"
#include "input_cfg.h"
#include "nvus_paths.h"
#include "nd_inputcfg.h"
#include "vfs.h"

void input_cfg_init(void) {
  vfs_fs_t *fs;
  char      buf[INPUT_CFG_BYTES];

  nd_inputcfg_reset();
  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  if (vfs_read_file(fs, NVUS_INPUT_CFG_FILE, buf, sizeof(buf)) == 0) {
    (void)nd_inputcfg_parse_config(buf, sizeof(buf));
  }
}

int input_cfg_save(void) {
  vfs_fs_t *fs;
  char      buf[INPUT_CFG_BYTES];
  UINT32    i;

  if (!vfs_root_persistent()) {
    return 0;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return -1;
  }
  for (i = 0u; i < sizeof(buf); i++) {
    buf[i] = '\0';
  }
  (void)nd_inputcfg_serialize(buf, sizeof(buf));
  if (vfs_write_file(fs, NVUS_INPUT_CFG_FILE, buf, sizeof(buf)) != 0) {
    return -1;
  }
  return 0;
}
