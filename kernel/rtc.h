/**
 * Novus OS - CMOS real-time clock (M9 desktop clock).
 *
 * The taskbar shows the wall clock, and the only source of it on a PC is
 * the RTC behind ports 0x70/0x71. Reading it needs no interrupt and no
 * setup: pick the register, wait for the update-in-progress bit to clear,
 * convert from BCD if the chip is in BCD mode.
 */

#ifndef NOVUS_RTC_H
#define NOVUS_RTC_H

#include "uefi.h"

typedef struct {
  UINT16 year;
  UINT8 month, day, hour, minute, second, weekday;
} rtc_calendar_t;
_Static_assert(sizeof(rtc_calendar_t) == 8u, "calendar ABI");

/* UTC when local == 0, system timezone otherwise. */
int rtc_calendar_read(int local, rtc_calendar_t *out);
int rtc_tz_hours(void);
/* Sets the display offset (whole hours east of UTC) and persists it to the
 * system partition. Returns -1 when the value is out of range. */
int rtc_tz_set(UINT64 hours);
/* Loads the persisted offset once the system partition is mounted; call it
 * before anything asks for local time. */
void rtc_tz_init(void);

/* Current local time. Returns 1 on success, 0 when the chip did not
 * settle (or the machine has no RTC), in which case nothing is written. */
int rtc_now(UINT8 *hour, UINT8 *minute);

/* Current local date. Returns 1 on success, 0 when the chip reads back
 * something out of range. The taskbar's second clock line needs this,
 * and rtc_unix() alone cannot give it without doing the civil calendar
 * arithmetic twice. */
int rtc_now_date(UINT16 *year, UINT8 *month, UINT8 *day);

/* Current Unix timestamp (seconds since 1970-01-01), including any software
 * correction installed by rtc_set_unix(). Returns 0 when the CMOS chip reads
 * invalid. Used for TLS certificate validity checks and time sync. */
UINT64 rtc_unix(void);

/* Correct the software clock to `now` without touching CMOS. The value is an
 * offset from the hardware clock, so the RTC keeps ticking between NTP syncs
 * and all readers (taskbar, Win32, TLS) see the corrected time. */
void rtc_set_unix(UINT64 now);

#endif /* NOVUS_RTC_H */
