//! `cal`: display a calendar.
//!
//! Matches the commonly used util-linux 2.37 `cal` option set and layout
//! (Sunday-first default, `-3`/`-n`/`-S` multi-month views, `-j` day-of-year
//! numbers, `-y` full year, `-Y` next twelve months, `-w` US/ISO week
//! numbers, `-v` vertical layout, `--reform`/`--iso` calendar systems and
//! `--color` today/week highlighting).  Month names and errors are the C
//! locale forms, as in the util-linux reference.  All calendar storage is
//! fixed stack storage (no heap).

use super::{Cmd, Sink, Shell, Stdin};
use crate::sys;

const VERSION: &str = "cal (Novus OS nsh) 1.0\n";

const CAL_HELP: &str = "\nUsage:\n cal [options] [[[day] month] year]\n cal [options] <timestamp|monthname>\n\nDisplay a calendar, or some part of it.\nWithout any arguments, display the current month.\n\nOptions:\n -1, --one             show only a single month (default)\n -3, --three           show three months spanning the date\n -n, --months <num>    show num months starting with date's month\n -S, --span            span the date when displaying multiple months\n -s, --sunday          Sunday as first day of week\n -m, --monday          Monday as first day of week\n -j, --julian          use day-of-year for all calendars\n     --reform <val>    Gregorian reform date (1752|gregorian|iso|julian)\n     --iso             alias for --reform=iso\n -y, --year            show the whole year\n -Y, --twelve          show the next twelve months\n -w, --week[=<num>]    show US or ISO-8601 week numbers\n -v, --vertical        show day vertically instead of line\n     --color[=<when>]  colorize messages (auto, always or never)\n                         colors are enabled by default\n\n -h, --help            display this help\n -V, --version         display version\n\nFor more details see cal(1).\n";

const MONTH_NAMES: [&str; 12] = [
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December",
];
const MONTH_ABBR: [&str; 12] = [
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
];
const DAYS_SUN: [&str; 7] = ["Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"];
const DAYS_MON: [&str; 7] = ["Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"];
const DAYS_SUN_FULL: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];
const DAYS_MON_FULL: [&str; 7] = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"];
const DAYS_IN_MONTH: [[i32; 13]; 2] = [
    [0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31],
    [0, 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31],
];
const REFORM: [i32; 12] = [0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4];
const OLD: [i32; 12] = [5, 1, 0, 3, 5, 1, 3, 6, 2, 4, 0, 2];

const SUNDAY: u8 = 0;
const MONDAY: u8 = 1;
const DAYS_IN_WEEK: i32 = 7;
const MAXDAYS: usize = 42;
const SPACE: i16 = -1;
const WNUM_US: u16 = 0x200;
const WNUM_ISO: u16 = 0x100;

#[derive(Clone, Copy)]
struct Ctl {
    reform_year: i32,
    weekstart: u8,
    num_months: u32,
    span_months: bool,
    months_in_row: u32,
    weektype: u16,
    week_mark: u16,
    julian: bool,
    day_width: usize,
    gutter_width: usize,
    week_width: usize,
    req_day: i32,
    req_month: i32,
    req_year: i32,
    req_week: i32,
    start_month: i32,
    header_year: bool,
    header_hint: bool,
    vertical: bool,
    highlight: bool,
}

impl Ctl {
    fn new() -> Ctl {
        Ctl {
            reform_year: 1752,
            weekstart: SUNDAY,
            num_months: 0,
            span_months: false,
            months_in_row: 0,
            weektype: 0,
            week_mark: 0,
            julian: false,
            day_width: 3,
            gutter_width: 2,
            week_width: 20,
            req_day: 0,
            req_month: 0,
            req_year: 0,
            req_week: 0,
            start_month: 0,
            header_year: false,
            header_hint: false,
            vertical: false,
            highlight: false,
        }
    }
}

#[derive(Clone, Copy)]
struct Month {
    days: [i16; MAXDAYS],
    weeks: [i16; 6],
    month: i32,
    year: i32,
}

impl Month {
    fn new() -> Month {
        Month { days: [SPACE; MAXDAYS], weeks: [SPACE; 6], month: 1, year: 1 }
    }
}

