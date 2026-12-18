/**
 * Novus OS - "are we in an interrupt?" (acceptance 2.4, item 0061).
 *
 * The acceptance item says an interrupt handler must not block, must not
 * sleep and must not run a long operation. Nothing enforced that: the timer
 * interrupt used to load an application image off the disk, and the display
 * path asked the CMOS clock for the time three times per tick, each of
 * which spins on the update-in-progress bit.
 *
 * A rule that is only written down is a rule that decays. This module
 * makes it a fact about the machine: the interrupt paths bracket themselves
 * with irqctx_enter() and irqctx_leave(), and the operations that may block
 * or may take a long time ask irqctx_active() before they start.
 *
 * Two things follow from that:
 *
 *   - An operation that finds itself in interrupt context refuses to run
 *     and records a violation instead of blocking the CPU. The violation
 *     counter is what the acceptance evidence reports.
 *   - The work queue refuses to drain in interrupt context for the same
 *     reason, so long work has to be posted to it and run from a task.
 */

#ifndef NOVUS_IRQCTX_H
#define NOVUS_IRQCTX_H

#include "uefi.h"

/* Bracket an interrupt handler. The nesting counter is what makes the
 * answer correct for an interrupt that arrives while another one is
 * being handled. */
void irqctx_enter(void);
void irqctx_leave(void);

/* Non-zero while an interrupt handler is running. */
int irqctx_active(void);

/* How deep the nesting got. One is the normal case. */
UINT32 irqctx_depth(void);

/* Record that an operation which may block or may take a long time was
 * started from interrupt context. The name is kept so the log says which
 * operation it was. */
void irqctx_violation(const char *what);

/* How many violations have been recorded since boot. */
UINT32 irqctx_violations(void);

/* Reset the counters. Used by the boot self-test. */
void irqctx_reset(void);

#endif /* NOVUS_IRQCTX_H */
