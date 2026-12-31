#ifndef NOVUS_POWER_H
#define NOVUS_POWER_H

#include "uefi.h"

void power_init(UINT64 mmap, UINT64 size, UINT64 stride);
void power_off(void);

/* Same S5 transition without the disk spin-down: only safe to call when the
 * caller cannot sleep (the shell asks for the shutdown from the timer
 * interrupt, once its last frame has been presented). */
void power_off_now(void);
/* Register the ACPI SCI handler in the deferred phase (the IRQ layer
 * comes up after power_init). See power.c power_sci_arm. */
void power_sci_deferred(void);
/* Polling fallback for the fixed power-button event; called every tick
 * from the scheduler idle loop, self-rate-limited. */
void power_button_poll(void);

/* Deferred S5: the timer context only arms the request, the first syscall
 * entry from a task flushes and parks the block devices before S5, and the
 * timer falls back to power_off_now() if no task shows up in time. */
void power_off_deferred(void);
int  power_shutdown_pending(void);
void power_shutdown_service(void);
void power_shutdown_tick(void);

void power_reboot(void);

#endif
