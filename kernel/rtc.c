/**
 * Novus OS - CMOS real-time clock.
 *
 * Registers of interest: 0x00 seconds, 0x02 minutes, 0x04 hours, 0x0A
 * status A (bit 7 = update in progress), 0x0B status B (bit 2 = binary
 * mode, bit 1 = 24 hour). QEMU and every PC implement this, so it is the
 * cheapest way to put a real clock on the taskbar.
 */

#include "kernel.h"
#include <stddef.h>
#include "cpu.h"
#include "irq.h"
#include "rtc.h"
#include "../fs/vfs.h"

#define CMOS_INDEX 0x70u
#define CMOS_DATA  0x71u

#define RTC_STAT_A 0x0Au
#define RTC_STAT_B 0x0Bu

static UINT8 cmos_read(UINT8 reg) {
  io_out8(CMOS_INDEX, reg);
  return io_in8(CMOS_DATA);
}

static UINT8 bcd_to_bin(UINT8 v) { return (UINT8)((v & 0x0Fu) + ((v >> 4) * 10u)); }

/* Correction from NTP, in seconds, applied on top of the CMOS clock. The
 * hardware keeps ticking; only the offset changes when a sync succeeds. */
static volatile INT64 g_clock_adj;

/* Display offset east of UTC, in whole hours. The CMOS clock and NTP both
 * carry UTC; only the presentation is shifted. This used to be a two entry
 * table ({0, 8}) with its index held in RAM, which meant the choice made in
 * the first-boot wizard was gone after the next reboot - the taskbar clock,
 * the calendar and the automatic light/dark switch all fell back to UTC. */
static INT32 g_tz_offset;

#define RTC_TZ_FILE  "/Novus/kernel/core/timezone.cfg"
#define RTC_TZ_MAGIC 0x425A5456u /* "VTZB" */
#define RTC_TZ_MAX   14

typedef struct {
  UINT32 magic;
  INT32  hours;
} rtc_tz_cfg_t;

int rtc_tz_hours(void) { return (int)g_tz_offset; }

