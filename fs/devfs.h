/**
 * Novus OS - synthetic /dev and /sys file systems. See fs/devfs.c.
 */

#ifndef NOVUS_DEVFS_H
#define NOVUS_DEVFS_H

/* Register and prove the /dev and /sys mounts in the deferred phase.
 * Returns 0 on PASS, 1 on failure (logged). */
int devfs_mount(void);

#endif /* NOVUS_DEVFS_H */
