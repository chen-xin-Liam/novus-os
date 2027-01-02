//! Host self-test for apps/src/calendar_core.rs (compiled directly by rustc).
//! Covers civil date math, IANA-style zone offsets/DST, lunar conversion and
//! round-trips, holiday markers, schedule reminder windows, alarm matching,
//! next-trigger selection and TSV v1 persistence.

#[path = "../apps/src/calendar_core.rs"]
mod calendar_core;

use calendar_core::*;
use std::process::exit;

static mut CHECKS: u32 = 0;
static mut FAILURES: u32 = 0;

fn check(cond: bool, what: &str) {
    unsafe {
        CHECKS += 1;
        if !cond {
            FAILURES += 1;
            println!("FAIL: {}", what);
        }
    }
}

fn d(y: i32, m: u8, day: u8) -> Date {
    Date { year: y, month: m, day }
}

fn l(y: i32, m: u8, day: u8, leap: bool) -> LunarDate {
    LunarDate { year: y, month: m, day, is_leap: leap }
}

fn utc(y: i32, m: u8, day: u8, h: u8, mi: u8, s: u8) -> i64 {
    unix_from_civil(CivilTime { year: y, month: m, day, hour: h, minute: mi, second: s })
}

fn has_holiday(date: Date, name: &str, kind: HolidayKind) -> bool {
    let list = holidays_for(date);
    let mut i = 0;
    while i < list.len() {
        if let Some(tag) = list.get(i) {
            if tag.name == name && tag.kind == kind {
                return true;
            }
        }
        i += 1;
    }
    false
}