static void rtc_tz_save(void) {
  rtc_tz_cfg_t cfg;
  vfs_fs_t    *fs;

  if (!vfs_root_persistent()) {
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  cfg.magic = RTC_TZ_MAGIC;
  cfg.hours = g_tz_offset;
  if (vfs_write_file(fs, RTC_TZ_FILE, &cfg, sizeof(cfg)) != 0) {
    kputs("[RTC] timezone: could not be saved\n");
  }
}

void rtc_tz_init(void) {
  rtc_tz_cfg_t cfg;
  vfs_fs_t    *fs;

  g_tz_offset = 0;
  if (!vfs_root_persistent()) {
    kputs("[RTC] live session: timezone kept in memory\n");
    return;
  }
  fs = vfs_root();
  if (fs == NULL) {
    return;
  }
  if (vfs_read_file(fs, RTC_TZ_FILE, &cfg, sizeof(cfg)) != 0 ||
      cfg.magic != RTC_TZ_MAGIC || cfg.hours < -RTC_TZ_MAX ||
      cfg.hours > RTC_TZ_MAX) {
    return;
  }
  g_tz_offset = cfg.hours;
  kputs("[RTC] timezone: UTC");
  if (g_tz_offset < 0) {
    kputs("-");
    kputs_dec((UINT32)(-g_tz_offset));
  } else {
    kputs("+");
    kputs_dec((UINT32)g_tz_offset);
  }
  kputs("\n");
}

int rtc_tz_set(UINT64 hours) {
  if ((INT64)hours > RTC_TZ_MAX || (INT64)hours < -RTC_TZ_MAX) {
    return -1;
  }
  g_tz_offset = (INT32)hours;
  rtc_tz_save();
  return 0;
}

/* Days since 1970-01-01 (Howard Hinnant's civil-from-days), 32-bit years. */
static UINT64 rtc_days_from_civil(int y, int m, int d) {
  int era, yoe, doy, doe;
  y -= (m <= 2);
  era = (y >= 0 ? y : y - 399) / 400;
  yoe = y - era * 400;
  doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (UINT64)(era * 146097 + doe - 719468);
}

/* Inverse of the above: Unix days -> Gregorian date. */
static void rtc_civil_from_days(UINT64 z, INT32 *year, UINT32 *month,
                                UINT32 *day) {
  UINT64 era;
  UINT32 doe, yoe, doy, mp;

  z += 719468u;
  era = z / 146097u;
  doe = (UINT32)(z - era * 146097u);
  yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
  doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
  mp = (5u * doy + 2u) / 153u;
  *day = doy - (153u * mp + 2u) / 5u + 1u;
  *month = (mp < 10u) ? mp + 3u : mp - 9u;
  *year = (INT32)yoe + (INT32)era * 400 + ((*month <= 2u) ? 1 : 0);
}

int rtc_calendar_read(int local, rtc_calendar_t *out) {
  UINT64 t = rtc_unix();
  INT32 year;
  UINT32 month, day;
  UINT64 tod;

  if (t == 0u || out == NULL) return 0;
  if (local) {
    /* Shifting by whole hours can leave the Unix epoch on the west side of
     * zero, so the adjustment is signed and clamped before the unsigned
     * day split. */
    INT64 shifted = (INT64)t + (INT64)rtc_tz_hours() * 3600;

    t = (shifted > 0) ? (UINT64)shifted : 0u;
    if (t == 0u) return 0;
  }
  rtc_civil_from_days(t / 86400u, &year, &month, &day);
  if (year < 1970 || year > 65535) return 0;
  tod = t % 86400u;
  out->year = (UINT16)year;
  out->month = (UINT8)month;
  out->day = (UINT8)day;
  out->hour = (UINT8)(tod / 3600u);
  out->minute = (UINT8)((tod / 60u) % 60u);
  out->second = (UINT8)(tod % 60u);
  out->weekday = (UINT8)((t / 86400u + 4u) % 7u);
  return 1;
}

int rtc_now(UINT8 *hour, UINT8 *minute) {
  rtc_calendar_t now;

  if (hour == NULL || minute == NULL || !rtc_calendar_read(1, &now)) return 0;
  *hour = now.hour;
  *minute = now.minute;
  return 1;
}

int rtc_now_date(UINT16 *year, UINT8 *month, UINT8 *day) {
  rtc_calendar_t now;

  if (year == NULL || month == NULL || day == NULL ||
      !rtc_calendar_read(1, &now)) return 0;
  *year = now.year;
  *month = now.month;
  *day = now.day;
  return 1;
}

/* Raw CMOS time, before any NTP correction. */
static UINT64 rtc_unix_raw(void) {
  UINT8 s, mi, h, d, mo, y, c, b, pm;
  UINT32 spins;
  UINT64 flags = irq_save();

  for (spins = 0; spins < 100000u; spins++) {
    if ((cmos_read(RTC_STAT_A) & 0x80u) == 0u) {
      break;
    }
  }
  if (spins == 100000u) {
    irq_restore(flags);
    return 0;
  }
  s = cmos_read(0x00);
  mi = cmos_read(0x02);
  h = cmos_read(0x04);
  d = cmos_read(0x07);
  mo = cmos_read(0x08);
  y = cmos_read(0x09);
  c = cmos_read(0x32);          /* century register (0x20 => 2000s) */
  b = cmos_read(RTC_STAT_B);
  irq_restore(flags);
  pm = h & 0x80u;
  if ((b & 0x02u) == 0u) h &= 0x7fu;

  if ((b & 0x04u) == 0u) {     /* BCD mode */
    s = bcd_to_bin(s);
    mi = bcd_to_bin(mi);
    h = bcd_to_bin(h);
    d = bcd_to_bin(d);
    mo = bcd_to_bin(mo);
    y = bcd_to_bin(y);
    c = bcd_to_bin(c);
  }
  if ((b & 0x02u) == 0u) {     /* 12 hour mode */
    if (h < 1u || h > 12u) return 0;
    if (h == 12u) {
      h = 0;
    }
    if (pm != 0u) {
      h = (UINT8)(h + 12u);
    }
  }
  if (h > 23u || mi > 59u || s > 59u || d < 1u || d > 31u || mo < 1u ||
      mo > 12u || y > 99u) {
    return 0;
  }
  {
    int yy = (c == 0u ? 20 : (int)c) * 100 + (int)y;
    if (yy < 1970) return 0;
    UINT64 days = rtc_days_from_civil(yy, (int)mo, (int)d);
    return days * 86400u + (UINT64)h * 3600u + (UINT64)mi * 60u +
           (UINT64)s;
  }
}

UINT64 rtc_unix(void) {
  UINT64 base = rtc_unix_raw();
  INT64  adj;

  if (base == 0u) {
    return 0u;
  }
  adj = g_clock_adj;
  if (adj >= 0) {
    return base + (UINT64)adj;
  }
  {
    UINT64 back = (UINT64)(-adj);

    return (base > back) ? base - back : 0u;
  }
}

void rtc_set_unix(UINT64 now) {
  UINT64 base = rtc_unix_raw();

  if (base == 0u || now == 0u) {
    return;
  }
  g_clock_adj = (now >= base) ? (INT64)(now - base) : -(INT64)(base - now);
}
