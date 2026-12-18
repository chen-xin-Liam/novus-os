/**
 * Novus OS - one clock, two readings (acceptance 2.4).
 * See kernel/clock.h for the design.
 */

#include "kernel.h"
#include "clock.h"
#include "irq.h"
#include "rtc.h"
#include <stddef.h>

#define NS_PER_SEC 1000000000LL
#define MAX_WALL_NS (CLOCK_EPOCH_MAX_SEC * NS_PER_SEC)

/* The CMOS provides a coarse boot anchor. After a step the software anchor
 * is authoritative: sampling a whole second must not erase its phase. */
static INT64  g_base_ns;
static UINT64 g_base_mono;
static int    g_base_valid;
static int    g_wall_set;

/* Network discipline. */
static INT64  g_last_offset_ns;
static INT32  g_drift_ppm;
static UINT32 g_sync_count;
static UINT64 g_last_sync_mono;
static int    g_drift_baseline;
static INT32  g_last_rtt_ns;

/* The monotonic source. */
static clock_source_fn g_source;
static UINT64          g_last_mono;
static int             g_have_mono;
static UINT64          g_stalled;

/* The default source: the calibrated TSC. cpu_uptime_us() returns 0 until
 * the TSC rate has been measured, and 0 is a legal monotonic reading only
 * at the very start of boot - which is exactly when it is returned, so the
 * "stalled" counter stays at zero for a calibrated machine. */
static UINT64 default_source(void) {
  UINT64 us = cpu_uptime_us();

  return us > ~(UINT64)0 / 1000u ? ~(UINT64)0 : us * 1000u;
}

void clock_init(void) {
  g_base_ns = 0;
  g_wall_set = 0;
  g_drift_baseline = 0;
  g_last_rtt_ns = 0;
  g_base_mono = 0;
  g_base_valid = 0;
  g_last_offset_ns = 0;
  g_drift_ppm = 0;
  g_sync_count = 0;
  g_last_sync_mono = 0;
  g_source = NULL;
  g_last_mono = 0;
  g_have_mono = 0;
  g_stalled = 0;
}

void clock_set_source(clock_source_fn fn) {
  UINT64 saved = irq_save();

  g_source = fn;
  g_drift_baseline = 0;
  irq_restore(saved);
}

UINT64 clock_stalled_reads(void) { return g_stalled; }

UINT64 clock_monotonic_ns(void) {
  UINT64 saved = irq_save();
  UINT64 now = g_source != NULL ? g_source() : default_source();

  /* A source that does not advance is not a clock. Count it, and keep the
   * last good reading: a deadline must not be considered reached because
   * the source went backwards or stood still. */
  if (g_have_mono && now <= g_last_mono) {
    g_stalled++;
    now = g_last_mono;
  } else {
    g_last_mono = now;
    g_have_mono = 1;
  }
  irq_restore(saved);
  return now;
}

int clock_epoch_valid(INT64 sec) {
  return sec >= CLOCK_EPOCH_MIN_SEC && sec <= CLOCK_EPOCH_MAX_SEC;
}

/* Called with interrupts masked. Compare before subtracting or narrowing. */
static INT64 wall_at(UINT64 now) {
  UINT64 elapsed = now > g_base_mono ? now - g_base_mono : 0;

  if (elapsed > (UINT64)(MAX_WALL_NS - g_base_ns)) return MAX_WALL_NS;
  return g_base_ns + (INT64)elapsed;
}

int clock_refresh_realtime(void) {
  INT64 sec, sample, difference;
  UINT64 saved, now;

  if (g_wall_set) return 1;
  if (!rtc_read_cmos(&sec) || !clock_epoch_valid(sec)) return 0;
  sample = sec * NS_PER_SEC;
  saved = irq_save();
  now = clock_monotonic_ns();
  difference = sample - wall_at(now);
  /* Ignore normal CMOS quantisation but recover from a stalled TSC. */
  if (!g_wall_set && (!g_base_valid || difference >= NS_PER_SEC ||
                      difference <= -NS_PER_SEC)) {
    g_base_ns = sample;
    g_base_mono = now;
    g_base_valid = 1;
  }
  irq_restore(saved);
  return 1;
}

INT64 clock_realtime_ns(void) {
  UINT64 saved = irq_save();
  INT64 ns = g_base_valid ? wall_at(clock_monotonic_ns()) : 0;

  irq_restore(saved);
  return ns;
}

INT64 clock_realtime_sec(void) { return clock_realtime_ns() / NS_PER_SEC; }

int clock_set_realtime_ns(INT64 ns) {
  UINT64 saved;

  if (ns < 0 || ns > MAX_WALL_NS) return -1;
  saved = irq_save();
  g_base_ns = ns;
  g_base_mono = clock_monotonic_ns();
  g_base_valid = 1;
  g_wall_set = 1;
  irq_restore(saved);
  return 0;
}

