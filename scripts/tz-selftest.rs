//! Host-side regression test for the time-zone argument and label rules.
//!
//! The rules live in apps/src/tzfmt.rs and are shared with `nsh`'s `tz` builtin
//! and `date`, so this compiles that exact file with the host rustc. Before
//! this, the userland surface was narrower than the kernel: `sys::tz_set` took
//! a u64 (so a west-of-UTC zone arrived as ~2^64 and the kernel's range check
//! refused it), `tz set` only accepted the literals "0" and "8", and the label
//! answered "UTC" for every offset but +8 - a +5 clock printed its time beside
//! a tag that said the display had not been shifted.

#[path = "../apps/src/tzfmt.rs"]
mod tzfmt;

use tzfmt::{format_hours, parse_hours};

struct Runner {
    checks: u32,
    failures: u32,
}

impl Runner {
    fn new() -> Self {
        Runner { checks: 0, failures: 0 }
    }

    fn parse(&mut self, name: &str, arg: &[u8], want: Option<i64>) {
        self.checks += 1;
        let got = parse_hours(arg);

        if got != want {
            self.failures += 1;
            println!("FAIL parse {name}: {:?} -> {:?}, want {:?}",
                     core::str::from_utf8(arg).unwrap_or("?"), got, want);
        }
    }

    fn format(&mut self, name: &str, hours: i64, want: &str) {
        self.checks += 1;
        let mut buf = [0u8; 16];
        let got = format_hours(hours, &mut buf)
            .map(|n| core::str::from_utf8(&buf[..n]).unwrap_or("?"));

        if got != Some(want) {
            self.failures += 1;
            println!("FAIL format {name}: {hours} -> {got:?}, want {want:?}");
        }
    }

    /// A value with no label at all. The two-digit field cannot hold it, so
    /// the only honest answer is `None`.
    fn no_format(&mut self, name: &str, hours: i64) {
        self.checks += 1;
        let mut buf = [0u8; 16];

        if format_hours(hours, &mut buf).is_some() {
            self.failures += 1;
            println!("FAIL no-format {name}: {hours} still produced a label");
        }
    }

    fn ok(&mut self, name: &str, cond: bool) {
        self.checks += 1;
        if !cond {
            self.failures += 1;
            println!("FAIL {name}");
        }
    }
}

/// What the shell used to answer, kept so the old lie is pinned by a test and
/// not just by the comment above.
fn old_tz_name(hours: i64) -> &'static str {
    if hours == 8 { "UTC+8" } else { "UTC" }
}

/// The formatting the shipped build used for any integer: two digits taken
/// straight from the magnitude. Kept verbatim so the test records the defect
/// itself rather than only the refusal that replaced it.
fn old_format(hours: i64) -> String {
    let neg = hours < 0;
    let mag = if neg { -hours } else { hours } as u64;
    let mut out = *b"UTC+00:00";

    out[3] = if neg { b'-' } else { b'+' };
    out[4] = b'0' + (mag / 10) as u8;
    out[5] = b'0' + (mag % 10) as u8;
    core::str::from_utf8(&out).unwrap_or("?").to_string()
}

fn main() {
    let mut r = Runner::new();

    /* The two shapes that already worked must keep working. */
    r.parse("utc0", b"0", Some(0));
    r.parse("utc8", b"8", Some(8));
    r.parse("prefix8", b"UTC+8", Some(8));
    r.parse("bare-utc", b"UTC", Some(0));
    r.parse("lower-utc", b"utc", Some(0));
    r.parse("lower-prefix", b"utc-3", Some(-3));

    /* West of UTC: unreachable before, because the syscall argument was u64. */
    r.parse("west", b"UTC-3", Some(-3));
    r.parse("west-short", b"-3", Some(-3));
    r.parse("west-zero-pad", b"-05", Some(-5));
    r.parse("west-max", b"-14", Some(-14));
    r.parse("east-max", b"14", Some(14));
    r.parse("east-pad", b"+05", Some(5));
    r.parse("neg-zero", b"-0", Some(0));

    /* Refusals: out of range, malformed, or a minute component the one-hour
     * clock model cannot hold. Rounding it would be a wrong clock. */
    r.parse("too-far-east", b"15", None);
    r.parse("too-far-west", b"-15", None);
    r.parse("prefixed-range", b"UTC+15", None);
    r.parse("empty", b"", None);
    r.parse("plus-only", b"+", None);
    r.parse("minus-only", b"-", None);
    r.parse("words", b"Beijing", None);
    r.parse("minutes", b"UTC+5:30", None);
    r.parse("colon", b"5:30", None);
    r.parse("three-digits", b"+008", None);
    r.parse("inner-space", b"1 2", None);

    /* Labels follow the actual offset instead of a two-entry table. */
    r.format("zero", 0, "UTC+00:00");
    r.format("east8", 8, "UTC+08:00");
    r.format("east5", 5, "UTC+05:00");
    r.format("west3", -3, "UTC-03:00");
    r.format("west-pad", -5, "UTC-05:00");
    r.format("east-max", 14, "UTC+14:00");
    r.format("west-max", -14, "UTC-14:00");

    /* Beyond the kernel's range there is no label: the format reserves two
     * digits and the arithmetic below used to spell the magnitude out of
     * them anyway. 15 became "UTC+15:00", 100 became "UTC+:0:00" and 255
     * became "UTC+I5:00" - a zone the user never asked for, painted with the
     * same confidence as a real one. */
    r.no_format("past-east-max", 15);
    r.no_format("past-west-max", -15);
    r.no_format("hundred", 100);
    r.no_format("byte-max", 255);
    /* `-hours` on the most negative value overflows; the range check runs
     * before that negation, so this must be a refusal, not a panic. */
    r.no_format("i64-min", i64::MIN);
    r.ok(
        "old-format-garbage-for-100",
        old_format(100) == "UTC+:0:00",
    );
    r.ok(
        "old-format-garbage-for-255",
        old_format(255) == "UTC+I5:00",
    );

    {
        let mut small = [0u8; 8];
        r.ok("short-buffer-refused", format_hours(8, &mut small).is_none());
    }

    /* Counterexamples: what the shipped build used to print for a zone the
     * kernel had already applied (the kernel has accepted -14..+14 all along,
     * so `tz` was the only thing in the way). */
    r.ok("old-label-lied-for-east5", old_tz_name(5) == "UTC");
    r.ok("old-label-lied-for-west3", old_tz_name(-3) == "UTC");
    r.ok("old-label-knew-only-8", old_tz_name(8) == "UTC+8");

    println!("[TZ-TEST] {} checks, {} failures", r.checks, r.failures);
    if r.failures != 0 {
        std::process::exit(1);
    }
}
