//! Pure date, time-zone, Chinese lunar calendar, holiday, reminder and alarm
//! logic shared by the `calendar` application and the host self-test.
//!
//! Everything here is fixed-size, `no_std`, allocation-free and independent of
//! the kernel clock.  UTC instants are seconds since 1970-01-01T00:00:00Z and
//! are converted to a named zone with explicit daylight-saving rules.  The
//! lunar table covers lunar years 1900..=2100 (the same table used by common
//! Chinese calendar implementations) and is treated as read-only data.

#![allow(dead_code)]

use core::fmt::Write as FmtWrite;

/* ------------------------------------------------------------------ */
/* Civil date arithmetic                                              */
/* ------------------------------------------------------------------ */

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Date {
    pub year: i32,
    pub month: u8,
    pub day: u8,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct CivilTime {
    pub year: i32,
    pub month: u8,
    pub day: u8,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
}

pub const WEEKDAY_SUN0: [&str; 7] = ["周日", "周一", "周二", "周三", "周四", "周五", "周六"];
pub const WEEKDAY_MON0: [&str; 7] = ["周一", "周二", "周三", "周四", "周五", "周六", "周日"];

pub fn is_leap_year(year: i32) -> bool {
    (year % 4 == 0 && year % 100 != 0) || year % 400 == 0
}

pub fn days_in_month(year: i32, month: u8) -> u8 {
    match month {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 => if is_leap_year(year) { 29 } else { 28 },
        _ => 0,
    }
}

pub fn is_valid_date(year: i32, month: u8, day: u8) -> bool {
    (1..=12).contains(&month) && day >= 1 && day <= days_in_month(year, month)
}

pub fn is_valid_date_struct(date: Date) -> bool {
    is_valid_date(date.year, date.month, date.day)
}

/// Days since 1970-01-01 for a proleptic Gregorian date (Hinnant).
pub fn days_from_civil(year: i32, month: u8, day: u8) -> i64 {
    let y = year as i64 - if month <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400; /* [0, 399] */
    let mp = if month > 2 { month as i64 - 3 } else { month as i64 + 9 };
    let doy = (153 * mp + 2) / 5 + day as i64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

/// Inverse of `days_from_civil`.
pub fn civil_from_days(days: i64) -> Date {
    let z = days + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097; /* [0, 146096] */
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    Date {
        year: (y + if m <= 2 { 1 } else { 0 }) as i32,
        month: m as u8,
        day: d as u8,
    }
}

pub fn weekday_sun0(date: Date) -> u8 {
    ((days_from_civil(date.year, date.month, date.day) + 4).rem_euclid(7)) as u8
}

pub fn weekday_mon0(date: Date) -> u8 {
    let w = weekday_sun0(date);
    if w == 0 { 6 } else { w - 1 }
}

pub fn add_days(date: Date, delta: i64) -> Date {
    civil_from_days(days_from_civil(date.year, date.month, date.day) + delta)
}

pub fn days_between(a: Date, b: Date) -> i64 {
    days_from_civil(b.year, b.month, b.day) - days_from_civil(a.year, a.month, a.day)
}

/// Shift a year/month by `delta` months, clamping the day to the new month.
pub fn shift_month(year: i32, month: u8, day: u8, delta: i32) -> (i32, u8, u8) {
    let mut v = year as i64 * 12 + (month as i64 - 1) + delta as i64;
    if v < 0 {
        v = 0;
    }
    let y = (v / 12) as i32;
    let m = (v % 12 + 1) as u8;
    let d = day.min(days_in_month(y, m)).max(1);
    (y, m, d)
}

pub fn unix_from_civil(time: CivilTime) -> i64 {
    days_from_civil(time.year, time.month, time.day) * 86400
        + time.hour as i64 * 3600
        + time.minute as i64 * 60
        + time.second as i64
}

pub fn civil_from_unix(secs: i64) -> CivilTime {
    let days = secs.div_euclid(86400);
    let rem = secs.rem_euclid(86400);
    let date = civil_from_days(days);
    CivilTime {
        year: date.year,
        month: date.month,
        day: date.day,
        hour: (rem / 3600) as u8,
        minute: ((rem % 3600) / 60) as u8,
        second: (rem % 60) as u8,
    }
}

/* ------------------------------------------------------------------ */
/* Time zones                                                         */
/* ------------------------------------------------------------------ */

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DstRule {
    None,
    /// Last Sunday March 01:00 UTC -> last Sunday October 01:00 UTC.
    Eu,
    /// Second Sunday March 02:00 local standard -> first Sunday November
    /// 02:00 local daylight.
    Us,
    /// First Sunday October 02:00 local standard -> first Sunday April
    /// 03:00 local daylight (southern hemisphere).
    Sydney,
}

#[derive(Clone, Copy)]
pub struct Zone {
    pub id: &'static str,
    pub cn: &'static str,
    pub en: &'static str,
    pub std_min: i32,
    pub dst_min: i32,
    pub rule: DstRule,
}

pub const ZONE_COUNT: usize = 11;

pub const ZONES: [Zone; ZONE_COUNT] = [
    Zone { id: "UTC", cn: "协调世界时", en: "UTC", std_min: 0, dst_min: 0, rule: DstRule::None },
    Zone { id: "Asia/Shanghai", cn: "北京", en: "Shanghai", std_min: 480, dst_min: 480, rule: DstRule::None },
    Zone { id: "Asia/Tokyo", cn: "东京", en: "Tokyo", std_min: 540, dst_min: 540, rule: DstRule::None },
    Zone { id: "Asia/Singapore", cn: "新加坡", en: "Singapore", std_min: 480, dst_min: 480, rule: DstRule::None },
    Zone { id: "Asia/Kolkata", cn: "加尔各答", en: "Kolkata", std_min: 330, dst_min: 330, rule: DstRule::None },
    Zone { id: "Europe/Moscow", cn: "莫斯科", en: "Moscow", std_min: 180, dst_min: 180, rule: DstRule::None },
    Zone { id: "Europe/London", cn: "伦敦", en: "London", std_min: 0, dst_min: 60, rule: DstRule::Eu },
    Zone { id: "Europe/Paris", cn: "巴黎", en: "Paris", std_min: 60, dst_min: 120, rule: DstRule::Eu },
    Zone { id: "America/New_York", cn: "纽约", en: "New York", std_min: -300, dst_min: -240, rule: DstRule::Us },
    Zone { id: "America/Los_Angeles", cn: "洛杉矶", en: "Los Angeles", std_min: -480, dst_min: -420, rule: DstRule::Us },
    Zone { id: "Australia/Sydney", cn: "悉尼", en: "Sydney", std_min: 600, dst_min: 660, rule: DstRule::Sydney },
];

pub fn zone_at(index: usize) -> &'static Zone {
    &ZONES[if index < ZONE_COUNT { index } else { 0 }]
}

/// Pick the zone whose standard offset matches the kernel's whole-hour
/// timezone setting.  Falls back to UTC for unsupported offsets.
pub fn find_zone_by_std_hours(hours: i64) -> usize {
    let want = hours * 60;
    let mut i = 0;
    while i < ZONE_COUNT {
        if ZONES[i].std_min as i64 == want {
            return i;
        }
        i += 1;
    }
    0
}

fn nth_weekday_day(year: i32, month: u8, weekday_sun0_want: u8, nth: u8) -> u8 {
    let first = weekday_sun0(Date { year, month, day: 1 });
    let mut day = 1u8 + ((weekday_sun0_want + 7 - first) % 7);
    if nth > 1 {
        day = day.saturating_add(7 * (nth - 1));
    }
    let dim = days_in_month(year, month);
    while day > dim {
        day -= 7;
    }
    day
}

fn last_weekday_day(year: i32, month: u8, weekday_sun0_want: u8) -> u8 {
    let dim = days_in_month(year, month);
    let last = weekday_sun0(Date { year, month, day: dim });
    dim - ((last + 7 - weekday_sun0_want) % 7)
}

fn utc_at_minute(year: i32, month: u8, day: u8, minute_of_day: i32) -> i64 {
    days_from_civil(year, month, day) * 86400 + minute_of_day as i64 * 60
}

/// Offset from UTC in minutes for a zone at a UTC instant, including DST.
pub fn zone_offset_minutes_at(zone: &Zone, utc_secs: i64) -> i32 {
    if zone.std_min == zone.dst_min || zone.rule == DstRule::None {
        return zone.std_min;
    }
    let y = civil_from_unix(utc_secs).year;
    let is_dst = match zone.rule {
        DstRule::None => false,
        DstRule::Eu => {
            let start = utc_at_minute(y, 3, last_weekday_day(y, 3, 0), 60);
            let end = utc_at_minute(y, 10, last_weekday_day(y, 10, 0), 60);
            utc_secs >= start && utc_secs < end
        }
        DstRule::Us => {
            let start = utc_at_minute(
                y, 3, nth_weekday_day(y, 3, 0, 2), 120 - zone.std_min);
            let end = utc_at_minute(
                y, 11, nth_weekday_day(y, 11, 0, 1), 120 - zone.dst_min);
            utc_secs >= start && utc_secs < end
        }
        DstRule::Sydney => {
            let end = utc_at_minute(
                y, 4, nth_weekday_day(y, 4, 0, 1), 180 - zone.dst_min);
            let start = utc_at_minute(
                y, 10, nth_weekday_day(y, 10, 0, 1), 120 - zone.std_min);
            utc_secs < end || utc_secs >= start
        }
    };
    if is_dst { zone.dst_min } else { zone.std_min }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct ZonedTime {
    pub date: Date,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
    pub weekday: u8, /* 0 = Sunday */
    pub offset_min: i32,
}

pub fn zoned_time(utc_secs: i64, zone: &Zone) -> ZonedTime {
    let off = zone_offset_minutes_at(zone, utc_secs);
    let local = civil_from_unix(utc_secs + off as i64 * 60);
    let date = Date { year: local.year, month: local.month, day: local.day };
    ZonedTime {
        date,
        hour: local.hour,
        minute: local.minute,
        second: local.second,
        weekday: weekday_sun0(date),
        offset_min: off,
    }
}

/// Convert a wall-clock time in `zone` to a UTC instant.  Iterates the offset
/// because DST depends on the resulting UTC instant; around a spring-forward
/// gap the earlier offset wins and around a fall-back overlap the later one.
pub fn local_to_utc(
    year: i32, month: u8, day: u8, hour: u8, minute: u8, second: u8, zone: &Zone,
) -> i64 {
    let naive = days_from_civil(year, month, day) * 86400
        + hour as i64 * 3600 + minute as i64 * 60 + second as i64;
    let mut off = zone.std_min;
    let mut i = 0;
    while i < 4 {
        let utc = naive - off as i64 * 60;
        let next = zone_offset_minutes_at(zone, utc);
        if next == off {
            return utc;
        }
        off = next;
        i += 1;
    }
    naive - off as i64 * 60
}

/// Render an offset as `UTC+08:00` / `UTC-05:30` into `out` (needs 9 bytes).
pub fn format_offset(offset_min: i32, out: &mut [u8]) -> Option<usize> {
    if out.len() < 9 || offset_min < -14 * 60 || offset_min > 14 * 60 {
        return None;
    }
    let neg = offset_min < 0;
    let mag = if neg { -offset_min } else { offset_min } as u32;
    let hh = mag / 60;
    let mm = mag % 60;
    out[0] = b'U';
    out[1] = b'T';
    out[2] = b'C';
    out[3] = if neg { b'-' } else { b'+' };
    out[4] = b'0' + (hh / 10) as u8;
    out[5] = b'0' + (hh % 10) as u8;
    out[6] = b':';
    out[7] = b'0' + (mm / 10) as u8;
    out[8] = b'0' + (mm % 10) as u8;
    Some(9)
}

/* ------------------------------------------------------------------ */
/* Chinese lunar calendar                                             */
/* ------------------------------------------------------------------ */

pub const LUNAR_MIN_YEAR: i32 = 1900;
pub const LUNAR_MAX_YEAR: i32 = 2100;

/// Bit-packed lunar years 1900..=2100:
/// bits 15..4 = month lengths (1 = 30 days, bit 0x8000 is month 1,
/// bit 0x10 is month 12); bits 3..0 = leap month number (0 = none);
/// bit 16 = leap month has 30 days.
const LUNAR_INFO: [u32; 201] = [
    0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2,
    0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977,
    0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970,
    0x06566, 0x0d4a0, 0x0ea50, 0x06e95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950,
    0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557,
    0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0,
    0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0,
    0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6,
    0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570,
    0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x055c0, 0x0ab60, 0x096d5, 0x092e0,
    0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5,
    0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930,
    0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530,
    0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45,
    0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0,
    0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06b20, 0x1a6c4, 0x0aae0,
    0x0a2e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4,
    0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0,
    0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160,
    0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a2d0, 0x0d150, 0x0f252,
    0x0d520,
];

pub const LUNAR_MONTHS: [&str; 13] = [
    "", "正月", "二月", "三月", "四月", "五月", "六月", "七月",
    "八月", "九月", "十月", "冬月", "腊月",
];

pub const LUNAR_LEAP_MONTHS: [&str; 13] = [
    "", "闰正月", "闰二月", "闰三月", "闰四月", "闰五月", "闰六月",
    "闰七月", "闰八月", "闰九月", "闰十月", "闰冬月", "闰腊月",
];

pub const LUNAR_DAYS: [&str; 31] = [
    "", "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
    "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
    "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十",
];

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct LunarDate {
    pub year: i32,
    pub month: u8,
    pub day: u8,
    pub is_leap: bool,
}

fn lunar_info(year: i32) -> Option<u32> {
    if year < LUNAR_MIN_YEAR || year > LUNAR_MAX_YEAR {
        return None;
    }
    Some(LUNAR_INFO[(year - LUNAR_MIN_YEAR) as usize])
}

pub fn lunar_leap_month(year: i32) -> u8 {
    match lunar_info(year) {
        Some(info) => (info & 0xf) as u8,
        None => 0,
    }
}

pub fn lunar_leap_days(year: i32) -> u8 {
    match lunar_info(year) {
        Some(info) => if info & 0x10000 != 0 { 30 } else { 29 },
        None => 0,
    }
}

pub fn lunar_month_days(year: i32, month: u8) -> u8 {
    if !(1..=12).contains(&month) {
        return 0;
    }
    match lunar_info(year) {
        Some(info) => if info & (0x10000 >> month) != 0 { 30 } else { 29 },
        None => 0,
    }
}

pub fn lunar_year_days(year: i32) -> Option<u16> {
    let info = lunar_info(year)?;
    let mut sum: u16 = 348; /* 12 * 29 */
    let mut m = 1u8;
    while m <= 12 {
        if info & (0x10000 >> m) != 0 {
            sum += 1;
        }
        m += 1;
    }
    if info & 0xf != 0 {
        sum += if info & 0x10000 != 0 { 30 } else { 29 };
    }
    Some(sum)
}

pub fn lunar_month_name(month: u8, is_leap: bool) -> &'static str {
    if !(1..=12).contains(&month) {
        return "";
    }
    let idx = month as usize;
    if is_leap { LUNAR_LEAP_MONTHS[idx] } else { LUNAR_MONTHS[idx] }
}

pub fn lunar_day_name(day: u8) -> &'static str {
    LUNAR_DAYS.get(day as usize).copied().unwrap_or("")
}

