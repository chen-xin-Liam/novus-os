/**
 * Novus OS - animation profile persistence.
 *
 * The runtime scheduler lives in graphics/nd_anim.c; this module saves its
 * 16-byte profile to /Novus/kernel/core/anim.cfg. A missing, truncated or
 * corrupt file falls back to the STANDARD profile, and a live/non-persistent
 * root keeps changes in RAM only.
 */

#ifndef NOVUS_ND_ANIM_CFG_H
#define NOVUS_ND_ANIM_CFG_H

#include "uefi.h"

#define ANIM_CFG_BYTES 16u

/* Reset the scheduler and load the persisted profile if one is valid. */
void anim_cfg_init(void);

/* Write the current profile (no-op on non-persistent roots). Returns 0 on
 * success / no-op, -1 when the write failed. */
int anim_cfg_save(void);

/* Apply and persist a tier/category change. The runtime return value is
 * passed through: 1 changed, 0 unchanged (or refused in OFF), -1 invalid. */
int anim_cfg_set_level(UINT32 level);
int anim_cfg_set_enabled(UINT32 cat, UINT32 on);

/* Restore STANDARD and persist when anything changed. 1 changed, 0 same. */
int anim_cfg_reset(void);

#endif /* NOVUS_ND_ANIM_CFG_H */
