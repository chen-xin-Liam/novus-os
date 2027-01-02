/**
 * Novus OS - touch screen / touch pad configuration persistence.
 *
 * Stored as a fixed 64-byte image at /Novus/kernel/core/touch.cfg:
 *   0..3   "TCFG"
 *   4       version (1)
 *   5       flags: bit0 enabled, bit1 two-finger scroll, bit2 pinch zoom,
 *           bit3 edge swipe, bits4..5 mode (0 auto, 1 full, 2 pointer)
 *   6       orientation (0..3)
 *   7       invert: bit0 X, bit1 Y
 *   8..9    long_press_ms   (little endian)
 *   10..11  tap_slop
 *   12..13  swipe_threshold
 *   14..15  edge_width
 *   16..17  scroll_step
 *   18..19  pinch_step
 *   20..63  zero padding
 *
 * A missing or malformed file leaves the built-in defaults in place; live
 * media keeps changes in RAM because vfs_root_persistent() is false.
 */

#ifndef NOVUS_TOUCH_CFG_H
#define NOVUS_TOUCH_CFG_H

#include "uefi.h"

#define TOUCH_CFG_BYTES 64u
#define TOUCH_CFG_VERSION 1u

void touch_cfg_init(void);
int  touch_cfg_save(void);

/* Pack/unpack helpers exposed for host tests and the sysinfo layer. */
void touch_cfg_pack(const UINT8 *cfg_ptr, UINT8 *buf);
int  touch_cfg_unpack(const UINT8 *buf, UINT32 len, void *cfg_out);

#endif /* NOVUS_TOUCH_CFG_H */
