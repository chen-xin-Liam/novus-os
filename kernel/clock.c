/**
 * Novus OS - one clock, two readings (acceptance 2.4).
 * See kernel/clock.h for the design.
 */

#include "kernel.h"
#include "clock.h"
#include "irq.h"
#include "rtc.h"
#include <stddef.h>

/* The wall-clock cache. `base_sec` is the CMOS reading, `base_mono` the
 * monotonic reading taken at the same moment, and the current time is
 * base_sec plus the monotonic time that has passed since then. */
static INT64  g_base_sec;
static UINT64 g_base_mono;
static int    g_base_valid;

/* Network discipline. */
static INT64  g_last_offset_ns;
static INT32  g_drift_ppm;
static UINT32 g_sync_count;
static UINT64 g_last_sync_mono;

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
  return cpu_uptime_us() * 1000ULL;
}

void clock_init(void) {
  g_base_sec = 0;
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
  g_have_mono = 0;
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

int clock_refresh_realtime(void) {
  UINT64 raw = rtc_unix();
  UINT64 mono;
  INT64  sec;

  /* rtc_unix() returns 0 both for "the chip read 1970-01-01" and for "the
   * chip did not settle". The first is a legal instant and the second is
   * not; the kernel cannot tell them apart from the value alone, so the
   * cache keeps the previous reading when the new one is not inside the
   * window the chip can represent. */
  sec = (INT64)raw;
  if (!clock_epoch_valid(sec)) {
    return 0;
  }
  mono = clock_monotonic_ns();
  {
    UINT64 saved = irq_save();

    g_base_sec = sec;
    g_base_mono = mono;
    g_base_valid = 1;
    irq_restore(saved);
  }
  return 1;
}

INT64 clock_realtime_ns(void) {
  UINT64 saved = irq_save();
  INT64  sec = g_base_sec;
  UINT64 base = g_base_mono;
  int    valid = g_base_valid;

  irq_restore(saved);
  if (!valid) {
    /* Nothing has been cached yet: fall back to the chip so the very first
     * reader gets a real answer. */
    if (clock_refresh_realtime()) {
      saved = irq_save();
      sec = g_base_sec;
      base = g_base_mono;
      valid = g_base_valid;
      irq_restore(saved);
    }
  }
  if (!valid) {
    return 0;
  }
  {
    UINT64 now = clock_monotonic_ns();
    INT64  elapsed = (INT64)(now - base);

    if (elapsed < 0) {
      elapsed = 0;
    }
    /* Keep the sub-second part honest: the interpolation is only good
     * until the next CMOS read, and the worker refreshes it every second.
     * Beyond that the value would drift, so it is clamped to one second
     * of interpolation. */
    if (elapsed > 1000000000LL) {
      elapsed = 1000000000LL;
    }
    return sec * 1000000000LL + elapsed;
  }
}

INT64 clock_realtime_sec(void) {
  INT64 ns = clock_realtime_ns();

  return ns / 1000000000LL;
}

int clock_set_realtime(INT64 sec) {
  if (!clock_epoch_valid(sec)) {
    return -1;
  }
  rtc_set_unix((UINT64)sec);
  return clock_refresh_realtime();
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

void clock_ntp_discipline(INT64 offset_ns, INT32 rtt_ns) {
  UINT64 saved = irq_save();

  g_last_offset_ns = offset_ns;
  g_sync_count++;
  g_last_sync_mono = g_have_mono ? g_last_mono : 0u;
  /* The residual drift is what is left of the offset once the round-trip
   * uncertainty is taken out. The round trip is the only measure of how
   * far the two clocks had drifted apart while the exchange was in
   * flight, so half of it is the uncertainty on the offset. */
  if (rtt_ns > 0) {
    g_drift_ppm = (INT32)((offset_ns * 1000LL) / (INT64)rtt_ns);
  } else {
    g_drift_ppm = 0;
  }
  irq_restore(saved);
}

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
  return ticks * CLOCK_TICK_NS;
}

UINT64 clock_ticks_from_ns(UINT64 ns) {
  return ns / CLOCK_TICK_NS;
}

INT64 clock_sec_add_ns(INT64 sec, UINT32 nsec) {
  if (nsec >= 1000000000u) {
    sec += (INT64)(nsec / 1000000000u);
    nsec %= 1000000000u;
  }
  return sec;
}
