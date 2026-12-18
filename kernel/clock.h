/**
 * Novus OS - one clock, two readings (acceptance 2.4).
 *
 * The kernel used to answer "what time is it" from three unrelated places:
 * the CMOS real-time clock (second resolution, and a port read that can spin
 * for a long time while the update-in-progress bit is set), the scheduler's
 * tick counter (monotonic, but only in ticks of ten milliseconds), and the
 * TSC (sub-second, but only meaningful once it has been calibrated).
 *
 * That made three of the acceptance items unreachable:
 *
 *   - The wall clock had no sub-second resolution, so a timer could not be
 *     compared against it and the clock could not be read to microsecond
 *     precision.
 *   - Nothing recorded how far the wall clock had drifted after a network
 *     time sync, so "the clock drifts by more than a second a day" could be
 *     neither measured nor reported.
 *   - A wall-clock change - an administrator setting the time by hand, an NTP
 *     step, a leap second - could reach the code that owns deadlines without
 *     anybody noticing.
 *
 * This module is the one place that answers those questions.
 *
 *   CLOCK_MONOTONIC  nanoseconds since boot. It never moves backwards and is
 *                    not affected by a wall-clock change. Every deadline in
 *                    the kernel is expressed in it, which is what makes a
 *                    manual clock change harmless to running timers.
 *   CLOCK_REALTIME   nanoseconds since the Unix epoch. Read from the CMOS
 *                    clock, but cached and interpolated with the monotonic
 *                    clock so a reader does not do a port read.
 *   CLOCK_BOOTTIME   the same as CLOCK_MONOTONIC on this platform: there is
 *                    no suspend that could make the two differ.
 *
 * The time-of-day read is deliberately *not* done in interrupt context. The
 * CMOS read spins on the update-in-progress bit, and the display path used
 * to ask for the time three times per scheduler tick. The chip is now read
 * by clock_refresh_realtime(), which the kernel's worker task calls; a
 * reader that arrives before the first refresh gets the last value the
 * worker installed.
 *
 * Epoch handling: the kernel counts seconds in a signed 64-bit value, so the
 * 2038 boundary is not a cliff - INT64_MAX seconds is about 292 billion
 * years away. What *is* a cliff is the CMOS chip's two-digit year: it stops
 * being readable past 2100-01-01. clock_epoch_valid() states that window in
 * one place, and every path that turns a wall-clock reading into a timestamp
 * goes through it.
 */

#ifndef NOVUS_CLOCK_H
#define NOVUS_CLOCK_H

#include "uefi.h"

/* Clock ids, matching the POSIX names the applications use. */
#define CLOCK_REALTIME  0u
#define CLOCK_MONOTONIC 1u
#define CLOCK_BOOTTIME  2u

typedef struct {
  INT64  sec;
  UINT32 nsec;
} clock_ts_t;

/* The scheduler runs at 100 Hz. Every tick-quantised value in the kernel
 * (a sleep of N ticks, a deadline of N ticks) is derived from this. */
#define CLOCK_TICKS_PER_SEC 100u
#define CLOCK_TICK_NS      (1000000000ULL / CLOCK_TICKS_PER_SEC)

/* The window of wall-clock readings the kernel accepts. Below 1970 the
 * conversion is not defined; above 2100 the CMOS century byte is no longer
 * trustworthy, so the clock is declared unreadable rather than wrong.
 * The 2038 boundary (2038-01-19T03:14:07Z) sits comfortably inside. */
#define CLOCK_EPOCH_MIN_SEC 0LL
#define CLOCK_EPOCH_MAX_SEC 4102444800LL /* 2100-01-01T00:00:00Z */

/* Nanoseconds since boot. Monotonic: it only ever grows, and a wall-clock
 * change does not touch it. */
UINT64 clock_monotonic_ns(void);

/* Nanoseconds since the Unix epoch. Interpolated from the last CMOS read
 * and the monotonic clock, so it has sub-second resolution without a port
 * read on every call. */
INT64 clock_realtime_ns(void);
INT64 clock_realtime_sec(void);

/* Move the wall clock. The monotonic clock is deliberately untouched: a
 * deadline that was set before the change still expires at the same moment
 * of real time. Returns 0 on success, -1 when the value is outside the
 * window the CMOS chip can represent. */
int clock_set_realtime(INT64 sec);
/* NTP step, preserving fractional seconds and the previous sync baseline. */
int clock_set_realtime_ns(INT64 ns);

/* Read one of the clocks by id. Returns 0 on success. */
int clock_gettime(UINT32 id, clock_ts_t *out);

/* Task-only refresh from ports 0x70/0x71. A manual or NTP step installs
 * a software anchor thereafter, so a worker pass cannot erase the step.
 * Returns 1 on a good sample or when the software anchor is active. */
int clock_refresh_realtime(void);

/* Network time discipline. `offset_ns` is how far the wall clock was from
 * the server (server minus local), `rtt_ns` the network delay. Call after
 * each successful step. Ppm uses elapsed monotonic time since the previous
 * step, or zero for the first sample and after a manual clock change. */
void clock_ntp_discipline(INT64 offset_ns, INT32 rtt_ns);
INT64  clock_last_offset_ns(void);
INT32  clock_last_rtt_ns(void);
INT32  clock_drift_ppm(void);
UINT32 clock_sync_count(void);
UINT64 clock_last_sync_mono_ns(void);

/* Deadline arithmetic, shared by every timer in the kernel. A deadline is
 * an absolute monotonic reading; "reached" is a plain comparison, so a
 * deadline cannot be corrupted by anything that happens to the wall clock. */
UINT64 clock_deadline_after(UINT64 now_ns, UINT64 delay_ns);
int    clock_deadline_reached(UINT64 now_ns, UINT64 deadline_ns);
UINT64 clock_ns_from_ticks(UINT64 ticks);
UINT64 clock_ticks_from_ns(UINT64 ns);

/* Epoch and 2038 helpers. */
int   clock_epoch_valid(INT64 sec);
INT64 clock_sec_add_ns(INT64 sec, UINT32 nsec);

/* The monotonic source is indirected so the host self-test can drive the
 * clock without a timer. A NULL source means the calibrated TSC. */
typedef UINT64 (*clock_source_fn)(void);
void clock_set_source(clock_source_fn fn);
void clock_init(void);

/* How many times a monotonic reading was taken that did not advance. A
 * non-zero count means the source stalled (an uncalibrated TSC, a suspended
 * core); the deadline code treats a stalled clock as "no time has passed",
 * which is the safe direction: a deadline fires late rather than early. */
UINT64 clock_stalled_reads(void);

#endif /* NOVUS_CLOCK_H */
