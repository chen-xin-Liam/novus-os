//! Time-zone arguments, shared by the shell's `tz` command and `date`.
//!
//! The kernel shifts the clock display by `hours * 3600` and accepts
//! -14..+14 (`RTC_TZ_MAX` in kernel/rtc.c). The userland surface used to be
//! narrower than the kernel: `sys::tz_set` took a `u64`, so a west-of-UTC zone
//! could not be named at all, the `tz` builtin only accepted the literals "0"
//! and "8", and the label printed beside the time answered "UTC" for every
//! offset but +8 - `date` under a +5 zone showed a shifted time next to a
//! "UTC" that said it had not been shifted.
//!
//! The rules live here, not in shell/cmds.rs, so the host test in
//! scripts/tz-selftest.rs can drive the exact code the shipped shell runs.

/// Largest offset the kernel will apply, in whole hours (RTC_TZ_MAX).
pub const TZ_MAX: i64 = 14;

/// Parse one `tz set` argument into an offset in whole hours.
///
/// Accepted: "UTC", "UTC+8", "UTC-3", "+5", "-05", "8", "0". The prefix is
/// case-insensitive. A minute component ("UTC+5:30") is refused rather than
/// rounded down: the clock model has one integer hour to put it in, and a
/// silently rounded zone is a wrong clock the user did not ask for.
pub fn parse_hours(arg: &[u8]) -> Option<i64> {
    let mut b = arg;
    let mut had_prefix = false;

    if b.len() >= 3 && b[..3].eq_ignore_ascii_case(b"utc") {
        b = &b[3..];
        had_prefix = true;
    }
    if had_prefix && b.is_empty() {
        return Some(0); /* "UTC" */
    }
    let mut neg = false;

    if let Some((&first, rest)) = b.split_first() {
        if first == b'+' || first == b'-' {
            neg = first == b'-';
            b = rest;
        }
    }
    /* At most two digits: "+008" and "12" (inside the range) are different
     * widths on purpose, and a three-digit field is never a legal offset. */
    if b.is_empty() || b.len() > 2 || !b.iter().all(|c| c.is_ascii_digit()) {
        return None;
    }
    let mut hours: i64 = 0;

    for &c in b {
        hours = hours * 10 + (c - b'0') as i64;
    }
    if hours > TZ_MAX {
        return None;
    }
    Some(if neg { -hours } else { hours })
}

/// Render an offset as "UTC+08:00" / "UTC-03:00" / "UTC+00:00".
///
/// Returns the length written, or `None` when `out` cannot hold nine bytes or
/// when `hours` is outside the range the kernel applies (see [`TZ_MAX`]).
///
/// The label has room for exactly two digits. Anything wider therefore has no
/// label at all, and used to be spelled out of the digit arithmetic instead:
/// 15 printed "UTC+15:00" (a zone the kernel refuses), 100 printed a colon
/// where the tens digit belongs ("UTC+:0:00") and 255 printed "UTC+I5:00".
/// A made-up zone is worse than no zone - the caller draws its own "unknown"
/// for `None` - so the range is checked before anything is written.
pub fn format_hours(hours: i64, out: &mut [u8]) -> Option<usize> {
    if out.len() < 9 || hours < -TZ_MAX || hours > TZ_MAX {
        return None;
    }
    let neg = hours < 0;
    let mag = if neg { -hours } else { hours } as u64;

    out[0] = b'U';
    out[1] = b'T';
    out[2] = b'C';
    out[3] = if neg { b'-' } else { b'+' };
    out[4] = b'0' + (mag / 10) as u8;
    out[5] = b'0' + (mag % 10) as u8;
    out[6] = b':';
    out[7] = b'0';
    out[8] = b'0';
    Some(9)
}
