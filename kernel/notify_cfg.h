/**
 * Novus OS - persisted per-application notification permissions.
 *
 * The notification queue and history are runtime state in nd_notify.c; only
 * the permission table (allow / silent / deny for each built-in app) is saved
 * to /Novus/kernel/core/notify.cfg. Missing, truncated or corrupt files fall
 * back to allow-all instead of blocking notifications, and a live/non-persistent
 * root keeps changes in RAM only.
 */
#ifndef NOVUS_NOTIFY_CFG_H
#define NOVUS_NOTIFY_CFG_H

#include "uefi.h"

#define NOTIFY_CFG_BYTES 20u

/* Reset nd_notify state and load persisted permissions if available. */
void notify_cfg_init(void);

/* Save the current permission table (no-op on non-persistent roots). */
int notify_cfg_save(void);

/* Change one app's permission and persist it when it changed.
 * Returns 1 changed+saved (or changed on live), 0 unchanged, -1 bad args. */
int notify_cfg_set_perm(UINT32 app, UINT8 mode);

/* Reset all apps to allow and persist if anything changed.
 * Returns 1 changed, 0 already default. */
int notify_cfg_reset_perms(void);

#endif /* NOVUS_NOTIFY_CFG_H */
