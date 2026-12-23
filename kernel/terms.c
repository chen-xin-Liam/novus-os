#include "terms.h"
#include "kernel.h"
#include "../fs/vfs.h"
#include "nvus_paths.h"

#define TERMS_MAGIC 0x52544E56u /* "VNTR" */
#define TERMS_VER_MAX 16u

typedef struct {
  UINT32 magic;
  UINT8  accepted;
  UINT8  pad[3];
  char   version[TERMS_VER_MAX];
} terms_cfg_t;

static UINT8 g_accepted;
static UINT8 g_live;
static char  g_version[TERMS_VER_MAX];

static int version_matches(const char *a) {
  UINT32 i;
  for (i = 0; i < TERMS_VER_MAX; i++) {
    if (a[i] != NOVUS_COMPONENT_TERMS_VERSION[i]) return 0;
    if (a[i] == '\0') return 1;
  }
  return NOVUS_COMPONENT_TERMS_VERSION[TERMS_VER_MAX - 1] == '\0';
}

void terms_init(void) {
  vfs_fs_t *fs;
  terms_cfg_t cfg;
  UINT32 i;

  memset(&g_version, 0, sizeof(g_version));
  g_accepted = 0;
  g_live = (UINT8)(vfs_root_persistent() ? 0 : 1);
  if (g_live != 0u) {
    kputs("[TERMS] live session: terms auto-accepted\n");
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  memset(&cfg, 0, sizeof(cfg));
  if (vfs_read_file(fs, NVUS_TERMS_FILE, &cfg, sizeof(cfg)) == 0 &&
      cfg.magic == TERMS_MAGIC && cfg.accepted == 1u) {
    /* Copy the stored version only when NUL-terminated inside the field. */
    for (i = 0; i < TERMS_VER_MAX && cfg.version[i] != '\0'; i++) {
      g_version[i] = cfg.version[i];
    }
    if (version_matches(g_version)) {
      g_accepted = 1;
      kputs("[TERMS] accepted for version ");
      kputs(NOVUS_COMPONENT_TERMS_VERSION);
      kputs("\n");
    }
  }
}

int terms_accepted(void) {
  return g_live != 0u || (g_accepted != 0u && version_matches(g_version));
}

int terms_live(void) {
  return g_live != 0u;
}

void terms_accept(void) {
  vfs_fs_t *fs;
  terms_cfg_t cfg;
  UINT32 i;

  if (g_live != 0u) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  memset(&cfg, 0, sizeof(cfg));
  cfg.magic = TERMS_MAGIC;
  cfg.accepted = 1;
  for (i = 0; i + 1u < TERMS_VER_MAX && NOVUS_COMPONENT_TERMS_VERSION[i] != '\0'; i++) {
    cfg.version[i] = NOVUS_COMPONENT_TERMS_VERSION[i];
  }
  if (vfs_write_file(fs, NVUS_TERMS_FILE, &cfg, sizeof(cfg)) == 0) {
    memcpy(g_version, cfg.version, sizeof(g_version));
    g_accepted = 1;
    kputs("[TERMS] acceptance saved for version ");
    kputs(NOVUS_COMPONENT_TERMS_VERSION);
    kputs("\n");
  }
}
