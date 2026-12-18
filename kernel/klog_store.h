/* Novus OS - previous-boot kernel log on the installed NovusFS root. */
#ifndef NOVUS_KLOG_STORE_H
#define NOVUS_KLOG_STORE_H

#include "kernel.h"

#define KLOG_STORE_DIR   "/Novus/logs/boot"
#define KLOG_STORE_SLOT0 "kernel.0"
#define KLOG_STORE_SLOT1 "kernel.1"

/* Best effort from a task with interrupts enabled, never from an IRQ or
 * panic path. The first eligible call loads history and saves any public log;
 * subsequent calls throttle writes (and failures). force skips the interval,
 * but not the interrupt, root, or re-entry checks. */
void klog_store_service(int force);

/* Copy the newest complete lines of the previous saved boot, chronological
 * and NUL-terminated. cap includes the terminator; return value excludes it.
 * A NULL or zero-sized buffer gets no write. No disk access; returns empty
 * before the first successful history scan or if neither slot is valid. */
UINT32 klog_store_previous(char *dst, UINT32 cap);

/* Previous saved boot's generation, or zero when none has been loaded. */
UINT64 klog_store_previous_generation(void);

#endif /* NOVUS_KLOG_STORE_H */