fn lunar_base_days() -> i64 {
    days_from_civil(1900, 1, 31)
}

pub fn solar_to_lunar(date: Date) -> Option<LunarDate> {
    if !is_valid_date_struct(date) {
        return None;
    }
    let mut offset = days_from_civil(date.year, date.month, date.day) - lunar_base_days();
    if offset < 0 {
        return None;
    }
    let mut year = LUNAR_MIN_YEAR;
    while year <= LUNAR_MAX_YEAR {
        let yd = lunar_year_days(year)? as i64;
        if offset < yd {
            break;
        }
        offset -= yd;
        year += 1;
    }
    if year > LUNAR_MAX_YEAR {
        return None;
    }
    let leap = lunar_leap_month(year);
    let mut month = 1u8;
    while month <= 12 {
        let md = lunar_month_days(year, month) as i64;
        if offset < md {
            return Some(LunarDate { year, month, day: (offset + 1) as u8, is_leap: false });
        }
        offset -= md;
        if leap != 0 && month == leap {
            let ld = lunar_leap_days(year) as i64;
            if offset < ld {
                return Some(LunarDate { year, month, day: (offset + 1) as u8, is_leap: true });
            }
            offset -= ld;
        }
        month += 1;
    }
    None
}

pub fn lunar_to_solar(lunar: LunarDate) -> Option<Date> {
    if lunar.year < LUNAR_MIN_YEAR || lunar.year > LUNAR_MAX_YEAR {
        return None;
    }
    if !(1..=12).contains(&lunar.month) {
        return None;
    }
    let leap = lunar_leap_month(lunar.year);
    if lunar.is_leap && leap != lunar.month {
        return None;
    }
    let max_day = if lunar.is_leap {
        lunar_leap_days(lunar.year)
    } else {
        lunar_month_days(lunar.year, lunar.month)
    };
    if lunar.day < 1 || lunar.day > max_day {
        return None;
    }
    let mut offset: i64 = 0;
    let mut y = LUNAR_MIN_YEAR;
    while y < lunar.year {
        offset += lunar_year_days(y)? as i64;
        y += 1;
    }
    let mut m = 1u8;
    while m < lunar.month {
        offset += lunar_month_days(lunar.year, m) as i64;
        if leap == m {
            offset += lunar_leap_days(lunar.year) as i64;
        }
        m += 1;
    }
    if lunar.is_leap {
        offset += lunar_month_days(lunar.year, lunar.month) as i64;
    }
    offset += lunar.day as i64 - 1;
    Some(civil_from_days(lunar_base_days() + offset))
}

