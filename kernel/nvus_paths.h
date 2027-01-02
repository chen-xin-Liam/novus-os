/**
 * Novus OS - canonical paths in the standard root tree.
 *
 * These used to be four flat files in "/". They now live in the tree that
 * fs/novusfs/rootfs_layout.h seeds into every system image, so the same
 * path works on a live image, on an installed GPT partition and in the
 * self test. Keep every path here rather than repeating string literals:
 * a typo in one of them silently creates a second file at first boot.
 */
#ifndef NOVUS_NVUS_PATHS_H
#define NOVUS_NVUS_PATHS_H

#define NVUS_FONT_DIR       "/Novus/font"   /* user drop folder: .ttf/.otf */
#define NVUS_FONT_FILE      "/Novus/fonts/font.bin"
#define NVUS_FONT_CFG       "/Novus/fonts/font.cfg" /* built-in face choice */
#define NVUS_LANG_FILE      "/Novus/kernel/core/language.cfg"
#define NVUS_TERMS_FILE     "/Novus/kernel/core/terms.cfg"
#define NVUS_BOOT_CFG_FILE  "/Novus/kernel/core/boot.cfg"
#define NVUS_HOTKEY_CFG_FILE "/Novus/kernel/core/hotkeys.cfg"
#define NVUS_NOTIFY_CFG_FILE "/Novus/kernel/core/notify.cfg"
#define NVUS_FIREWALL_CFG_FILE "/Novus/kernel/core/firewall.cfg"
#define NVUS_USERS_DB_FILE  "/ProgramData/Security/users.db"
#define NVUS_ICON_DIR       "/Novus/icons"  /* user drop folder: shell .ico */
#define NVUS_REGISTRY_FILE  "/Novus/wincompat/system32/registry.cfg"
#define NVUS_SERVICES_FILE  "/Novus/kernel/core/services.cfg"

#define NVUS_FSINFO_FILE    "/.novusfs/fsinfo"
#define NVUS_MOUNTS_FILE    "/.novusfs/mounts.json"
#define NVUS_TRASH_DIR      "/.novusfs/trash"
#define NVUS_HOME_DIR       "/Users/alice"

#endif /* NOVUS_NVUS_PATHS_H */
