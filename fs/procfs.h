/**
 * Novus OS - synthetic /proc file system. See fs/procfs.c.
 */

#ifndef NOVUS_PROCFS_H
#define NOVUS_PROCFS_H

/* Register and prove the /proc mount in the deferred phase. Returns 0 on
 * PASS, 1 on failure (logged). */
int procfs_mount(void);

#endif /* NOVUS_PROCFS_H */
