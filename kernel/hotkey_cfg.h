/**
 * Novus OS - persistence for the global hotkey table.
 *
 * The table lives in /Novus/kernel/core/hotkeys.cfg as a fixed 512-byte
 * text image (newline separated "action=chord" lines, NUL padded). A fixed
 * size lets the kernel reuse vfs_read_file() like boot.cfg; anything after
 * the first NUL is padding. A missing or corrupt file leaves the built-in
 * defaults in place, and live media keeps changes in RAM without writing.
 */

#ifndef NOVUS_HOTKEY_CFG_H
#define NOVUS_HOTKEY_CFG_H

#define HOTKEY_CFG_BYTES 512u

void hotkey_cfg_init(void);
int  hotkey_cfg_save(void);

#endif /* NOVUS_HOTKEY_CFG_H */