pub const HEAVENLY_STEMS: [&str; 10] = ["甲", "乙", "丙", "丁", "戊", "己", "庚", "辛", "壬", "癸"];
pub const EARTHLY_BRANCHES: [&str; 12] = ["子", "丑", "寅", "卯", "辰", "巳", "午", "未", "申", "酉", "戌", "亥"];
pub const ZODIAC: [&str; 12] = ["鼠", "牛", "虎", "兔", "龙", "蛇", "马", "羊", "猴", "鸡", "狗", "猪"];

/// Heavenly stem and earthly branch of a lunar year (e.g. 2024 -> 甲, 辰).
pub fn ganzhi_year(lunar_year: i32) -> (&'static str, &'static str) {
    let idx = (lunar_year as i64 - 4).rem_euclid(60) as usize;
    (HEAVENLY_STEMS[idx % 10], EARTHLY_BRANCHES[idx % 12])
}

pub fn zodiac(lunar_year: i32) -> &'static str {
    let idx = (lunar_year as i64 - 4).rem_euclid(12) as usize;
    ZODIAC[idx]
}

/* ------------------------------------------------------------------ */
/* Holidays                                                           */
/* ------------------------------------------------------------------ */

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum HolidayKind {
    /// Statutory festival (legal holiday day).
    Statutory,
    /// Traditional/cultural observance shown as a calendar marker.
    Traditional,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct HolidayTag {
    pub name: &'static str,
    pub kind: HolidayKind,
}

#[derive(Clone, Copy)]
pub struct HolidayList {
    items: [Option<HolidayTag>; 4],
    len: usize,
}

impl HolidayList {
    pub fn new() -> HolidayList {
        HolidayList { items: [None; 4], len: 0 }
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    pub fn get(&self, index: usize) -> Option<HolidayTag> {
        if index < self.len { self.items[index] } else { None }
    }

    fn push(&mut self, name: &'static str, kind: HolidayKind) {
        if self.len < self.items.len() {
            self.items[self.len] = Some(HolidayTag { name, kind });
            self.len += 1;
        }
    }
}

/// Gregorian day of the Qingming solar term in April (1900..=2100).
pub fn qingming_day(year: i32) -> Option<u8> {
    if !(1900..=2100).contains(&year) {
        return None;
    }
    let yy = year % 100;
    let base: i32 = if year >= 2000 { 48100 } else { 55900 };
    let day = (yy * 2422 + base) / 10000 - yy / 4;
    if (1..=30).contains(&day) { Some(day as u8) } else { None }
}

pub fn holidays_for(date: Date) -> HolidayList {
    let mut list = HolidayList::new();
    if !is_valid_date_struct(date) {
        return list;
    }
    /* Fixed solar holidays. */
    match (date.month, date.day) {
        (1, 1) => list.push("元旦", HolidayKind::Statutory),
        (5, 1) => list.push("劳动节", HolidayKind::Statutory),
        (10, 1) => list.push("国庆节", HolidayKind::Statutory),
        _ => {}
    }
    if date.month == 4 && qingming_day(date.year) == Some(date.day) {
        list.push("清明节", HolidayKind::Statutory);
    }
    /* Lunar festivals. */
    if let Some(l) = solar_to_lunar(date) {
        if !l.is_leap {
            match (l.month, l.day) {
                (1, 1) => list.push("春节", HolidayKind::Statutory),
                (1, 15) => list.push("元宵节", HolidayKind::Traditional),
                (5, 5) => list.push("端午节", HolidayKind::Statutory),
                (7, 7) => list.push("七夕节", HolidayKind::Traditional),
                (8, 15) => list.push("中秋节", HolidayKind::Statutory),
                (9, 9) => list.push("重阳节", HolidayKind::Traditional),
                (12, 8) => list.push("腊八节", HolidayKind::Traditional),
                _ => {}
            }
        }
        if !l.is_leap && l.month == 12
            && l.day == lunar_month_days(l.year, 12)
        {
            list.push("除夕", HolidayKind::Statutory);
        }
    }
    list
}

pub fn is_holiday(date: Date) -> bool {
    !holidays_for(date).is_empty()
}

/* ------------------------------------------------------------------ */
/* Schedule reminders                                                 */
/* ------------------------------------------------------------------ */

pub const MAX_EVENTS: usize = 32;
pub const MAX_ALARMS: usize = 16;
pub const TITLE_MAX: usize = 48;
pub const LABEL_MAX: usize = 24;
pub const REMINDER_GRACE_SECS: i64 = 900;
pub const SNOOZE_SECS: i64 = 300;
pub const SNOOZE_GRACE_SECS: i64 = 120;
pub const REMIND_PRESETS: [u16; 8] = [0, 5, 10, 15, 30, 60, 120, 1440];

#[derive(Clone, Copy)]
pub struct Event {
    pub due_utc: i64,
    pub remind_before: u16, /* minutes before due */
    title: [u8; TITLE_MAX],
    title_len: u8,
    pub done: bool,
    pub reminded: bool,
    /// Runtime snooze deadline; zero when not snoozed (not persisted).
    pub snooze_until: i64,
}

impl Default for Event {
    fn default() -> Event {
        Event {
            due_utc: 0,
            remind_before: 0,
            title: [0u8; TITLE_MAX],
            title_len: 0,
            done: false,
            reminded: false,
            snooze_until: 0,
        }
    }
}

impl Event {
    pub fn new(due_utc: i64, remind_before: u16) -> Event {
        Event {
            due_utc,
            remind_before: if remind_before <= 1440 { remind_before } else { 1440 },
            ..Event::default()
        }
    }

    pub fn set_title(&mut self, text: &str) {
        self.title = [0u8; TITLE_MAX];
        let mut n = 0usize;
        for ch in text.chars() {
            if ch.is_control() {
                continue;
            }
            let mut enc = [0u8; 4];
            let bytes = ch.encode_utf8(&mut enc).as_bytes();
            if n + bytes.len() > TITLE_MAX {
                break;
            }
            self.title[n..n + bytes.len()].copy_from_slice(bytes);
            n += bytes.len();
        }
        self.title_len = n as u8;
    }

    pub fn title(&self) -> &str {
        let n = (self.title_len as usize).min(TITLE_MAX);
        core::str::from_utf8(&self.title[..n]).unwrap_or("")
    }

    pub fn title_bytes(&self) -> &[u8] {
        let n = (self.title_len as usize).min(TITLE_MAX);
        &self.title[..n]
    }

    pub fn remind_at(&self) -> i64 {
        self.due_utc - self.remind_before as i64 * 60
    }

    pub fn is_reminder_due(&self, now_utc: i64) -> bool {
        if self.done || self.reminded {
            return false;
        }
        if self.snooze_until > 0 {
            return now_utc >= self.snooze_until
                && now_utc <= self.snooze_until + SNOOZE_GRACE_SECS;
        }
        let at = self.remind_at();
        now_utc >= at && now_utc <= at + REMINDER_GRACE_SECS
    }

    pub fn snooze(&mut self, now_utc: i64) {
        self.snooze_until = now_utc + SNOOZE_SECS;
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum AlarmMatch {
    No,
    Yes,
    Snoozed,
}

#[derive(Clone, Copy)]
pub struct Alarm {
    pub hour: u8,
    pub minute: u8,
    /// Day-of-week bitmask, bit 0 = Monday .. bit 6 = Sunday.  Zero means
    /// a one-shot alarm (next occurrence only).
    pub weekdays: u8,
    pub enabled: bool,
    label: [u8; LABEL_MAX],
    label_len: u8,
}

impl Default for Alarm {
    fn default() -> Alarm {
        Alarm {
            hour: 7,
            minute: 0,
            weekdays: 0x7f,
            enabled: true,
            label: [0u8; LABEL_MAX],
            label_len: 0,
        }
    }
}

impl Alarm {
    pub fn new(hour: u8, minute: u8) -> Alarm {
        Alarm {
            hour: hour.min(23),
            minute: minute.min(59),
            ..Alarm::default()
        }
    }

    pub fn set_label(&mut self, text: &str) {
        self.label = [0u8; LABEL_MAX];
        let mut n = 0usize;
        for ch in text.chars() {
            if ch.is_control() {
                continue;
            }
            let mut enc = [0u8; 4];
            let bytes = ch.encode_utf8(&mut enc).as_bytes();
            if n + bytes.len() > LABEL_MAX {
                break;
            }
            self.label[n..n + bytes.len()].copy_from_slice(bytes);
            n += bytes.len();
        }
        self.label_len = n as u8;
    }

    pub fn label(&self) -> &str {
        let n = (self.label_len as usize).min(LABEL_MAX);
        core::str::from_utf8(&self.label[..n]).unwrap_or("")
    }

    pub fn label_bytes(&self) -> &[u8] {
        let n = (self.label_len as usize).min(LABEL_MAX);
        &self.label[..n]
    }

    pub fn matches(&self, date: Date, hour: u8, minute: u8) -> bool {
        if !self.enabled || self.hour != hour || self.minute != minute {
            return false;
        }
        if self.weekdays == 0 {
            return true;
        }
        let bit = 1u8 << weekday_mon0(date);
        self.weekdays & bit != 0
    }

    /// Next wall-clock occurrence strictly after the current minute.
    pub fn next_trigger(&self, now_utc: i64, zone: &Zone) -> Option<(Date, u8, u8)> {
        if !self.enabled {
            return None;
        }
        let z = zoned_time(now_utc, zone);
        let now_min = z.hour as i32 * 60 + z.minute as i32;
        let alarm_min = self.hour as i32 * 60 + self.minute as i32;
        let mut d = 0i64;
        while d <= 8 {
            let date = add_days(z.date, d);
            if self.weekdays != 0 && self.weekdays & (1u8 << weekday_mon0(date)) == 0 {
                d += 1;
                continue;
            }
            if d == 0 && alarm_min <= now_min {
                d += 1;
                continue;
            }
            return Some((date, self.hour, self.minute));
        }
        None
    }
}

pub fn alarm_repeat_name(mask: u8) -> &'static str {
    match mask & 0x7f {
        0x7f => "每天",
        0x1f => "工作日",
        0x60 => "周末",
        0 => "仅一次",
        _ => "自定义",
    }
}

pub const ALARM_REPEAT_PRESETS: [u8; 4] = [0x7f, 0x1f, 0x60, 0];

pub fn cycle_repeat_mask(mask: u8, dir: i32) -> u8 {
    let cur = match mask & 0x7f {
        0x7f => 0,
        0x1f => 1,
        0x60 => 2,
        0 => 3,
        _ => 0,
    };
    let next = (cur as i32 + dir).rem_euclid(ALARM_REPEAT_PRESETS.len() as i32) as usize;
    ALARM_REPEAT_PRESETS[next]
}

pub fn cycle_remind_preset(minutes: u16, dir: i32) -> u16 {
    let mut idx = 0usize;
    let mut best = i32::MAX;
    let mut i = 0;
    while i < REMIND_PRESETS.len() {
        let diff = (REMIND_PRESETS[i] as i32 - minutes as i32).abs();
        if diff < best {
            best = diff;
            idx = i;
        }
        i += 1;
    }
    let next = (idx as i32 + dir).rem_euclid(REMIND_PRESETS.len() as i32) as usize;
    REMIND_PRESETS[next]
}

pub fn event_due_index(events: &[Event], now_utc: i64) -> Option<usize> {
    let mut i = 0;
    while i < events.len().min(MAX_EVENTS) {
        if events[i].is_reminder_due(now_utc) {
            return Some(i);
        }
        i += 1;
    }
    None
}

/// Pick the first alarm that should ring at `now_utc`, ignoring minutes that
/// already rang (`last_keys[i]` holds the Unix minute stamp of the last ring)
/// and respecting per-alarm snooze deadlines.
pub fn alarm_due_index(
    alarms: &[Alarm], now_utc: i64, zone: &Zone, last_keys: &[i64], snooze_until: &[i64],
) -> Option<usize> {
    let z = zoned_time(now_utc, zone);
    let key = now_utc.div_euclid(60);
    let mut i = 0;
    while i < alarms.len().min(MAX_ALARMS) {
        let snooze = if i < snooze_until.len() { snooze_until[i] } else { 0 };
        if snooze > 0 {
            if now_utc >= snooze && now_utc <= snooze + SNOOZE_GRACE_SECS {
                let previous = if i < last_keys.len() { last_keys[i] } else { 0 };
                if previous != key {
                    return Some(i);
                }
            }
            i += 1;
            continue;
        }
        if alarms[i].matches(z.date, z.hour, z.minute) {
            let previous = if i < last_keys.len() { last_keys[i] } else { 0 };
            if previous != key {
                return Some(i);
            }
        }
        i += 1;
    }
    None
}

/* ------------------------------------------------------------------ */
/* Persistence (TSV v1)                                               */
/* ------------------------------------------------------------------ */

fn push_bytes(out: &mut [u8], n: &mut usize, bytes: &[u8]) -> bool {
    if *n + bytes.len() > out.len() {
        return false;
    }
    out[*n..*n + bytes.len()].copy_from_slice(bytes);
    *n += bytes.len();
    true
}

fn push_i64(out: &mut [u8], n: &mut usize, value: i64) -> bool {
    let mut b = [0u8; 24];
    let mut p = b.len();
    let neg = value < 0;
    let mut mag = if neg { -(value as i128) } else { value as i128 } as u128;
    if mag == 0 {
        p -= 1;
        b[p] = b'0';
    }
    while mag > 0 {
        p -= 1;
        b[p] = b'0' + (mag % 10) as u8;
        mag /= 10;
    }
    if neg {
        p -= 1;
        b[p] = b'-';
    }
    push_bytes(out, n, &b[p..])
}

fn push_u32(out: &mut [u8], n: &mut usize, value: u32) -> bool {
    let mut b = [0u8; 12];
    let mut p = b.len();
    let mut v = value;
    if v == 0 {
        p -= 1;
        b[p] = b'0';
    }
    while v > 0 {
        p -= 1;
        b[p] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    push_bytes(out, n, &b[p..])
}

fn push_u16(out: &mut [u8], n: &mut usize, value: u16) -> bool {
    push_u32(out, n, value as u32)
}

pub fn encode_events(events: &[Event], out: &mut [u8]) -> Option<usize> {
    let mut n = 0usize;
    if !push_bytes(out, &mut n, b"#NCEV1\n") {
        return None;
    }
    let count = events.len().min(MAX_EVENTS);
    let mut i = 0;
    while i < count {
        let ev = &events[i];
        let flags = (if ev.done { 1u32 } else { 0 })
            | (if ev.reminded { 2u32 } else { 0 });
        if !push_bytes(out, &mut n, b"E1\t")
            || !push_i64(out, &mut n, ev.due_utc)
            || !push_bytes(out, &mut n, b"\t")
            || !push_u16(out, &mut n, ev.remind_before)
            || !push_bytes(out, &mut n, b"\t")
            || !push_u32(out, &mut n, flags)
            || !push_bytes(out, &mut n, b"\t")
            || !push_bytes(out, &mut n, ev.title_bytes())
            || !push_bytes(out, &mut n, b"\n")
        {
            return None;
        }
        i += 1;
    }
    Some(n)
}

fn parse_i64_field(s: &str) -> Option<i64> {
    if s.is_empty() {
        return None;
    }
    let bytes = s.as_bytes();
    let neg = bytes[0] == b'-';
    let start = if neg { 1 } else { 0 };
    if start == bytes.len() || bytes.len() - start > 19 {
        return None;
    }
    let mut v: i128 = 0;
    let mut i = start;
    while i < bytes.len() {
        let c = bytes[i];
        if !c.is_ascii_digit() {
            return None;
        }
        v = v * 10 + (c - b'0') as i128;
        if v > i64::MAX as i128 + 1 {
            return None;
        }
        i += 1;
    }
    if neg {
        if v == i64::MAX as i128 + 1 { Some(i64::MIN) } else { Some(-v as i64) }
    } else if v <= i64::MAX as i128 {
        Some(v as i64)
    } else {
        None
    }
}

fn parse_u32_field(s: &str, max: u32) -> Option<u32> {
    if s.is_empty() || s.len() > 10 {
        return None;
    }
    let mut v: u32 = 0;
    for c in s.bytes() {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u32)?;
        if v > max {
            return None;
        }
    }
    Some(v)
}

pub fn decode_events(buf: &[u8], out: &mut [Event]) -> usize {
    let text = match core::str::from_utf8(buf) {
        Ok(t) => t,
        Err(_) => return 0,
    };
    let mut count = 0usize;
    let cap = out.len().min(MAX_EVENTS);
    for raw_line in text.split('\n') {
        let line = raw_line.strip_suffix('\r').unwrap_or(raw_line);
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if count >= cap {
            break;
        }
        let mut parts = line.split('\t');
        if parts.next() != Some("E1") {
            continue;
        }
        let due = match parts.next().and_then(parse_i64_field) {
            Some(v) => v,
            None => continue,
        };
        let remind = match parts.next().and_then(|s| parse_u32_field(s, 1440)) {
            Some(v) => v as u16,
            None => continue,
        };
        let flags = match parts.next().and_then(|s| parse_u32_field(s, 3)) {
            Some(v) => v as u8,
            None => continue,
        };
        let title = match parts.next() {
            Some(t) => t,
            None => continue,
        };
        if parts.next().is_some() {
            continue;
        }
        let mut ev = Event::new(due, remind);
        ev.set_title(title);
        ev.done = flags & 1 != 0;
        ev.reminded = flags & 2 != 0;
        ev.snooze_until = 0;
        out[count] = ev;
        count += 1;
    }
    count
}

pub fn encode_alarms(alarms: &[Alarm], out: &mut [u8]) -> Option<usize> {
    let mut n = 0usize;
    if !push_bytes(out, &mut n, b"#NCAL1\n") {
        return None;
    }
    let count = alarms.len().min(MAX_ALARMS);
    let mut i = 0;
    while i < count {
        let a = &alarms[i];
        let flags = if a.enabled { 1u32 } else { 0 };
        if !push_bytes(out, &mut n, b"A1\t")
            || !push_u32(out, &mut n, a.hour as u32)
            || !push_bytes(out, &mut n, b"\t")
            || !push_u32(out, &mut n, a.minute as u32)
            || !push_bytes(out, &mut n, b"\t")
            || !push_u32(out, &mut n, (a.weekdays & 0x7f) as u32)
            || !push_bytes(out, &mut n, b"\t")
            || !push_u32(out, &mut n, flags)
            || !push_bytes(out, &mut n, b"\t")
            || !push_bytes(out, &mut n, a.label_bytes())
            || !push_bytes(out, &mut n, b"\n")
        {
            return None;
        }
        i += 1;
    }
    Some(n)
}

pub fn decode_alarms(buf: &[u8], out: &mut [Alarm]) -> usize {
    let text = match core::str::from_utf8(buf) {
        Ok(t) => t,
        Err(_) => return 0,
    };
    let mut count = 0usize;
    let cap = out.len().min(MAX_ALARMS);
    for raw_line in text.split('\n') {
        let line = raw_line.strip_suffix('\r').unwrap_or(raw_line);
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if count >= cap {
            break;
        }
        let mut parts = line.split('\t');
        if parts.next() != Some("A1") {
            continue;
        }
        let hour = match parts.next().and_then(|s| parse_u32_field(s, 23)) {
            Some(v) => v as u8,
            None => continue,
        };
        let minute = match parts.next().and_then(|s| parse_u32_field(s, 59)) {
            Some(v) => v as u8,
            None => continue,
        };
        let weekdays = match parts.next().and_then(|s| parse_u32_field(s, 0x7f)) {
            Some(v) => v as u8,
            None => continue,
        };
        let flags = match parts.next().and_then(|s| parse_u32_field(s, 1)) {
            Some(v) => v as u8,
            None => continue,
        };
        let label = match parts.next() {
            Some(l) => l,
            None => continue,
        };
        if parts.next().is_some() {
            continue;
        }
        let mut a = Alarm::new(hour, minute);
        a.weekdays = weekdays;
        a.enabled = flags & 1 != 0;
        a.set_label(label);
        out[count] = a;
        count += 1;
    }
    count
}

/* Small formatting helpers used by the application.  They return a &str
 * pointing into a caller-owned buffer so no heap is required. */
pub fn fmt_two(value: u8, out: &mut [u8]) -> &str {
    if out.len() < 2 {
        return "";
    }
    out[0] = b'0' + (value / 10) % 10;
    out[1] = b'0' + value % 10;
    core::str::from_utf8(&out[..2]).unwrap_or("00")
}

pub fn fmt_date_iso(date: Date, out: &mut [u8]) -> &str {
    struct W<'a> { b: &'a mut [u8], n: usize }
    impl<'a> FmtWrite for W<'a> {
        fn write_str(&mut self, s: &str) -> core::fmt::Result {
            let bytes = s.as_bytes();
            if self.n + bytes.len() > self.b.len() {
                return Err(core::fmt::Error);
            }
            self.b[self.n..self.n + bytes.len()].copy_from_slice(bytes);
            self.n += bytes.len();
            Ok(())
        }
    }
    let mut w = W { b: out, n: 0 };
    let _ = write!(&mut w, "{:04}-{:02}-{:02}", date.year, date.month, date.day);
    core::str::from_utf8(&w.b[..w.n]).unwrap_or("")
}