#[derive(Clone, Copy)]
struct LocalDate {
    year: i32,
    month: i32,
    day: i32,
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn spaces(out: &mut dyn Sink, n: usize) {
    const SP: [u8; 64] = [b' '; 64];
    let mut left = n;
    while left > 0 {
        let k = left.min(SP.len());
        out.write(&SP[..k]);
        left -= k;
    }
}

fn put_uint(out: &mut dyn Sink, mut v: u32) {
    let mut buf = [0u8; 10];
    let mut n = 0usize;
    if v == 0 {
        putb(out, b"0");
        return;
    }
    while v > 0 {
        buf[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        putb(out, &buf[n..n + 1]);
    }
}

fn put_i32(out: &mut dyn Sink, v: i32) {
    if v < 0 {
        putb(out, b"-");
        put_uint(out, (v as i64).unsigned_abs() as u32);
    } else {
        put_uint(out, v as u32);
    }
}

fn put_padded_i32(out: &mut dyn Sink, v: i32, width: usize, pad: u8) {
    let mut buf = [0u8; 16];
    let mut n = 0usize;
    let neg = v < 0;
    let mut x = (v as i64).unsigned_abs() as u64;
    if neg {
        // Reserve the sign after the digits are built.
    }
    let digits_start = if neg { 1 } else { 0 };
    if x == 0 {
        buf[digits_start] = b'0';
        n = digits_start + 1;
    } else {
        let mut tmp = [0u8; 16];
        let mut t = 0usize;
        while x > 0 {
            tmp[t] = b'0' + (x % 10) as u8;
            x /= 10;
            t += 1;
        }
        while t > 0 {
            t -= 1;
            buf[n] = tmp[t];
            n += 1;
        }
        n += digits_start;
        if neg {
            // shift digits right one to make room for '-'
            let mut i = n;
            while i > 1 {
                buf[i - 1] = buf[i - 2];
                i -= 1;
            }
            buf[0] = b'-';
        }
    }
    let width = width.max(n);
    let mut padn = width - n;
    while padn > 0 {
        putb(out, &[pad]);
        padn -= 1;
    }
    putb(out, &buf[..n]);
}

fn year_str_len(year: i32) -> usize {
    if year >= 0 && year < 10000 {
        4
    } else {
        let mut n = 0usize;
        let mut x = (year as i64).unsigned_abs() as u64;
        if x == 0 { n = 1; }
        while x > 0 { n += 1; x /= 10; }
        if year < 0 { n += 1; }
        n.max(4)
    }
}

/// Write `s` centred in `width` cells (extra space goes on the left, as in
/// util-linux mbsalign's MBS_ALIGN_CENTER) followed by `separate` spaces.
fn center(out: &mut dyn Sink, s: &[u8], width: usize, separate: usize) {
    let len = s.len();
    if len > width {
        putb(out, &s[..width]);
    } else {
        let pad = width - len;
        let start = pad / 2 + pad % 2;
        let end = pad / 2;
        spaces(out, start);
        putb(out, s);
        spaces(out, end);
    }
    spaces(out, separate);
}

/// Write `s` left-aligned in `width` cells, then `separate` spaces.
fn left(out: &mut dyn Sink, s: &[u8], width: usize, separate: usize) {
    let len = s.len();
    if len >= width {
        putb(out, &s[..width]);
    } else {
        putb(out, s);
        spaces(out, width - len);
    }
    spaces(out, separate);
}

fn leap_year(ctl: &Ctl, year: i32) -> usize {
    if year <= ctl.reform_year {
        if year % 4 == 0 { 1 } else { 0 }
    } else if (year % 4 == 0 && year % 100 != 0) || year % 400 == 0 {
        1
    } else {
        0
    }
}

fn day_in_year(ctl: &Ctl, day: i32, month: i32, year: i32) -> i32 {
    let leap = leap_year(ctl, year);
    let mut total = day;
    if month > 13 { return total; }
    let mut i = 1usize;
    while i < month as usize && i < 13 {
        total += DAYS_IN_MONTH[leap][i];
        i += 1;
    }
    total
}

fn day_in_week(ctl: &Ctl, day: i32, month: i32, year: i32) -> i32 {
    let mut y = year as i64;
    let reform = ctl.reform_year as i64;
    if y != reform + 1 {
        if month < 3 { y -= 1; }
    } else {
        y -= (if month < 3 { 1 } else { 0 }) + 14;
    }
    let m = month.clamp(1, 12) as usize;
    if reform < y
        || (y == reform && (9 < month || (month == 9 && 13 < day)))
    {
        return ((y + y / 4 - y / 100 + y / 400
                + REFORM[m - 1] as i64 + day as i64)
            .rem_euclid(DAYS_IN_WEEK as i64)) as i32;
    }
    if y < reform
        || (y == reform && (month < 9 || (month == 9 && day < 3)))
    {
        return ((y + y / 4 + OLD[m - 1] as i64 + day as i64)
            .rem_euclid(DAYS_IN_WEEK as i64)) as i32;
    }
    8
}

fn week_number(ctl: &Ctl, day: i32, month: i32, year: i32) -> i32 {
    let mut fday;
    let wday = day_in_week(ctl, 1, 1, year);
    if ctl.weektype & WNUM_ISO != 0 {
        fday = wday + if wday >= 5 { -2 } else { 5 };
    } else {
        fday = wday + 6;
    }
    let mut m = month;
    if day > 31 { m = 1; }
    let yday = day_in_year(ctl, day, m, year);
    if year == ctl.reform_year && yday >= 258 {
        fday -= 11;
    }
    if yday + fday < 7 {
        return week_number(ctl, 31, 12, year - 1);
    }
    let wd = day_in_week(ctl, day, m, year);
    let dec31 = day_in_week(ctl, 31, 12, year);
    if ctl.weektype & WNUM_ISO != 0
        && yday >= 363
        && (1..=3).contains(&wd)
        && (1..=3).contains(&dec31)
    {
        return week_number(ctl, 1, 1, year + 1);
    }
    (yday + fday) / 7
}

fn week_to_day(ctl: &Ctl) -> i32 {
    let wday = day_in_week(ctl, 1, 1, ctl.req_year);
    let mut yday = ctl.req_week * 7 - wday;
    if ctl.req_year == ctl.reform_year && yday >= 258 {
        yday += 11;
    }
    if ctl.weektype & WNUM_ISO != 0 {
        yday -= if wday >= 5 { -2 } else { 5 };
    } else {
        yday -= 6;
    }
    if yday <= 0 { 1 } else { yday }
}

fn fill_month(month: &mut Month, ctl: &Ctl) {
    let mut first_week_day = day_in_week(ctl, 1, month.month, month.year);
    let leap = leap_year(ctl, month.year);
    let mut j = if ctl.julian {
        day_in_year(ctl, 1, month.month, month.year)
    } else {
        1
    };
    let mut month_days = j + DAYS_IN_MONTH[leap][month.month.clamp(1, 12) as usize];
    if ctl.weekstart != SUNDAY {
        first_week_day -= ctl.weekstart as i32;
        if first_week_day < 0 {
            first_week_day = 7 - ctl.weekstart as i32;
        }
        month_days += ctl.weekstart as i32 - 1;
    }
    let mut weeklines = 0i32;
    for i in 0..MAXDAYS {
        if first_week_day > 0 {
            month.days[i] = SPACE;
            first_week_day -= 1;
            continue;
        }
        if j < month_days {
            if month.year == ctl.reform_year && month.month == 9 && (j == 3 || j == 247) {
                j += 11;
            }
            month.days[i] = j as i16;
            j += 1;
            continue;
        }
        month.days[i] = SPACE;
        weeklines += 1;
    }
    if ctl.weektype != 0 {
        let mut weeknum = week_number(ctl, 1, month.month, month.year);
        weeklines = 6 - weeklines / 7;
        for i in 0..6 {
            if weeklines > 0 {
                if weeknum > 52 {
                    let d = month.days[i * 7] as i32;
                    weeknum = week_number(ctl, d, month.month, month.year);
                }
                month.weeks[i] = weeknum as i16;
                weeknum += 1;
            } else {
                month.weeks[i] = SPACE;
            }
            weeklines -= 1;
        }
    }
}

fn day_headings(ctl: &Ctl, buf: &mut [u8; 64]) -> usize {
    let full = ctl.day_width - 1 >= 3;
    let days = if ctl.weekstart == MONDAY {
        if full { &DAYS_MON_FULL } else { &DAYS_MON }
    } else if full { &DAYS_SUN_FULL } else { &DAYS_SUN };
    let w = ctl.day_width - 1;
    let mut n = 0usize;
    for (i, d) in days.iter().enumerate() {
        if i > 0 {
            buf[n] = b' ';
            n += 1;
        }
        let b = d.as_bytes();
        if b.len() >= w {
            buf[n..n + w].copy_from_slice(&b[..w]);
            n += w;
        } else {
            let pad = w - b.len();
            let start = pad / 2 + pad % 2;
            let end = pad / 2;
            for _ in 0..start { buf[n] = b' '; n += 1; }
            buf[n..n + b.len()].copy_from_slice(b);
            n += b.len();
            for _ in 0..end { buf[n] = b' '; n += 1; }
        }
    }
    n
}

fn output_header(months: &[Month], ctl: &Ctl, out: &mut dyn Sink) {
    let last = months.len() - 1;
    if ctl.header_hint || ctl.header_year {
        for (i, m) in months.iter().enumerate() {
            let name = MONTH_NAMES[(m.month - 1) as usize].as_bytes();
            center(out, name, ctl.week_width, if i == last { 0 } else { ctl.gutter_width });
        }
        if !ctl.header_year {
            putb(out, b"\n");
            for (i, m) in months.iter().enumerate() {
                let mut b = [0u8; 16];
                let n = format_year(&mut b, m.year);
                center(out, &b[..n], ctl.week_width, if i == last { 0 } else { ctl.gutter_width });
            }
        }
    } else {
        for (i, m) in months.iter().enumerate() {
            let mut b = [0u8; 32];
            let name = MONTH_NAMES[(m.month - 1) as usize].as_bytes();
            let mut n = name.len().min(b.len());
            b[..n].copy_from_slice(&name[..n]);
            b[n] = b' ';
            n += 1;
            let mut yb = [0u8; 16];
            let yn = format_year(&mut yb, m.year);
            b[n..n + yn].copy_from_slice(&yb[..yn]);
            n += yn;
            center(out, &b[..n], ctl.week_width, if i == last { 0 } else { ctl.gutter_width });
        }
    }
    putb(out, b"\n");
    let mut hb = [0u8; 64];
    let hn = day_headings(ctl, &mut hb);
    for (i, _m) in months.iter().enumerate() {
        if ctl.weektype != 0 {
            spaces(out, if ctl.julian { ctl.day_width - 1 } else { ctl.day_width });
        }
        putb(out, &hb[..hn]);
        if i != last {
            spaces(out, ctl.gutter_width);
        }
    }
    putb(out, b"\n");
}

fn format_year(buf: &mut [u8; 16], year: i32) -> usize {
    if year >= 0 && year < 10000 {
        let mut v = year as u32;
        for i in (0..4).rev() {
            buf[i] = b'0' + (v % 10) as u8;
            v /= 10;
        }
        4
    } else {
        let mut tmp = [0u8; 16];
        let mut n = 0usize;
        let neg = year < 0;
        let mut x = (year as i64).unsigned_abs() as u64;
        if x == 0 { tmp[0] = b'0'; n = 1; }
        while x > 0 { tmp[n] = b'0' + (x % 10) as u8; x /= 10; n += 1; }
        let mut p = 0usize;
        if neg { buf[p] = b'-'; p += 1; }
        if n < 4 {
            for _ in 0..(4 - n) { buf[p] = b' '; p += 1; }
        }
        while n > 0 { n -= 1; buf[p] = tmp[n]; p += 1; }
        p
    }
}

fn req_day_for(month: &Month, ctl: &Ctl) -> i32 {
    if !ctl.highlight || ctl.req_day == 0 { return 0; }
    if month.month != ctl.req_month || month.year != ctl.req_year { return 0; }
    if ctl.julian {
        ctl.req_day
    } else {
        ctl.req_day + 1 - day_in_year(ctl, 1, month.month, month.year)
    }
}

fn put_hi_enter(out: &mut dyn Sink) { putb(out, b"\x1b[7m"); }
fn put_hi_exit(out: &mut dyn Sink) { putb(out, b"\x1b[0m"); }

fn output_months(months: &[Month], ctl: &Ctl, out: &mut dyn Sink) {
    let last = months.len() - 1;
    for week_line in 0..6 {
        for (mi, m) in months.iter().enumerate() {
            let reqday = req_day_for(m, ctl);
            let mut skip;
            if ctl.weektype != 0 {
                let wv = m.weeks[week_line];
                if wv > 0 {
                    if ctl.highlight && ctl.week_mark != 0 && wv as u16 == ctl.week_mark {
                        put_hi_enter(out);
                        put_padded_i32(out, wv as i32, 2, b' ');
                        put_hi_exit(out);
                    } else {
                        put_padded_i32(out, wv as i32, 2, b' ');
                    }
                } else {
                    spaces(out, 2);
                }
                skip = ctl.day_width;
            } else {
                skip = ctl.day_width - 1;
            }
            for d in (week_line * 7)..(week_line * 7 + 7) {
                let val = m.days[d] as i32;
                if val > 0 {
                    if reqday == val {
                        let inner = if ctl.julian { 3 } else { 2 };
                        spaces(out, skip - inner);
                        put_hi_enter(out);
                        put_padded_i32(out, val, inner, b' ');
                        put_hi_exit(out);
                    } else {
                        put_padded_i32(out, val, skip, b' ');
                    }
                } else {
                    spaces(out, skip);
                }
                if skip < ctl.day_width {
                    skip += 1;
                }
            }
            if mi != last {
                spaces(out, ctl.gutter_width);
            }
        }
        putb(out, b"\n");
    }
}

fn output_vert_header(months: &[Month], ctl: &Ctl, out: &mut dyn Sink) {
    let month_width = ctl.day_width * 6;
    spaces(out, ctl.day_width + 1);
    if ctl.header_hint || ctl.header_year {
        for m in months.iter() {
            let name = MONTH_NAMES[(m.month - 1) as usize].as_bytes();
            left(out, name, month_width, ctl.gutter_width);
        }
        if !ctl.header_year {
            putb(out, b"\n");
            spaces(out, ctl.day_width + 1);
            for m in months.iter() {
                let mut b = [0u8; 16];
                let n = format_year(&mut b, m.year);
                left(out, &b[..n], month_width, ctl.gutter_width);
            }
        }
    } else {
        for m in months.iter() {
            let mut b = [0u8; 32];
            let name = MONTH_NAMES[(m.month - 1) as usize].as_bytes();
            let mut n = name.len().min(16);
            b[..n].copy_from_slice(&name[..n]);
            b[n] = b' ';
            n += 1;
            let mut yb = [0u8; 16];
            let yn = format_year(&mut yb, m.year);
            b[n..n + yn].copy_from_slice(&yb[..yn]);
            n += yn;
            left(out, &b[..n], month_width, ctl.gutter_width);
        }
    }
    putb(out, b"\n");
}

fn output_vert_months(months: &[Month], ctl: &Ctl, out: &mut dyn Sink) {
    let last = months.len() - 1;
    let full = ctl.day_width - 1 >= 3;
    let days = if ctl.weekstart == MONDAY {
        if full { &DAYS_MON_FULL } else { &DAYS_MON }
    } else if full { &DAYS_SUN_FULL } else { &DAYS_SUN };
    let mut skip = ctl.day_width;
    for i in 0..7usize {
        let wd = days[i].as_bytes();
        if wd.len() >= ctl.day_width - 1 {
            putb(out, &wd[..ctl.day_width - 1]);
        } else {
            putb(out, wd);
            spaces(out, ctl.day_width - 1 - wd.len());
        }
        for (mi, m) in months.iter().enumerate() {
            let reqday = req_day_for(m, ctl);
            for week in 0..6usize {
                let d = i + 7 * week;
                let val = m.days[d] as i32;
                if val > 0 {
                    if reqday == val {
                        let inner = if ctl.julian { 3 } else { 2 };
                        spaces(out, skip - inner);
                        put_hi_enter(out);
                        put_padded_i32(out, val, inner, b' ');
                        put_hi_exit(out);
                    } else {
                        put_padded_i32(out, val, skip, b' ');
                    }
                } else {
                    spaces(out, skip);
                }
                skip = ctl.day_width;
            }
            if mi != last {
                spaces(out, ctl.gutter_width);
            }
        }
        putb(out, b"\n");
    }
    if ctl.weektype == 0 { return; }
    spaces(out, ctl.day_width - 1);
    let inner = if ctl.julian { 3 } else { 2 };
    for (mi, m) in months.iter().enumerate() {
        for week in 0..6usize {
            let wv = m.weeks[week];
            if wv > 0 {
                if ctl.highlight && ctl.week_mark != 0 && wv as u16 == ctl.week_mark {
                    put_hi_enter(out);
                    put_padded_i32(out, wv as i32, skip - inner, b' ');
                    put_hi_exit(out);
                } else {
                    put_padded_i32(out, wv as i32, skip, b' ');
                }
            } else {
                spaces(out, skip);
            }
        }
        if mi != last {
            spaces(out, ctl.gutter_width);
        }
    }
    putb(out, b"\n");
}

fn monthly(ctl: &mut Ctl, out: &mut dyn Sink) {
    let mut month = if ctl.start_month != 0 { ctl.start_month } else { ctl.req_month };
    let mut year = ctl.req_year;
    if ctl.span_months {
        let mut new_month = month - (ctl.num_months / 2) as i32;
        if new_month < 1 {
            new_month *= -1;
            year -= (new_month / 12) + 1;
            if new_month > 12 {
                new_month %= 12;
            }
            month = 12 - new_month;
        } else {
            month = new_month;
        }
    }
    let per_row = ctl.months_in_row.max(1) as usize;
    let rows = if ctl.num_months == 0 { 0 } else { ((ctl.num_months - 1) / ctl.months_in_row.max(1)) as usize };
    let mut storage = [Month::new(); 3];
    for row in 0..=rows {
        let mut count = per_row;
        if row == rows {
            let rem = ctl.num_months % ctl.months_in_row.max(1);
            if rem != 0 {
                count = rem as usize;
            }
        }
        count = count.min(3);
        for m in storage.iter_mut().take(count) {
            m.month = month;
            m.year = year;
            month += 1;
            if month > 12 {
                year += 1;
                month = 1;
            }
            fill_month(m, ctl);
        }
        if ctl.vertical {
            if row > 0 { putb(out, b"\n"); }
            output_vert_header(&storage[..count], ctl, out);
            output_vert_months(&storage[..count], ctl, out);
        } else {
            output_header(&storage[..count], ctl, out);
            output_months(&storage[..count], ctl, out);
        }
    }
}

fn yearly(ctl: &mut Ctl, out: &mut dyn Sink) {
    let per_row = ctl.months_in_row.max(1) as usize;
    let year_width = per_row * ctl.week_width
        + if per_row > 1 { (per_row - 1) * ctl.gutter_width } else { 0 };
    if ctl.header_year {
        let mut b = [0u8; 16];
        let n = format_year(&mut b, ctl.req_year);
        center(out, &b[..n], year_width, 0);
        putb(out, b"\n\n");
    }
    monthly(ctl, out);
}

fn parse_u32_arg(s: &[u8]) -> Option<u32> {
    if s.is_empty() { return None; }
    let mut i = 0usize;
    if s[0] == b'+' { i = 1; }
    if i >= s.len() { return None; }
    let mut v: u64 = 0;
    while i < s.len() {
        if !s[i].is_ascii_digit() { return None; }
        v = v.checked_mul(10)?.checked_add((s[i] - b'0') as u64)?;
        if v > u32::MAX as u64 { return None; }
        i += 1;
    }
    Some(v as u32)
}

fn parse_i32_arg(s: &[u8]) -> Option<i32> {
    if s.is_empty() { return None; }
    let mut i = 0usize;
    let mut neg = false;
    if s[0] == b'+' || s[0] == b'-' {
        neg = s[0] == b'-';
        i = 1;
    }
    if i >= s.len() { return None; }
    let mut v: i64 = 0;
    while i < s.len() {
        if !s[i].is_ascii_digit() { return None; }
        v = v.checked_mul(10)?.checked_add((s[i] - b'0') as i64)?;
        if v > (i32::MAX as i64) + 1 { return None; }
        i += 1;
    }
    if neg {
        if v > i32::MAX as i64 + 1 { None } else if v == i32::MAX as i64 + 1 { Some(i32::MIN) } else { Some(-v as i32) }
    } else if v > i32::MAX as i64 {
        None
    } else {
        Some(v as i32)
    }
}

fn is_digits(s: &[u8]) -> bool {
    !s.is_empty() && s.iter().all(|c| c.is_ascii_digit())
}

fn monthname_to_number(s: &[u8]) -> i32 {
    for i in 0..12 {
        if eq_ignore_case(s, MONTH_NAMES[i].as_bytes()) { return i as i32 + 1; }
    }
    for i in 0..12 {
        if eq_ignore_case(s, MONTH_ABBR[i].as_bytes()) { return i as i32 + 1; }
    }
    -1
}

fn eq_ignore_case(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| x.to_ascii_lowercase() == y.to_ascii_lowercase())
}

fn days_from_civil(y: i64, m: i64, d: i64) -> i64 {
    let y = if m <= 2 { y - 1 } else { y };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = (m + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

fn civil_from_days(z: i64) -> (i64, i64, i64) {
    let z = z + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    (if m <= 2 { y + 1 } else { y }, m, d)
}

fn add_days(d: LocalDate, delta: i64) -> LocalDate {
    let z = days_from_civil(d.year as i64, d.month as i64, d.day as i64) + delta;
    let (y, m, dd) = civil_from_days(z);
    LocalDate { year: y as i32, month: m as i32, day: dd as i32 }
}

fn parse_timestamp(s: &[u8], today: Option<LocalDate>) -> Option<LocalDate> {
    let text = core::str::from_utf8(s).ok()?;
    let text = text.trim();
    if text.is_empty() { return None; }
    if text == "now" || text == "today" {
        return today;
    }
    if text == "yesterday" {
        return today.map(|d| add_days(d, -1));
    }
    if text == "tomorrow" {
        return today.map(|d| add_days(d, 1));
    }
    if text.starts_with('+') || text.starts_with('-') {
        let t = today?;
        let neg = text.starts_with('-');
        let rest = text[1..].trim_start();
        let mut i = 0usize;
        let b = rest.as_bytes();
        while i < b.len() && b[i].is_ascii_digit() { i += 1; }
        if i == 0 || i == b.len() { return None; }
        let n: i64 = rest[..i].parse().ok()?;
        let unit = rest[i..].trim();
        let delta_days = if unit == "d" || unit == "day" || unit == "days" {
            n
        } else if unit == "w" || unit == "week" || unit == "weeks" {
            n.checked_mul(7)?
        } else if unit.is_empty()
            || unit == "s" || unit == "sec" || unit == "second" || unit == "seconds"
            || unit == "m" || unit == "min" || unit == "minute" || unit == "minutes"
            || unit == "h" || unit == "hr" || unit == "hour" || unit == "hours"
            || unit == "ms" || unit == "msec" || unit == "us" || unit == "usec"
        {
            0
        } else {
            return None;
        };
        return Some(if neg { add_days(t, -delta_days) } else { add_days(t, delta_days) });
    }
    // HH:MM[:SS] (date defaults to today)
    if text.as_bytes()[0].is_ascii_digit() && text.contains(':') && !text.contains('-') {
        let mut parts = text.split(':');
        let h: u32 = parts.next()?.parse().ok()?;
        let m: u32 = parts.next()?.parse().ok()?;
        if h > 23 || m > 59 { return None; }
        if let Some(sec) = parts.next() {
            let sec = sec.split('.').next().unwrap_or(sec);
            let _s: u32 = sec.parse().ok()?;
            if parts.next().is_some() { return None; }
        }
        return today;
    }
    // YYYY-MM-DD with optional [T ]HH:MM[:SS[.frac]] tail.
    let bytes = text.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() && bytes[i].is_ascii_digit() { i += 1; }
    if i == 0 || i >= bytes.len() || bytes[i] != b'-' { return None; }
    let y: i32 = text[..i].parse().ok()?;
    i += 1;
    let ms = i;
    while i < bytes.len() && bytes[i].is_ascii_digit() { i += 1; }
    if i == ms || i >= bytes.len() || bytes[i] != b'-' { return None; }
    let m: i32 = text[ms..i].parse().ok()?;
    i += 1;
    let ds = i;
    while i < bytes.len() && bytes[i].is_ascii_digit() { i += 1; }
    if i == ds { return None; }
    let d: i32 = text[ds..i].parse().ok()?;
    if !(1..=12).contains(&m) || y < 1 || !(1..=31).contains(&d) { return None; }
    if i < bytes.len() {
        if bytes[i] != b' ' && bytes[i] != b'T' { return None; }
        i += 1;
        let ts = &text[i..];
        let tb = ts.as_bytes();
        let mut j = 0usize;
        let mut fields = [0u32; 3];
        let mut nf = 0usize;
        loop {
            let st = j;
            while j < tb.len() && tb[j].is_ascii_digit() { j += 1; }
            if j == st { return None; }
            fields[nf] = ts[st..j].parse().ok()?;
            nf += 1;
            if j == tb.len() { break; }
            if tb[j] != b':' || nf >= 3 { return None; }
            j += 1;
        }
        if nf < 2 || fields[0] > 23 || fields[1] > 59 || (nf == 3 && fields[2] > 60) {
            return None;
        }
    }
    // mktime normalizes overflowing month days (e.g. 2026-02-29 -> 2026-03-01).
    let z = days_from_civil(y as i64, m as i64, 1) + (d as i64 - 1);
    let (ny, nm, nd) = civil_from_days(z);
    Some(LocalDate { year: ny as i32, month: nm as i32, day: nd as i32 })
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'cal --help' for more information.\n");
}

#[derive(Clone, Copy, PartialEq)]
enum ArgKind { None, Required, Optional }

struct LongOpt {
    name: &'static str,
    kind: ArgKind,
    ch: u8,
}

const LONGOPTS: [LongOpt; 16] = [
    LongOpt { name: "one", kind: ArgKind::None, ch: b'1' },
    LongOpt { name: "three", kind: ArgKind::None, ch: b'3' },
    LongOpt { name: "sunday", kind: ArgKind::None, ch: b's' },
    LongOpt { name: "monday", kind: ArgKind::None, ch: b'm' },
    LongOpt { name: "julian", kind: ArgKind::None, ch: b'j' },
    LongOpt { name: "months", kind: ArgKind::Required, ch: b'n' },
    LongOpt { name: "span", kind: ArgKind::None, ch: b'S' },
    LongOpt { name: "year", kind: ArgKind::None, ch: b'y' },
    LongOpt { name: "week", kind: ArgKind::Optional, ch: b'w' },
    LongOpt { name: "color", kind: ArgKind::Optional, ch: 1 },
    LongOpt { name: "reform", kind: ArgKind::Required, ch: 2 },
    LongOpt { name: "iso", kind: ArgKind::None, ch: 3 },
    LongOpt { name: "version", kind: ArgKind::None, ch: b'V' },
    LongOpt { name: "twelve", kind: ArgKind::None, ch: b'Y' },
    LongOpt { name: "help", kind: ArgKind::None, ch: b'h' },
    LongOpt { name: "vertical", kind: ArgKind::None, ch: b'v' },
];

pub(super) fn cmd_cal(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut ctl = Ctl::new();
    let mut yflag = false;
    let mut yflag_twelve = false;
    let mut colormode: u8 = 0; // 0 undef/default auto, 1 auto, 2 never, 3 always
    let mut excl_mask: u8 = 0; // bit0 Y, bit1 n, bit2 y
    let mut exit_ok = false;
    let mut operands: [[u8; 128]; 4] = [[0u8; 128]; 4];
    let mut oplens = [0usize; 4];
    let mut nops = 0usize;
    let mut k = 1usize;
    let mut opts_done = false;

    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let (name, eq_val) = match body.iter().position(|&c| c == b'=') {
                Some(p) => (&body[..p], Some(&body[p + 1..])),
                None => (body, None),
            };
            let mut exact: Option<usize> = None;
            let mut matches: [usize; LONGOPTS.len()] = [0; LONGOPTS.len()];
            let mut nm = 0usize;
            for (idx, o) in LONGOPTS.iter().enumerate() {
                let on = o.name.as_bytes();
                if on == name {
                    exact = Some(idx);
                    break;
                }
                if on.len() > name.len() && &on[..name.len()] == name {
                    matches[nm] = idx;
                    nm += 1;
                }
            }
            let sel = if let Some(e) = exact {
                e
            } else if nm == 1 {
                matches[0]
            } else if nm == 0 {
                let mut msg = [0u8; 160];
                let mut ml = 0usize;
                for &c in b"cal: unrecognized option '--" { msg[ml] = c; ml += 1; }
                for &c in body { if ml < msg.len() { msg[ml] = c; ml += 1; } }
                for &c in b"'" { msg[ml] = c; ml += 1; }
                msg[ml] = b'\n'; ml += 1;
                putb(out, &msg[..ml]);
                try_help(out);
                return 1;
            } else {
                puts(out, "cal: option '--");
                putb(out, body);
                puts(out, "' is ambiguous; possibilities:");
                for &idx in &matches[..nm] {
                    puts(out, " '--");
                    puts(out, LONGOPTS[idx].name);
                    puts(out, "'");
                }
                puts(out, "\n");
                try_help(out);
                return 1;
            };
            let o = &LONGOPTS[sel];
            let arg: Option<&[u8]> = match o.kind {
                ArgKind::None => {
                    if eq_val.is_some() {
                        puts(out, "cal: option '--");
                        puts(out, o.name);
                        puts(out, "' doesn't allow an argument\n");
                        try_help(out);
                        return 1;
                    }
                    None
                }
                ArgKind::Optional => eq_val,
                ArgKind::Required => {
                    if let Some(v) = eq_val {
                        Some(v)
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        Some(cmd.argv[k])
                    } else {
                        puts(out, "cal: option '--");
                        puts(out, o.name);
                        puts(out, "' requires an argument\n");
                        try_help(out);
                        return 1;
                    }
                }
            };
            let rc = apply_option(o.ch, arg, out, &mut ctl, &mut yflag, &mut yflag_twelve,
                                   &mut colormode, &mut excl_mask, &mut exit_ok);
            if exit_ok { return 0; }
            if rc != 0 { return rc; }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut p = 1usize;
            while p < a.len() {
                let ch = a[p];
                p += 1;
                let arg: Option<&[u8]> = if ch == b'n' {
                    if p < a.len() {
                        let v = &a[p..];
                        p = a.len();
                        Some(v)
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        Some(cmd.argv[k])
                    } else {
                        puts(out, "cal: option requires an argument -- 'n'\n");
                        try_help(out);
                        return 1;
                    }
                } else {
                    None
                };
                if ch != b'1' && ch != b'3' && ch != b's' && ch != b'm'
                    && ch != b'j' && ch != b'n' && ch != b'S' && ch != b'y'
                    && ch != b'Y' && ch != b'w' && ch != b'v' && ch != b'V'
                    && ch != b'h'
                {
                    puts(out, "cal: invalid option -- '");
                    putb(out, &[ch]);
                    puts(out, "'\n");
                    try_help(out);
                    return 1;
                }
                let rc = apply_option(ch, arg, out, &mut ctl, &mut yflag, &mut yflag_twelve,
                                       &mut colormode, &mut excl_mask, &mut exit_ok);
                if exit_ok { return 0; }
                if rc != 0 { return rc; }
                if ch == b'n' { break; }
            }
            k += 1;
            continue;
        }
        if nops < operands.len() && a.len() <= 128 {
            operands[nops][..a.len()].copy_from_slice(a);
            oplens[nops] = a.len();
        }
        nops += 1;
        k += 1;
    }

    if ctl.weektype != 0 {
        let modebit = if ctl.weekstart == MONDAY { WNUM_ISO } else { WNUM_US };
        ctl.weektype = (ctl.req_week as u16 & 0xff) | modebit;
    }
    if ctl.weektype != 0 {
        ctl.week_width = ctl.day_width * 7 + 3 - 1;
    } else {
        ctl.week_width = ctl.day_width * 7 - 1;
    }

    let now = sys::localtime();
    let today: Option<LocalDate> = now.map(|t| LocalDate { year: t.year as i32, month: t.month as i32, day: t.day as i32 });

    let mut req_raw_day = 0i32;
    let mut auto_year_view = false;

    if nops == 1 {
        let op = &operands[0][..oplens[0]];
        if !is_digits(op) {
            if let Some(ts) = parse_timestamp(op, today) {
                ctl.req_month = ts.month;
                ctl.req_year = ts.year;
                ctl.req_day = day_in_year(&ctl, ts.day, ts.month, ts.year);
            } else {
                let m = monthname_to_number(op);
                if m <= 0 {
                    puts(out, "cal: failed to parse timestamp or unknown month name: ");
                    putb(out, op);
                    puts(out, "\n");
                    return 1;
                }
                ctl.req_month = m;
                if let Some(t) = &today {
                    ctl.req_year = t.year;
                    ctl.req_day = day_in_year(&ctl, t.day, t.month, t.year);
                } else {
                    puts(out, "cal: RTC unavailable\n");
                    return 1;
                }
            }
        } else {
            let y = match parse_i32_arg(op) {
                Some(v) => v,
                None => {
                    puts(out, "cal: illegal year value: '");
                    putb(out, op);
                    puts(out, "'\n");
                    return 1;
                }
            };
            if y < 1 {
                puts(out, "cal: illegal year value: use positive integer\n");
                return 1;
            }
            if y == i32::MAX {
                puts(out, "cal: illegal year value\n");
                return 1;
            }
            ctl.req_year = y;
            if let Some(t) = &today {
                if y == t.year {
                    ctl.req_day = day_in_year(&ctl, t.day, t.month, t.year);
                }
            }
            if ctl.req_month == 0 && ctl.req_week == 0 {
                ctl.req_month = today.as_ref().map(|t| t.month).unwrap_or(12);
                if ctl.num_months == 0 {
                    auto_year_view = true;
                }
            }
        }
    } else if nops == 2 || nops == 3 {
        let mut idx = 0usize;
        if nops == 3 {
            let op = &operands[idx][..oplens[idx]];
            idx += 1;
            let d = match parse_i32_arg(op) {
                Some(v) => v,
                None => {
                    puts(out, "cal: illegal day value: '");
                    putb(out, op);
                    puts(out, "'\n");
                    return 1;
                }
            };
            if !(1..=31).contains(&d) {
                puts(out, "cal: illegal day value: use 1-31\n");
                return 1;
            }
            req_raw_day = d;
        }
        let mop = &operands[idx][..oplens[idx]];
        idx += 1;
        let m = if mop.first().map_or(false, |c| c.is_ascii_digit()) {
            match parse_i32_arg(mop) {
                Some(v) => v,
                None => {
                    puts(out, "cal: illegal month value: use 1-12: '");
                    putb(out, mop);
                    puts(out, "'\n");
                    return 1;
                }
            }
        } else {
            let v = monthname_to_number(mop);
            if v < 0 {
                puts(out, "cal: unknown month name: ");
                putb(out, mop);
                puts(out, "\n");
                return 1;
            }
            v
        };
        if !(1..=12).contains(&m) {
            puts(out, "cal: illegal month value: use 1-12\n");
            return 1;
        }
        ctl.req_month = m;
        let yop = &operands[idx][..oplens[idx]];
        let y = match parse_i32_arg(yop) {
            Some(v) => v,
            None => {
                puts(out, "cal: illegal year value: '");
                putb(out, yop);
                puts(out, "'\n");
                return 1;
            }
        };
        if y < 1 {
            puts(out, "cal: illegal year value: use positive integer\n");
            return 1;
        }
        if y == i32::MAX {
            puts(out, "cal: illegal year value\n");
            return 1;
        }
        ctl.req_year = y;
        if req_raw_day != 0 {
            let dm = DAYS_IN_MONTH[leap_year(&ctl, y)][m as usize];
            if req_raw_day > dm {
                puts(out, "cal: illegal day value: use 1-");
                put_uint(out, dm as u32);
                puts(out, "\n");
                return 1;
            }
            ctl.req_day = day_in_year(&ctl, req_raw_day, m, y);
        } else if let Some(t) = &today {
            if t.year == y {
                ctl.req_day = day_in_year(&ctl, t.day, t.month, t.year);
            }
        }
        if ctl.req_month == 0 && ctl.req_week == 0 {
            ctl.req_month = today.as_ref().map(|t| t.month).unwrap_or(12);
            if ctl.num_months == 0 {
                auto_year_view = true;
            }
        }
    } else if nops == 0 {
        let Some(t) = &today else {
            puts(out, "cal: RTC unavailable\n");
            return 1;
        };
        ctl.req_year = t.year;
        ctl.req_month = t.month;
        ctl.req_day = day_in_year(&ctl, t.day, t.month, t.year);
    } else {
        puts(out, "cal: bad usage\n");
        try_help(out);
        return 1;
    }

    if ctl.req_week > 0 {
        let yday = week_to_day(&ctl);
        if yday < 1 {
            puts(out, "cal: illegal week value: year ");
            put_i32(out, ctl.req_year);
            puts(out, " doesn't have week ");
            put_i32(out, ctl.req_week);
            puts(out, "\n");
            return 1;
        }
        let mut yy = yday;
        let leap = leap_year(&ctl, ctl.req_year);
        let mut m = 1i32;
        while m <= 12 && yy > DAYS_IN_MONTH[leap][m as usize] {
            yy -= DAYS_IN_MONTH[leap][m as usize];
            m += 1;
        }
        if m > 12 && ctl.weektype & WNUM_ISO != 0 {
            let prev = week_number(&ctl, 31, 12, ctl.req_year - 1);
            if ctl.req_week != prev {
                puts(out, "cal: illegal week value: year ");
                put_i32(out, ctl.req_year);
                puts(out, " doesn't have week ");
                put_i32(out, ctl.req_week);
                puts(out, "\n");
                return 1;
            }
        }
        if ctl.req_month == 0 {
            ctl.req_month = if m > 12 { 1 } else { m };
        }
    }

    // headers_init() check for month-name + year width.
    let ylen = year_str_len(ctl.req_year);
    for i in 0..12 {
        if ctl.week_width < MONTH_NAMES[i].len() + ylen {
            ctl.header_hint = true;
        }
    }

    ctl.highlight = match colormode {
        2 => false,
        3 => true,
        _ => out.is_tty(),
    };
    if !ctl.highlight {
        ctl.req_day = 0;
        ctl.week_mark = 0;
    } else {
        ctl.week_mark = (ctl.weektype & 0xff) as u16;
    }

    let yview = yflag || auto_year_view;
    let yview_twelve = yflag_twelve;
    if yview || yview_twelve {
        ctl.gutter_width = 3;
        if ctl.num_months == 0 {
            ctl.num_months = 12;
        }
        if yview {
            ctl.start_month = 1;
            ctl.header_year = true;
        }
    }
    if ctl.vertical {
        ctl.gutter_width = 1;
    }
    if ctl.num_months > 1 && ctl.months_in_row == 0 {
        ctl.months_in_row = 3;
    } else if ctl.months_in_row == 0 {
        ctl.months_in_row = 1;
    }
    if ctl.num_months == 0 {
        ctl.num_months = 1;
    }
    if yview || yview_twelve {
        // `cal -Y`/`-y` sets header_hint through the same headers_init check;
        // month+year are never split for English names in a 20-column month.
        yearly(&mut ctl, out);
    } else {
        monthly(&mut ctl, out);
    }
    0
}

fn apply_option(
    ch: u8,
    arg: Option<&[u8]>,
    out: &mut dyn Sink,
    ctl: &mut Ctl,
    yflag: &mut bool,
    yflag_twelve: &mut bool,
    colormode: &mut u8,
    excl_mask: &mut u8,
    exit_ok: &mut bool,
) -> i32 {
    let mut check_excl = |bit: u8, msg_opts: &str| -> i32 {
        if *excl_mask != 0 && (*excl_mask & bit) == 0 {
            puts(out, "cal: mutually exclusive arguments:");
            puts(out, msg_opts);
            puts(out, "\n");
            return 1;
        }
        *excl_mask |= bit;
        0
    };
    match ch {
        b'1' => ctl.num_months = 1,
        b'3' => { ctl.num_months = 3; ctl.span_months = true; }
        b's' => ctl.weekstart = SUNDAY,
        b'm' => ctl.weekstart = MONDAY,
        b'j' => { ctl.julian = true; ctl.day_width = 4; }
        b'y' => {
            let rc = check_excl(4, " --twelve --months --year");
            if rc != 0 { return rc; }
            *yflag = true;
        }
        b'Y' => {
            let rc = check_excl(1, " --twelve --months --year");
            if rc != 0 { return rc; }
            *yflag_twelve = true;
        }
        b'n' => {
            let rc = check_excl(2, " --twelve --months --year");
            if rc != 0 { return rc; }
            let v = arg.unwrap_or(b"");
            match parse_u32_arg(v) {
                Some(n) => ctl.num_months = n,
                None => {
                    puts(out, "cal: invalid month argument: '");
                    putb(out, v);
                    puts(out, "'\n");
                    return 1;
                }
            }
        }
        b'S' => ctl.span_months = true,
        b'w' => {
            if let Some(v) = arg {
                match parse_i32_arg(v) {
                    Some(n) => {
                        if !(1..=54).contains(&n) {
                            puts(out, "cal: illegal week value: use 1-54\n");
                            return 1;
                        }
                        ctl.req_week = n;
                    }
                    None => {
                        puts(out, "cal: invalid week argument: '");
                        putb(out, v);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
            ctl.weektype = WNUM_US;
        }
        1 => { // --color[=when]
            let v = arg.unwrap_or(b"auto");
            if eq_ignore_case(v, b"auto") { *colormode = 1; }
            else if eq_ignore_case(v, b"never") { *colormode = 2; }
            else if eq_ignore_case(v, b"always") { *colormode = 3; }
            else {
                puts(out, "cal: unsupported color mode: '");
                putb(out, v);
                puts(out, "'\n");
                return 1;
            }
        }
        2 => { // --reform
            let v = arg.unwrap_or(b"");
            if eq_ignore_case(v, b"1752") { ctl.reform_year = 1752; }
            else if eq_ignore_case(v, b"gregorian") || eq_ignore_case(v, b"iso") { ctl.reform_year = i32::MIN; }
            else if eq_ignore_case(v, b"julian") { ctl.reform_year = i32::MAX; }
            else {
                puts(out, "cal: invalid --reform value: '");
                putb(out, v);
                puts(out, "'\n");
                return 1;
            }
        }
        3 => { // --iso
            ctl.reform_year = i32::MIN;
        }
        b'v' => ctl.vertical = true,
        b'V' => {
            puts(out, VERSION);
            *exit_ok = true;
        }
        b'h' => {
            puts(out, CAL_HELP);
            *exit_ok = true;
        }
        _ => return 1,
    }
    0
}
