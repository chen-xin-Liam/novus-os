/**
 * Novus OS - the kernel work queue (acceptance 2.3 item 0058, 2.4 item 0061).
 *
 * A timer interrupt is the wrong place for work that can block: an
 * application image is read off the disk there, a disk is told to spin down
 * there, and a CMOS clock is polled there. The consequence was a desktop
 * that stuttered whenever a program was launched, and a timer that lost
 * ticks while the interrupt was off.
 *
 * The queue is the other half of the fix. An interrupt posts a small item
 * and returns; a task drains the queue. The drain happens in task context,
 * where blocking is allowed, so the work no longer has to be small.
 *
 * The queue is deliberately a fixed ring with no allocation: it is written
 * from interrupt context, where the heap is not a safe place to be, and it
 * has to keep working when the system is under memory pressure.
 *
 * Overflow is not fatal. A full queue drops the newest item and counts it,
 * because the work items are periodic housekeeping (load the pending
 * application, spin the disk down, refresh the clock) and the next round
 * does the same thing again.
 */

#ifndef NOVUS_WORKQUEUE_H
#define NOVUS_WORKQUEUE_H

#include "uefi.h"

/* How many items can be queued at once. */
#define WORKQUEUE_MAX 64u

typedef void (*work_fn_t)(void *arg);

/* Queue one item. Safe from interrupt context: it only takes the lock and
 * copies a small structure. Returns 0 on success, -1 when the queue was
 * full (the item is dropped and counted). */
int workqueue_push(work_fn_t fn, void *arg, const char *name);

/* Run up to `max_items` queued items and return how many ran.
 *
 * Refuses to run in interrupt context: the items may block, and blocking
 * in interrupt context is exactly what item 0061 forbids. A refusal is
 * counted as a violation and the queue is left untouched. */
UINT32 workqueue_run(UINT32 max_items);

/* How many items are waiting, how many have run, how many were dropped
 * because the queue was full, and the high-water mark of the queue depth. */
UINT32 workqueue_pending(void);
UINT32 workqueue_ran(void);
UINT32 workqueue_dropped(void);
UINT32 workqueue_peak(void);

/* Prepare the queue. Called once at boot. */
void workqueue_init(void);

/* Remove every queued item without running it. Used by the boot
 * self-test and by a shutdown path that must not start new work. */
UINT32 workqueue_purge(void);

#endif /* NOVUS_WORKQUEUE_H */