fn main() {
    /* ---- civil date math ---- */
    check(days_in_month(2024, 2) == 29, "leap Feb 2024 has 29 days");
    check(days_in_month(2023, 2) == 28, "non-leap Feb 2023 has 28 days");
    check(days_in_month(1900, 2) == 28, "1900 is not a leap year");
    check(days_in_month(2000, 2) == 29, "2000 is a leap year");
    check(days_in_month(2024, 4) == 30, "April has 30 days");
    check(days_in_month(2024, 7) == 31, "July has 31 days");
    check(days_in_month(2024, 13) == 0, "month 13 has no days");
    check(is_valid_date(2024, 2, 29), "2024-02-29 valid");
    check(!is_valid_date(2023, 2, 29), "2023-02-29 invalid");
    check(!is_valid_date(2024, 4, 31), "2024-04-31 invalid");
    check(!is_valid_date(2024, 0, 1), "month 0 invalid");

    check(days_from_civil(1970, 1, 1) == 0, "Unix epoch is day 0");
    check(days_from_civil(1970, 1, 2) == 1, "1970-01-02 is day 1");
    check(days_from_civil(1969, 12, 31) == -1, "1969-12-31 is day -1");
    check(days_from_civil(2000, 1, 1) == 10957, "2000-01-01 offset");
    check(days_from_civil(2024, 2, 29) == 19782, "2024-02-29 offset");
    check(civil_from_days(0) == d(1970, 1, 1), "civil_from_days epoch");
    check(civil_from_days(19782) == d(2024, 2, 29), "civil_from_days leap");
    check(civil_from_days(-1) == d(1969, 12, 31), "civil_from_days negative");
    for &(y, m, dd) in &[(1900, 1, 1), (1999, 12, 31), (2000, 2, 29),
                         (2026, 12, 31), (2027, 1, 2), (2100, 3, 1)] {
        let x = civil_from_days(days_from_civil(y, m, dd));
        check(x == d(y, m, dd), "civil round-trip");
    }
    check(weekday_sun0(d(1970, 1, 1)) == 4, "1970-01-01 Thursday");
    check(weekday_sun0(d(2024, 1, 1)) == 1, "2024-01-01 Monday");
    check(weekday_mon0(d(2024, 1, 1)) == 0, "2024-01-01 Mon0=0");
    check(weekday_mon0(d(2024, 1, 7)) == 6, "2024-01-07 Sunday Mon0=6");
    check(add_days(d(2024, 2, 28), 1) == d(2024, 2, 29), "add day into leap day");
    check(add_days(d(2024, 2, 29), 1) == d(2024, 3, 1), "add day out of leap day");
    check(add_days(d(2024, 12, 31), 1) == d(2025, 1, 1), "add day across year");
    check(add_days(d(2024, 3, 1), -1) == d(2024, 2, 29), "subtract day across month");
    check(days_between(d(2024, 1, 1), d(2024, 12, 31)) == 365, "2024 has 365 day gap");
    check(shift_month(2024, 1, 31, 1) == (2024, 2, 29), "Jan 31 -> Feb 29 clamp");
    check(shift_month(2024, 12, 15, 1) == (2025, 1, 15), "shift across year");
    check(shift_month(2024, 1, 15, -1) == (2023, 12, 15), "shift back across year");

    let t = unix_from_civil(CivilTime { year: 2024, month: 2, day: 29, hour: 23, minute: 59, second: 59 });
    check(t == days_from_civil(2024, 2, 29) * 86400 + 86399, "unix_from_civil fields");
    check(civil_from_unix(t).year == 2024 && civil_from_unix(t).month == 2
          && civil_from_unix(t).day == 29 && civil_from_unix(t).hour == 23
          && civil_from_unix(t).minute == 59 && civil_from_unix(t).second == 59,
          "civil_from_unix round-trip");
    let neg = civil_from_unix(-1);
    check(neg.year == 1969 && neg.month == 12 && neg.day == 31
          && neg.hour == 23 && neg.minute == 59 && neg.second == 59,
          "civil_from_unix handles -1");
    check(civil_from_unix(0).year == 1970 && civil_from_unix(0).hour == 0, "civil_from_unix epoch");

    /* ---- time zones and DST ---- */
    check(ZONE_COUNT == ZONES.len(), "zone array length matches");
    check(find_zone_by_std_hours(8) == 1, "UTC+8 maps to Shanghai index");
    check(find_zone_by_std_hours(9) == 2, "UTC+9 maps to Tokyo");
    check(find_zone_by_std_hours(-5) == 8, "UTC-5 maps to New York");
    check(find_zone_by_std_hours(0) == 0, "UTC+0 maps to UTC");
    check(find_zone_by_std_hours(99) == 0, "unknown offset falls back to UTC");

    let sh = zone_at(1);
    let ny = zone_at(8);
    let la = zone_at(9);
    let london = zone_at(6);
    let paris = zone_at(7);
    let sydney = zone_at(10);
    let kolkata = zone_at(4);

    let z0 = zoned_time(utc(2024, 12, 31, 20, 0, 0), sh);
    check(z0.date == d(2025, 1, 1) && z0.hour == 4 && z0.minute == 0 && z0.second == 0,
          "UTC 20:00 -> Beijing next day 04:00");
    check(z0.offset_min == 480 && z0.weekday == 3, "Beijing offset and Wednesday");
    let zl = zoned_time(utc(2024, 12, 31, 20, 0, 0), la);
    check(zl.date == d(2024, 12, 31) && zl.hour == 12 && zl.offset_min == -480,
          "UTC 20:00 -> Los Angeles 12:00 PST");
    let zutc = zoned_time(utc(2024, 6, 1, 0, 0, 0), zone_at(0));
    check(zutc.hour == 0 && zutc.offset_min == 0 && zutc.date == d(2024, 6, 1), "UTC identity");

    check(zone_offset_minutes_at(ny, utc(2024, 1, 15, 12, 0, 0)) == -300, "NY winter EST -300");
    check(zone_offset_minutes_at(ny, utc(2024, 7, 1, 12, 0, 0)) == -240, "NY summer EDT -240");
    check(zone_offset_minutes_at(ny, utc(2024, 3, 10, 6, 59, 59)) == -300, "NY before spring DST");
    check(zone_offset_minutes_at(ny, utc(2024, 3, 10, 7, 0, 0)) == -240, "NY at spring DST start");
    check(zone_offset_minutes_at(ny, utc(2024, 11, 3, 5, 59, 59)) == -240, "NY before fall DST end");
    check(zone_offset_minutes_at(ny, utc(2024, 11, 3, 6, 0, 0)) == -300, "NY at fall DST end");
    check(zone_offset_minutes_at(la, utc(2024, 7, 1, 12, 0, 0)) == -420, "LA summer PDT -420");
    check(zone_offset_minutes_at(la, utc(2024, 1, 15, 12, 0, 0)) == -480, "LA winter PST -480");

    check(zone_offset_minutes_at(london, utc(2024, 3, 31, 0, 59, 59)) == 0, "London before BST");
    check(zone_offset_minutes_at(london, utc(2024, 3, 31, 1, 0, 0)) == 60, "London BST starts 01:00Z");
    check(zone_offset_minutes_at(london, utc(2024, 10, 27, 0, 59, 59)) == 60, "London before GMT");
    check(zone_offset_minutes_at(london, utc(2024, 10, 27, 1, 0, 0)) == 0, "London GMT resumes");
    check(zone_offset_minutes_at(paris, utc(2024, 7, 1, 12, 0, 0)) == 120, "Paris summer +120");
    check(zone_offset_minutes_at(paris, utc(2024, 1, 15, 12, 0, 0)) == 60, "Paris winter +60");

    check(zone_offset_minutes_at(sydney, utc(2024, 1, 15, 0, 0, 0)) == 660, "Sydney January DST +660");
    check(zone_offset_minutes_at(sydney, utc(2024, 7, 1, 0, 0, 0)) == 600, "Sydney July standard +600");
    check(zone_offset_minutes_at(sydney, utc(2024, 4, 6, 15, 59, 59)) == 660, "Sydney before fall DST end");
    check(zone_offset_minutes_at(sydney, utc(2024, 4, 6, 16, 0, 0)) == 600, "Sydney at fall DST end");
    check(zone_offset_minutes_at(sydney, utc(2024, 10, 5, 15, 59, 59)) == 600, "Sydney before spring DST");
    check(zone_offset_minutes_at(sydney, utc(2024, 10, 5, 16, 0, 0)) == 660, "Sydney at spring DST start");
    check(zone_offset_minutes_at(kolkata, utc(2024, 1, 1, 0, 0, 0)) == 330, "Kolkata +330");

    check(local_to_utc(2024, 7, 1, 12, 0, 0, ny) == utc(2024, 7, 1, 16, 0, 0), "NY noon EDT -> 16:00Z");
    check(local_to_utc(2024, 1, 15, 12, 0, 0, ny) == utc(2024, 1, 15, 17, 0, 0), "NY noon EST -> 17:00Z");
    check(local_to_utc(2024, 1, 15, 12, 0, 0, sydney) == utc(2024, 1, 15, 1, 0, 0), "Sydney noon DST -> 01:00Z");
    check(local_to_utc(2024, 2, 10, 0, 0, 0, sh) == utc(2024, 2, 9, 16, 0, 0), "Beijing midnight -> prev day 16:00Z");
    let ny_round = local_to_utc(2024, 7, 1, 12, 34, 56, ny);
    check(zoned_time(ny_round, ny).hour == 12 && zoned_time(ny_round, ny).minute == 34
          && zoned_time(ny_round, ny).second == 56, "local_to_utc DST round-trip");
    let sh_round = local_to_utc(2027, 1, 2, 8, 30, 0, sh);
    check(zoned_time(sh_round, sh).date == d(2027, 1, 2) && zoned_time(sh_round, sh).hour == 8,
          "local_to_utc Beijing round-trip");

    let mut offbuf = [0u8; 9];
    check(format_offset(480, &mut offbuf) == Some(9)
          && core::str::from_utf8(&offbuf).unwrap() == "UTC+08:00", "offset +08:00");
    check(format_offset(-300, &mut offbuf) == Some(9)
          && core::str::from_utf8(&offbuf).unwrap() == "UTC-05:00", "offset -05:00");
    check(format_offset(330, &mut offbuf) == Some(9)
          && core::str::from_utf8(&offbuf).unwrap() == "UTC+05:30", "offset +05:30");
    check(format_offset(-210, &mut offbuf) == Some(9)
          && core::str::from_utf8(&offbuf).unwrap() == "UTC-03:30", "offset -03:30");
    let mut tiny = [0u8; 8];
    check(format_offset(0, &mut tiny) == None, "short offset buffer refused");
    check(format_offset(15 * 60, &mut offbuf) == None, "offset beyond +14h refused");
    check(format_offset(-15 * 60, &mut offbuf) == None, "offset beyond -14h refused");

    /* ---- lunar calendar ---- */
    check(solar_to_lunar(d(2024, 2, 10)) == Some(l(2024, 1, 1, false)), "2024 CNY = 1/1");
    check(solar_to_lunar(d(2025, 1, 29)) == Some(l(2025, 1, 1, false)), "2025 CNY = 1/1");
    check(solar_to_lunar(d(2026, 2, 17)) == Some(l(2026, 1, 1, false)), "2026 CNY = 1/1");
    check(solar_to_lunar(d(2027, 2, 6)) == Some(l(2027, 1, 1, false)), "2027 CNY = 1/1");
    check(solar_to_lunar(d(2000, 2, 5)) == Some(l(2000, 1, 1, false)), "2000 CNY = 1/1");
    check(solar_to_lunar(d(2033, 1, 31)) == Some(l(2033, 1, 1, false)), "2033 CNY = 1/1");
    check(solar_to_lunar(d(2027, 1, 2)) == Some(l(2026, 11, 25, false)), "2027-01-02 = 2026 冬月廿五");
    check(solar_to_lunar(d(2027, 2, 5)) == Some(l(2026, 12, 29, false)), "2027-02-05 = 2026 腊月廿九");
    check(solar_to_lunar(d(2023, 3, 22)) == Some(l(2023, 2, 1, true)), "2023-03-22 = 闰二月初一");
    check(solar_to_lunar(d(2023, 4, 19)) == Some(l(2023, 2, 29, true)), "2023-04-19 = 闰二月廿九");
    check(solar_to_lunar(d(2020, 5, 23)) == Some(l(2020, 4, 1, true)), "2020-05-23 = 闰四月初一");
    check(solar_to_lunar(d(1900, 1, 31)) == Some(l(1900, 1, 1, false)), "1900-01-31 lunar epoch");
    check(solar_to_lunar(d(1900, 1, 30)).is_none(), "before lunar epoch returns None");
    check(solar_to_lunar(d(2024, 2, 30)).is_none(), "invalid solar date returns None");
    check(solar_to_lunar(d(2120, 1, 1)).is_none(), "beyond lunar table returns None");

    check(lunar_leap_month(2023) == 2 && lunar_leap_days(2023) == 29, "2023 leap month 2 with 29 days");
    check(lunar_leap_month(2020) == 4, "2020 leap month 4");
    check(lunar_leap_month(2024) == 0, "2024 has no leap month");
    check(lunar_month_days(2024, 1) == 29, "2024 month 1 has 29 days");
    check(lunar_year_days(2024) == Some(354), "2024 lunar year 354 days");
    check(lunar_year_days(2023) == Some(384), "2023 lunar year 384 days");
    check(lunar_year_days(1899).is_none(), "lunar year before table rejected");

    check(lunar_to_solar(l(2024, 1, 1, false)) == Some(d(2024, 2, 10)), "lunar 2024 1/1 -> solar");
    check(lunar_to_solar(l(2027, 1, 1, false)) == Some(d(2027, 2, 6)), "lunar 2027 1/1 -> solar");
    check(lunar_to_solar(l(2023, 2, 1, true)) == Some(d(2023, 3, 22)), "lunar leap 2/1 -> solar");
    check(lunar_to_solar(l(2023, 2, 1, false)) == Some(d(2023, 2, 20)), "lunar regular 2/1 -> solar");
    check(lunar_to_solar(l(2024, 1, 30, false)).is_none(), "day past month length rejected");
    check(lunar_to_solar(l(2024, 2, 1, true)).is_none(), "non-leap month marked leap rejected");
    check(lunar_to_solar(l(2024, 0, 1, false)).is_none(), "month 0 rejected");
    check(lunar_to_solar(l(2024, 13, 1, false)).is_none(), "month 13 rejected");
    check(lunar_to_solar(l(1899, 1, 1, false)).is_none(), "year before table rejected");

    for &date in &[d(2024, 2, 10), d(2024, 4, 4), d(2024, 9, 17), d(2025, 1, 7),
                   d(2026, 2, 17), d(2027, 1, 2), d(2027, 2, 6), d(2023, 3, 22),
                   d(2020, 5, 23), d(2033, 1, 31), d(1900, 1, 31)] {
        let lunar = solar_to_lunar(date).unwrap();
        check(lunar_to_solar(lunar) == Some(date), "solar->lunar->solar round-trip");
    }

    check(lunar_month_name(1, false) == "正月", "lunar month 1 name");
    check(lunar_month_name(11, false) == "冬月", "lunar month 11 name");
    check(lunar_month_name(12, false) == "腊月", "lunar month 12 name");
    check(lunar_month_name(2, true) == "闰二月", "leap month 2 name");
    check(lunar_month_name(0, false) == "" && lunar_month_name(13, true) == "", "invalid lunar month name empty");
    check(lunar_day_name(1) == "初一", "lunar day 1 name");
    check(lunar_day_name(15) == "十五", "lunar day 15 name");
    check(lunar_day_name(25) == "廿五", "lunar day 25 name");
    check(lunar_day_name(30) == "三十", "lunar day 30 name");
    check(lunar_day_name(31) == "" && lunar_day_name(0) == "", "invalid lunar day name empty");

    check(ganzhi_year(2024) == ("甲", "辰"), "2024 is 甲辰");
    check(ganzhi_year(2026) == ("丙", "午"), "2026 is 丙午");
    check(ganzhi_year(2027) == ("丁", "未"), "2027 is 丁未");
    check(zodiac(2024) == "龙" && zodiac(2026) == "马" && zodiac(2027) == "羊", "zodiac names");
    check(ganzhi_year(1984) == ("甲", "子"), "1984 is 甲子");

    /* ---- holiday markers ---- */
    check(has_holiday(d(2027, 1, 1), "元旦", HolidayKind::Statutory), "Jan 1 元旦");
    check(has_holiday(d(2027, 2, 6), "春节", HolidayKind::Statutory), "CNY 2027 春节");
    check(has_holiday(d(2027, 2, 5), "除夕", HolidayKind::Statutory), "2027 除夕");
    check(has_holiday(d(2027, 2, 20), "元宵节", HolidayKind::Traditional), "2027 元宵");
    check(has_holiday(d(2027, 4, 5), "清明节", HolidayKind::Statutory), "2027 清明 Apr 5");
    check(has_holiday(d(2025, 4, 4), "清明节", HolidayKind::Statutory), "2025 清明 Apr 4");
    check(!has_holiday(d(2025, 4, 5), "清明节", HolidayKind::Statutory), "2025 清明 not Apr 5");
    check(has_holiday(d(2027, 5, 1), "劳动节", HolidayKind::Statutory), "May 1 劳动节");
    check(has_holiday(d(2027, 6, 9), "端午节", HolidayKind::Statutory), "2027 端午");
    check(has_holiday(d(2024, 8, 10), "七夕节", HolidayKind::Traditional), "2024 七夕");
    check(has_holiday(d(2024, 9, 17), "中秋节", HolidayKind::Statutory), "2024 中秋");
    check(has_holiday(d(2024, 10, 11), "重阳节", HolidayKind::Traditional), "2024 重阳");
    check(has_holiday(d(2025, 1, 7), "腊八节", HolidayKind::Traditional), "2025-01-07 腊八");
    check(has_holiday(d(2024, 10, 1), "国庆节", HolidayKind::Statutory), "Oct 1 国庆节");
    check(has_holiday(d(2020, 10, 1), "国庆节", HolidayKind::Statutory)
          && has_holiday(d(2020, 10, 1), "中秋节", HolidayKind::Statutory),
          "2020-10-01 国庆 + 中秋 both marked");
    check(holidays_for(d(2020, 10, 1)).len() == 2, "double holiday count 2");
    check(holidays_for(d(2027, 1, 2)).is_empty(), "ordinary day has no holiday");
    check(qingming_day(2024) == Some(4) && qingming_day(2025) == Some(4)
          && qingming_day(2026) == Some(5) && qingming_day(2027) == Some(5),
          "Qingming dates 2024-2027");
    check(qingming_day(1899).is_none() && qingming_day(2101).is_none(), "Qingming year range");
    check(has_holiday(d(2024, 2, 24), "元宵节", HolidayKind::Traditional), "2024 元宵");
    check(has_holiday(d(2024, 6, 10), "端午节", HolidayKind::Statutory), "2024 端午");

    /* ---- schedules / reminders ---- */
    let mut ev = Event::new(1_000_000, 15);
    ev.set_title("项目评审");
    check(ev.title() == "项目评审", "UTF-8 event title round-trip");
    check(ev.remind_at() == 999_100, "remind_at subtracts minutes");
    check(!ev.is_reminder_due(999_099), "event not due before remind time");
    check(ev.is_reminder_due(999_100), "event due exactly at remind time");
    check(ev.is_reminder_due(999_100 + 900), "event due at end of grace");
    check(!ev.is_reminder_due(999_100 + 901), "event missed after grace");
    ev.done = true;
    check(!ev.is_reminder_due(999_100), "done event never reminds");
    ev.done = false;
    ev.reminded = true;
    check(!ev.is_reminder_due(999_100), "already reminded event silent");
    ev.reminded = false;
    ev.snooze(999_100);
    check(ev.snooze_until == 999_100 + SNOOZE_SECS, "snooze sets deadline");
    check(!ev.is_reminder_due(999_100), "snoozed event silent at original time");
    check(ev.is_reminder_due(999_100 + SNOOZE_SECS), "snoozed event fires at deadline");
    check(ev.is_reminder_due(999_100 + SNOOZE_SECS + SNOOZE_GRACE_SECS), "snooze grace end");
    check(!ev.is_reminder_due(999_100 + SNOOZE_SECS + SNOOZE_GRACE_SECS + 1), "snooze grace expiry");
    let ev_zero = Event::new(5000, 0);
    check(ev_zero.is_reminder_due(5000) && ev_zero.is_reminder_due(5700), "zero-lead reminder due window");
    check(ev_zero.is_reminder_due(5900) && !ev_zero.is_reminder_due(5901), "zero-lead reminder expiry");

    let mut ev_short = Event::new(0, 9999);
    check(ev_short.remind_before == 1440, "remind lead clamped to 1440");
    ev_short.set_title("很长的中文标题用来测试四十八字节上限以及UTF8边界");
    check(ev_short.title().len() <= TITLE_MAX, "title fits TITLE_MAX bytes");
    check(ev_short.title().chars().count() >= 1 && core::str::from_utf8(ev_short.title_bytes()).is_ok(),
          "truncated title stays valid UTF-8");
    let mut ev_ctrl = Event::new(1, 0);
    ev_ctrl.set_title("a\nb\tc");
    check(ev_ctrl.title() == "abc", "control characters stripped from title");

    let events = [Event::new(10_000, 0), Event::new(20_000, 5), Event::new(30_000, 0)];
    check(event_due_index(&events, 9_999).is_none(), "no event due early");
    check(event_due_index(&events, 10_000) == Some(0), "first event due");
    let events2 = [Event::new(10_000, 0), Event::new(10_000, 10)];
    check(event_due_index(&events2, 10_000) == Some(0), "first due event wins");
    check(cycle_remind_preset(0, 1) == 5 && cycle_remind_preset(0, -1) == 1440, "remind preset cycling");
    check(cycle_remind_preset(15, 1) == 30 && cycle_remind_preset(1440, 1) == 0, "remind preset wrap");

    /* ---- alarms ---- */
    let mon = d(2024, 1, 1);
    let sat = d(2024, 1, 6);
    let sun = d(2024, 1, 7);
    let mut daily = Alarm::new(7, 30);
    daily.set_label("起床");
    check(daily.label() == "起床", "alarm label round-trip");
    check(daily.matches(mon, 7, 30), "daily alarm matches Monday 07:30");
    check(daily.matches(sun, 7, 30), "daily alarm matches Sunday 07:30");
    check(!daily.matches(mon, 7, 31), "alarm does not match wrong minute");
    check(!daily.matches(mon, 6, 30), "alarm does not match wrong hour");
    let mut work = Alarm::new(7, 30);
    work.weekdays = 0x1f;
    check(work.matches(mon, 7, 30), "workday alarm matches Monday");
    check(work.matches(d(2024, 1, 5), 7, 30), "workday alarm matches Friday");
    check(!work.matches(sat, 7, 30), "workday alarm skips Saturday");
    let mut weekend = Alarm::new(9, 0);
    weekend.weekdays = 0x60;
    check(weekend.matches(sat, 9, 0) && weekend.matches(sun, 9, 0), "weekend alarm matches Sat/Sun");
    check(!weekend.matches(mon, 9, 0), "weekend alarm skips Monday");
    let mut once = Alarm::new(6, 45);
    once.weekdays = 0;
    check(once.matches(sat, 6, 45), "one-shot alarm matches any weekday");
    once.enabled = false;
    check(!once.matches(sat, 6, 45), "disabled alarm never matches");
    once.enabled = true;
    check(daily.next_trigger(utc(2024, 1, 1, 0, 0, 0), sh).is_some(), "daily next trigger exists");

    let now_fri_0630 = local_to_utc(2024, 1, 5, 6, 30, 0, sh);
    check(work.next_trigger(now_fri_0630, sh) == Some((d(2024, 1, 5), 7, 30)),
          "Friday 06:30 workday alarm -> Friday 07:30");
    let now_fri_0800 = local_to_utc(2024, 1, 5, 8, 0, 0, sh);
    check(work.next_trigger(now_fri_0800, sh) == Some((d(2024, 1, 8), 7, 30)),
          "Friday 08:00 workday alarm -> Monday 07:30");
    check(daily.next_trigger(now_fri_0800, sh) == Some((d(2024, 1, 6), 7, 30)),
          "Friday 08:00 daily alarm -> Saturday 07:30");
    let now_exact = local_to_utc(2024, 1, 5, 7, 30, 0, sh);
    check(daily.next_trigger(now_exact, sh) == Some((d(2024, 1, 6), 7, 30)),
          "at exact alarm minute next trigger is tomorrow");
    check(once.next_trigger(now_fri_0800, sh) == Some((d(2024, 1, 6), 6, 45)),
          "one-shot alarm after time -> next day");
    once.enabled = false;
    check(once.next_trigger(now_fri_0800, sh).is_none(), "disabled alarm has no next trigger");
    check(alarm_repeat_name(0x7f) == "每天" && alarm_repeat_name(0x1f) == "工作日"
          && alarm_repeat_name(0x60) == "周末" && alarm_repeat_name(0) == "仅一次"
          && alarm_repeat_name(0x05) == "自定义", "repeat mask names");
    check(cycle_repeat_mask(0x7f, 1) == 0x1f && cycle_repeat_mask(0x1f, 1) == 0x60
          && cycle_repeat_mask(0x60, 1) == 0 && cycle_repeat_mask(0, 1) == 0x7f,
          "repeat preset cycling forward");
    check(cycle_repeat_mask(0x7f, -1) == 0 && cycle_repeat_mask(0, -1) == 0x60,
          "repeat preset cycling backward");

    let alarms = [daily, work, weekend, once];
    let last = [0i64; 4];
    let snooze = [0i64; 4];
    let now_due = local_to_utc(2024, 1, 1, 7, 30, 0, sh);
    check(alarm_due_index(&alarms, now_due, sh, &last, &snooze) == Some(0), "daily alarm due at 07:30");
    let mut last2 = [0i64; 4];
    last2[0] = now_due.div_euclid(60);
    check(alarm_due_index(&alarms[..1], now_due, sh, &last2[..1], &snooze[..1]).is_none(),
          "same minute does not re-fire alarm");
    let mut snooze2 = [0i64; 4];
    snooze2[0] = now_due + SNOOZE_SECS;
    let mut last3 = [now_due.div_euclid(60), 0, 0, 0];
    check(alarm_due_index(&alarms, now_due + SNOOZE_SECS, sh, &last3, &snooze2) == Some(0),
          "snoozed alarm fires at snooze deadline");
    last3[0] = (now_due + SNOOZE_SECS).div_euclid(60);
    check(alarm_due_index(&alarms, now_due + SNOOZE_SECS, sh, &last3, &snooze2).is_none(),
          "snoozed alarm does not fire twice in one minute");
    check(alarm_due_index(&alarms, now_due + SNOOZE_SECS + SNOOZE_GRACE_SECS + 1, sh,
                          &[0; 4], &snooze2).is_none(),
          "expired snooze does not fire");
    let now_sat_0900 = local_to_utc(2024, 1, 6, 9, 0, 0, sh);
    check(alarm_due_index(&alarms, now_sat_0900, sh, &last, &snooze) == Some(2),
          "weekend alarm due Saturday 09:00");

    /* ---- persistence: events ---- */
    let mut src_events = [Event::default(); MAX_EVENTS];
    src_events[0] = Event::new(1_700_000_000, 15);
    src_events[0].set_title("周会");
    src_events[0].done = true;
    src_events[1] = Event::new(1_800_000_000, 0);
    src_events[1].set_title("Release\tnotes");
    src_events[1].reminded = true;
    let mut buf = [0u8; 4096];
    let n = encode_events(&src_events[..2], &mut buf).expect("event encode fits");
    check(n > 0 && &buf[..7] == b"#NCEV1\n", "event header written");
    let mut dst_events = [Event::default(); MAX_EVENTS];
    let cnt = decode_events(&buf[..n], &mut dst_events);
    check(cnt == 2, "two events decoded");
    check(dst_events[0].due_utc == 1_700_000_000 && dst_events[0].remind_before == 15
          && dst_events[0].title() == "周会" && dst_events[0].done && !dst_events[0].reminded,
          "event 0 round-trip flags");
    check(dst_events[1].due_utc == 1_800_000_000 && dst_events[1].reminded
          && dst_events[1].title() == "Releasenotes",
          "event 1 round-trip with control chars stripped");
    check(dst_events[0].snooze_until == 0, "decoded event has no runtime snooze");

    let mut ev_ctrl2 = Event::new(42, 0);
    ev_ctrl2.set_title("Release\tnotes");
    let mut small = [0u8; 4096];
    let n2 = encode_events(&[ev_ctrl2], &mut small).unwrap();
    let mut one = [Event::default(); 1];
    check(decode_events(&small[..n2], &mut one) == 1 && one[0].title() == "Releasenotes",
          "single event encodes and decodes");
    let mut tiny_out = [0u8; 4];
    check(encode_events(&[ev_ctrl2], &mut tiny_out).is_none(), "event encode refuses short buffer");
    let empty: [u8; 0] = [];
    check(decode_events(&empty, &mut dst_events) == 0, "empty event file decodes 0");
    let bad_utf8 = [0xffu8, 0xfe, 0x00];
    check(decode_events(&bad_utf8, &mut dst_events) == 0, "invalid UTF-8 event file rejected");
    let mixed = b"#NCEV1\nE1\t100\t5\t0\tok\nE1\tbad\t5\t0\tx\nE2\t200\t0\t0\ty\nE1\t300\t9999\t0\tz\nE1\t400\t0\t9\tw\nE1\t500\t0\t0\textra\tfield\nE1\t600\t10\t1\tlast\n";
    let mut mixed_events = [Event::default(); MAX_EVENTS];
    let mc = decode_events(mixed, &mut mixed_events);
    check(mc == 2, "malformed event lines skipped");
    check(mixed_events[0].title() == "ok" && mixed_events[1].title() == "last",
          "valid event lines around malformed ones preserved");
    let mut cap_events = [Event::default(); 2];
    let mut many = [Event::default(); 5];
    for i in 0..5 {
        many[i] = Event::new(1000 + i as i64, 0);
        many[i].set_title("x");
    }
    let mut b5 = [0u8; 2048];
    let n5 = encode_events(&many, &mut b5).unwrap();
    check(decode_events(&b5[..n5], &mut cap_events) == 2, "decode respects output capacity");

    /* ---- persistence: alarms ---- */
    let mut src_alarms = [Alarm::default(); MAX_ALARMS];
    src_alarms[0] = Alarm::new(7, 30);
    src_alarms[0].set_label("起床闹钟");
    src_alarms[1] = Alarm::new(23, 59);
    src_alarms[1].weekdays = 0;
    src_alarms[1].enabled = false;
    src_alarms[1].set_label("睡觉");
    let mut abuf = [0u8; 2048];
    let an = encode_alarms(&src_alarms[..2], &mut abuf).expect("alarm encode fits");
    check(an > 0 && &abuf[..7] == b"#NCAL1\n", "alarm header written");
    let mut dst_alarms = [Alarm::default(); MAX_ALARMS];
    let ac = decode_alarms(&abuf[..an], &mut dst_alarms);
    check(ac == 2, "two alarms decoded");
    check(dst_alarms[0].hour == 7 && dst_alarms[0].minute == 30
          && dst_alarms[0].weekdays == 0x7f && dst_alarms[0].enabled
          && dst_alarms[0].label() == "起床闹钟", "alarm 0 round-trip");
    check(dst_alarms[1].hour == 23 && dst_alarms[1].minute == 59
          && dst_alarms[1].weekdays == 0 && !dst_alarms[1].enabled
          && dst_alarms[1].label() == "睡觉", "alarm 1 round-trip");
    check(encode_alarms(&src_alarms[..2], &mut [0u8; 3]).is_none(), "alarm encode refuses short buffer");
    check(decode_alarms(&empty, &mut dst_alarms) == 0, "empty alarm file decodes 0");
    let bad_alarms = b"A1\t24\t00\t127\t1\tx\nA1\t7\t60\t127\t1\tx\nA1\t7\t30\t255\t1\tx\nA1\t7\t30\t127\t2\tx\nA1\t7\t30\t127\t1\tok\n";
    let mut dst_bad = [Alarm::default(); 4];
    check(decode_alarms(bad_alarms, &mut dst_bad) == 1 && dst_bad[0].label() == "ok",
          "malformed alarm lines skipped");
    check(decode_alarms(&[0xffu8, 0xfe], &mut dst_bad) == 0, "invalid UTF-8 alarm file rejected");
    let mut ctrl = Alarm::new(1, 2);
    ctrl.set_label("a\nb\tc");
    check(ctrl.label() == "abc", "alarm label control chars stripped");
    ctrl.set_label("一二三四五六七八九十一二三四五六七八九十");
    check(ctrl.label().len() <= LABEL_MAX && core::str::from_utf8(ctrl.label_bytes()).is_ok(),
          "alarm label truncated on UTF-8 boundary");

    /* ---- formatting helpers ---- */
    let mut tw = [0u8; 2];
    check(fmt_two(7, &mut tw) == "07" && fmt_two(59, &mut tw) == "59", "fmt_two pads");
    let mut db = [0u8; 10];
    check(fmt_date_iso(d(2027, 1, 2), &mut db) == "2027-01-02", "fmt_date_iso");
    check(fmt_date_iso(d(2024, 2, 29), &mut db) == "2024-02-29", "fmt_date_iso leap");

    let checks = unsafe { CHECKS };
    let failures = unsafe { FAILURES };
    println!("calendar-selftest: {} checks, {} failures", checks, failures);
    if failures != 0 {
        exit(1);
    }
}
