//! `uptime`: tell how long the system has been running.
//!
//! Novus nsh has one interactive session (`USER`), and the kernel's sysinfo
//! service reports uptime in 10 ms ticks (`sinfo::Stats::uptime / 100`).
//! This builtin follows procps-ng 3.3.17's option grammar, help text and
//! output shape. Load average is not tracked by the Novus scheduler, so the
//! three load figures are rendered as 0.00 placeholders and documented as a
//! boundary in the batch notes.

use super::{Cmd, Sink, Shell, Stdin};
use crate::sinfo;

const UPTIME_HELP: &str = r#"
Usage:
 uptime [options]

Options:
 -p, --pretty   show uptime in pretty format
 -h, --help     display this help and exit
 -s, --since    system up since
 -V, --version  output version information and exit

For more details see uptime(1).
"#;
const UPTIME_TRY_HELP: &[u8] = UPTIME_HELP.as_bytes();
const LONG_OPTS: [(&[u8], u8); 4] = [
    (b"pretty", 1),
    (b"help", 2),
    (b"since", 3),
    (b"version", 4),
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn put_dec(out: &mut dyn Sink, mut v: u64) {
    let mut buf = [0u8; 20];
    let mut n = 0usize;
    loop {
        buf[n] = b'0' + (v % 10) as u8;
        n += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    while n > 0 {
        n -= 1;
        out.write(&buf[n..n + 1]);
    }
}

fn put_2dig(out: &mut dyn Sink, v: u64) {
    if v < 10 {
        out.write(b"0");
    }
    put_dec(out, v);
}

fn is_leap(y: i64) -> bool {
    (y % 4 == 0 && y % 100 != 0) || y % 400 == 0
}

fn days_in_month(y: i64, m: u32) -> u32 {
    match m {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 => if is_leap(y) { 29 } else { 28 },
        _ => 0,
    }
}

fn days_from_civil(y: i64, m: u32, d: u32) -> i64 {
    let y = if m <= 2 { y - 1 } else { y };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = ((m + 9) % 12) as i64;
    let doy = (153 * mp + 2) / 5 + d as i64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    (if m <= 2 { y + 1 } else { y }, m, d)
}

fn uptime_seconds(shell: &Shell) -> u64 {
    let port = if shell.sys_port != 0 {
        shell.sys_port
    } else {
        crate::ipc::lookup(sinfo::PORT_NAME).unwrap_or(0)
    };
    if port == 0 {
        return 0;
    }
    match sinfo::stats(port) {
        Some(st) => st.uptime / 100,
        None => 0,
    }
}

fn print_pretty(out: &mut dyn Sink, secs: u64) {
    let days = secs / 86400;
    let hours = (secs % 86400) / 3600;
    let mins = (secs % 3600) / 60;
    puts(out, "up ");
    let mut any = false;
    if days > 0 {
        put_dec(out, days);
        puts(out, if days == 1 { " day" } else { " days" });
        any = true;
    }
    if hours > 0 {
        if any {
            puts(out, ", ");
        }
        put_dec(out, hours);
        puts(out, if hours == 1 { " hour" } else { " hours" });
        any = true;
    }
    if mins > 0 || !any {
        if any {
            puts(out, ", ");
        }
        if !any {
            /* GNU uptime -p prints "0 minutes" for the first minute. */
            put_dec(out, mins);
            puts(out, " minutes");
        } else {
            put_dec(out, mins);
            puts(out, if mins == 1 { " minute" } else { " minutes" });
        }
    }
    out.write(b"\n");
}

fn print_since(out: &mut dyn Sink, now: &crate::sys::LocalTime, secs: u64) {
    let local = days_from_civil(now.year as i64, now.month as u32, now.day as u32) * 86400
        + now.hour as i64 * 3600
        + now.minute as i64 * 60
        + now.second as i64;
    let then = local - secs as i64;
    let days = then.div_euclid(86400);
    let rem = then.rem_euclid(86400) as u64;
    let (y, m, d) = civil_from_days(days);
    put_dec(out, y.unsigned_abs());
    out.write(b"-");
    put_2dig(out, m as u64);
    out.write(b"-");
    put_2dig(out, d as u64);
    out.write(b" ");
    put_2dig(out, rem / 3600);
    out.write(b":");
    put_2dig(out, (rem % 3600) / 60);
    out.write(b":");
    put_2dig(out, rem % 60);
    out.write(b"\n");
}

fn print_default(out: &mut dyn Sink, now: &crate::sys::LocalTime, secs: u64) {
    out.write(b" ");
    put_2dig(out, now.hour as u64);
    out.write(b":");
    put_2dig(out, now.minute as u64);
    out.write(b":");
    put_2dig(out, now.second as u64);
    puts(out, " up ");
    let days = secs / 86400;
    let hours = (secs % 86400) / 3600;
    let mins = (secs % 3600) / 60;
    if days > 0 {
        put_dec(out, days);
        puts(out, if days == 1 { " day, " } else { " days, " });
        if hours < 10 {
            out.write(b" ");
        }
        put_dec(out, hours);
        out.write(b":");
        put_2dig(out, mins);
    } else if hours > 0 {
        if hours < 10 {
            out.write(b" ");
        }
        put_dec(out, hours);
        out.write(b":");
        put_2dig(out, mins);
    } else {
        put_dec(out, mins);
        puts(out, " min");
    }
    puts(out, ",  1 user,  load average: 0.00, 0.00, 0.00\n");
}

pub(super) fn cmd_uptime(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut pretty = false;
    let mut since = false;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let mut exact: Option<u8> = None;
            let mut hit: Option<u8> = None;
            let mut count = 0usize;
            let mut ti = 0usize;
            while ti < LONG_OPTS.len() {
                let (name, id) = LONG_OPTS[ti];
                if name.starts_with(key) {
                    count += 1;
                    if hit.is_none() {
                        hit = Some(id);
                    }
                    if name.len() == key.len() {
                        exact = Some(id);
                    }
                }
                ti += 1;
            }
            if count == 0 {
                puts(out, "uptime: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(UPTIME_TRY_HELP);
                return 1;
            }
            if count > 1 && exact.is_none() {
                puts(out, "uptime: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--pretty' '--help' '--since' '--version'\n");
                out.write(UPTIME_TRY_HELP);
                return 1;
            }
            let id = exact.or(hit).unwrap();
            let canon: &[u8] = match id {
                1 => b"pretty",
                2 => b"help",
                3 => b"since",
                _ => b"version",
            };
            if eq_at.is_some() {
                puts(out, "uptime: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\n");
                out.write(UPTIME_TRY_HELP);
                return 1;
            }
            match id {
                1 => pretty = true,
                2 => {
                    out.write(UPTIME_TRY_HELP);
                    return 0;
                }
                3 => since = true,
                _ => {
                    puts(out, "uptime (Novus OS nsh) 1.0\n");
                    return 0;
                }
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'p' => pretty = true,
                    b'h' => {
                        out.write(UPTIME_TRY_HELP);
                        return 0;
                    }
                    b's' => since = true,
                    b'V' => {
                        puts(out, "uptime (Novus OS nsh) 1.0\n");
                        return 0;
                    }
                    ch => {
                        puts(out, "uptime: invalid option -- '");
                        putc(out, ch);
                        puts(out, "'\n");
                        out.write(UPTIME_TRY_HELP);
                        return 1;
                    }
                }
                j += 1;
            }
            k += 1;
            continue;
        }
        /* procps uptime takes no operands: it prints the help text and fails. */
        out.write(UPTIME_TRY_HELP);
        return 1;
    }
    let Some(now) = crate::sys::localtime() else {
        puts(out, "uptime: RTC unavailable\n");
        return 1;
    };
    let secs = uptime_seconds(shell);
    if since {
        print_since(out, &now, secs);
        return 0;
    }
    if pretty {
        print_pretty(out, secs);
        return 0;
    }
    print_default(out, &now, secs);
    0
}