int clock_set_realtime(INT64 sec) {
  if (!clock_epoch_valid(sec)) return -1;
  /* An administrative step is not oscillator drift. */
  g_drift_baseline = 0;
  return clock_set_realtime_ns(sec * NS_PER_SEC);
}

int clock_gettime(UINT32 id, clock_ts_t *out) {
  if (out == NULL) {
    return -1;
  }
  switch (id) {
    case CLOCK_MONOTONIC:
    case CLOCK_BOOTTIME: {
      UINT64 ns = clock_monotonic_ns();

      out->sec = (INT64)(ns / 1000000000ULL);
      out->nsec = (UINT32)(ns % 1000000000ULL);
      return 0;
    }
    case CLOCK_REALTIME: {
      INT64 ns = clock_realtime_ns();

      out->sec = ns / 1000000000LL;
      out->nsec = (UINT32)(ns % 1000000000LL);
      return 0;
    }
    default:
      return -1;
  }
}

/* Rounded, saturating signed ppm without a 128-bit division runtime dependency.
 * The ordinary case needs only one division; for very large offsets compare
 * wide products instead. Unsigned negation also handles INT64_MIN. */
static INT32 drift_ppm(INT64 offset, UINT64 elapsed) {
  UINT64 mag = offset < 0 ? 0u - (UINT64)offset : (UINT64)offset;
  UINT64 limit = offset < 0 ? 2147483648ULL : 2147483647ULL;
  UINT64 ppm = 0;

  if (mag <= (~(UINT64)0 - elapsed / 2u) / 1000000u) {
    ppm = (mag * 1000000u + elapsed / 2u) / elapsed;
    if (ppm > limit) ppm = limit;
  } else {
    unsigned __int128 scaled = (unsigned __int128)mag * 1000000u + elapsed / 2u;
    while (ppm < limit) {
      UINT64 mid = (ppm + limit + 1u) / 2u;
      if ((unsigned __int128)mid * elapsed <= scaled) ppm = mid;
      else limit = mid - 1u;
    }
  }
  return (INT32)(offset < 0 ? -(INT64)ppm : (INT64)ppm);
}

void clock_ntp_discipline(INT64 offset_ns, INT32 rtt_ns) {
  UINT64 saved = irq_save();
  UINT64 now = clock_monotonic_ns();

  /* Each accepted sample steps away the preceding offset. The new offset
   * accumulated since that step, not during this packet's flight. */
  g_drift_ppm = g_drift_baseline && now > g_last_sync_mono
                    ? drift_ppm(offset_ns, now - g_last_sync_mono) : 0;
  g_last_offset_ns = offset_ns;
  g_last_rtt_ns = rtt_ns > 0 ? rtt_ns : 0;
  if (g_sync_count != ~(UINT32)0) g_sync_count++;
  g_last_sync_mono = now;
  g_drift_baseline = 1;
  irq_restore(saved);
}

INT32  clock_last_rtt_ns(void) { return g_last_rtt_ns; }
INT64  clock_last_offset_ns(void) { return g_last_offset_ns; }
INT32  clock_drift_ppm(void) { return g_drift_ppm; }
UINT32 clock_sync_count(void) { return g_sync_count; }
UINT64 clock_last_sync_mono_ns(void) { return g_last_sync_mono; }

UINT64 clock_deadline_after(UINT64 now_ns, UINT64 delay_ns) {
  UINT64 deadline = now_ns + delay_ns;

  /* A deadline that wrapped would be in the past, and the timer would fire
   * immediately. The monotonic clock has 584 years of range, so this only
   * matters for a caller that asked for an absurd delay - but the answer
   * then has to be "very far away", not "now". */
  if (deadline < now_ns) {
    return ~(UINT64)0;
  }
  return deadline;
}

int clock_deadline_reached(UINT64 now_ns, UINT64 deadline_ns) {
  if (deadline_ns == 0u) {
    return 0; /* "no deadline" never expires */
  }
  return now_ns >= deadline_ns;
}

UINT64 clock_ns_from_ticks(UINT64 ticks) {
  if (ticks > ~(UINT64)0 / CLOCK_TICK_NS) return ~(UINT64)0;
  return ticks * CLOCK_TICK_NS;
}

UINT64 clock_ticks_from_ns(UINT64 ns) {
  return ns / CLOCK_TICK_NS;
}

INT64 clock_sec_add_ns(INT64 sec, UINT32 nsec) {
  const INT64 max = 9223372036854775807LL;
  INT64 carry = nsec / 1000000000u;

  return sec > max - carry ? max : sec + carry;
}
