//! `numfmt`: reformat numbers, with SI/IEC scaling, field selection and padding.
//!
//! Numeric values are held in signed fixed-point (six decimal digits) using
//! i128 arithmetic, avoiding floating point drift for typical human-readable
//! sizes.  Supported options cover the common GNU coreutils subset:
//! --to/--from (none, si, iec, iec-i, auto), --to-unit, --from-unit,
//! --round, --suffix, --padding, --grouping, --header, --invalid,
//! --field, -d/--delimiter and -z/--zero-terminated.

use core::cell::UnsafeCell;
use super::{Cmd, Sink, Shell, Stdin};

const NUMFMT_HELP: &str =
    "Usage: numfmt [OPTION]... [NUMBER]...\nReformat NUMBER(s), or the numbers from standard input if none are specified.\n\n      --from=UNIT        auto-scale input numbers to UNITs (none|si|iec|iec-i|auto)\n      --to=UNIT          auto-scale output numbers to UNITs (none|si|iec|iec-i)\n      --from-unit=N      specify the input unit size (default 1)\n      --to-unit=N        specify the output unit size (default 1)\n      --round=METHOD     up|down|from-zero|towards-zero|nearest\n      --suffix=SUFFIX    add SUFFIX to output numbers, accept it on input\n      --padding=N        pad output to N characters (negative left-aligns)\n      --grouping         group integer digits with commas\n      --header[=N]       pass the first N header lines through unchanged\n      --invalid=MODE     abort|fail|warn|ignore\n      --field=FIELDS     replace numbers in these whitespace fields (default 1)\n  -d, --delimiter=X      use X instead of whitespace as field delimiter\n  -z, --zero-terminated  line delimiter is NUL, not newline\n      --help             display this help and exit\n      --version          output version information and exit\n";

const SCALE: i128 = 1_000_000;
const MAX_RANGES: usize = 16;
const LINE_CAP: usize = 8192;

#[derive(Clone, Copy, PartialEq)]
enum UnitMode { None, Si, Iec, IecI, Auto }

#[derive(Clone, Copy, PartialEq)]
enum RoundMode { Up, Down, FromZero, TowardsZero, Nearest }

#[derive(Clone, Copy, PartialEq)]
enum InvalidMode { Abort, Fail, Warn, Ignore }

struct Opts {
    from: UnitMode,
    to: UnitMode,
    from_unit: u128,
    to_unit: u128,
    round: RoundMode,
    suffix: [u8; 16],
    suffix_len: usize,
    padding: i32,
    grouping: bool,
    header: u32,
    invalid: InvalidMode,
    delim: u8,
    delim_set: bool,
    zero_term: bool,
    ranges: [(u32, u32); MAX_RANGES],
    nranges: usize,
    header_done: u32,
    rc: i32,
    stop: bool,
}

struct LineBuf(UnsafeCell<[u8; LINE_CAP]>);
unsafe impl Sync for LineBuf {}
static LINE: LineBuf = LineBuf(UnsafeCell::new([0u8; LINE_CAP]));

fn linebuf() -> &'static mut [u8; LINE_CAP] {
    unsafe { &mut *LINE.0.get() }
}

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }

fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }

fn invalid_number(out: &mut dyn Sink, tok: &[u8], suffix: bool) {
    puts(out, "numfmt: ");
    puts(out, if suffix { "invalid suffix in input: '" } else { "invalid number: '" });
    putb(out, tok);
    puts(out, "'\n");
}

fn parse_unit(s: &[u8]) -> Option<UnitMode> {
    if s == b"none" { Some(UnitMode::None) }
    else if s == b"si" { Some(UnitMode::Si) }
    else if s == b"iec" { Some(UnitMode::Iec) }
    else if s == b"iec-i" { Some(UnitMode::IecI) }
    else if s == b"auto" { Some(UnitMode::Auto) }
    else { None }
}

fn parse_to_unit(s: &[u8]) -> Option<UnitMode> {
    match parse_unit(s) {
        Some(UnitMode::Auto) | None => None,
        Some(u) => Some(u),
    }
}

fn parse_round(s: &[u8]) -> Option<RoundMode> {
    if s == b"up" { Some(RoundMode::Up) }
    else if s == b"down" { Some(RoundMode::Down) }
    else if s == b"from-zero" { Some(RoundMode::FromZero) }
    else if s == b"towards-zero" { Some(RoundMode::TowardsZero) }
    else if s == b"nearest" { Some(RoundMode::Nearest) }
    else { None }
}

fn parse_invalid(s: &[u8]) -> Option<InvalidMode> {
    if s == b"abort" { Some(InvalidMode::Abort) }
    else if s == b"fail" { Some(InvalidMode::Fail) }
    else if s == b"warn" { Some(InvalidMode::Warn) }
    else if s == b"ignore" { Some(InvalidMode::Ignore) }
    else { None }
}

fn parse_u128(s: &[u8]) -> Option<u128> {
    if s.is_empty() { return None; }
    let mut v = 0u128;
    for &c in s {
        if c < b'0' || c > b'9' { return None; }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u128)?;
    }
    Some(v)
}

fn parse_i32(s: &[u8]) -> Option<i32> {
    if s.is_empty() { return None; }
    let mut i = 0usize;
    let neg = if s[0] == b'-' { i = 1; true } else { false };
    if i >= s.len() { return None; }
    let v = parse_u128(&s[i..])?;
    if v > i32::MAX as u128 + if neg { 1 } else { 0 } { return None; }
    if neg { Some(-(v as i64) as i32) } else { Some(v as i32) }
}

/* Parse a comma separated list such as 1,3,5-7 into inclusive ranges. */
/// Field-list parse result: GNU reports a non-numeric range, a zero start
/// and a descending range with three different messages.
const FIELDS_OK: u8 = 0;
const FIELDS_BAD: u8 = 1;
const FIELDS_ZERO: u8 = 2;
const FIELDS_DESC: u8 = 3;

fn parse_fields(s: &[u8], o: &mut Opts) -> u8 {
    o.nranges = 0;
    if s.is_empty() { return FIELDS_ZERO; }
    let mut i = 0usize;
    while i < s.len() {
        let st = i;
        while i < s.len() && s[i] != b',' { i += 1; }
        let part = &s[st..i];
        if part.is_empty() { return FIELDS_BAD; }
        let mut dash = None;
        let mut k = 0usize;
        while k < part.len() {
            if part[k] == b'-' { dash = Some(k); break; }
            if part[k] < b'0' || part[k] > b'9' { return FIELDS_BAD; }
            k += 1;
        }
        /* cut(1) style ranges: N, N-, N-M, -M and the bare dash for all. */
        let (lo, hi) = if let Some(d) = dash {
            let a = if d == 0 {
                1
            } else {
                match parse_u128(&part[..d]) { Some(v) if v <= u32::MAX as u128 => v as u32, _ => return FIELDS_BAD }
            };
            let b = if d + 1 == part.len() {
                u32::MAX
            } else {
                match parse_u128(&part[d + 1..]) { Some(v) if v <= u32::MAX as u128 => v as u32, _ => return FIELDS_BAD }
            };
            if a == 0 || b == 0 { return FIELDS_ZERO; }
            if b < a { return FIELDS_DESC; }
            (a, b)
        } else {
            let a = match parse_u128(part) { Some(v) if v <= u32::MAX as u128 => v as u32, _ => return FIELDS_BAD };
            if a == 0 { return FIELDS_ZERO; }
            (a, a)
        };
        if o.nranges >= MAX_RANGES { return FIELDS_BAD; }
        o.ranges[o.nranges] = (lo, hi);
        o.nranges += 1;
        if i < s.len() { i += 1; }
    }
    FIELDS_OK
}

fn field_selected(o: &Opts, idx: u32) -> bool {
    if o.nranges == 0 { return idx == 1; }
    let mut i = 0usize;
    while i < o.nranges {
        if idx >= o.ranges[i].0 && idx <= o.ranges[i].1 { return true; }
        i += 1;
    }
    false
}

/* Rounding of micro-units to a target precision p decimal places, where
 * one target unit equals 10^(6-p) micro-units. */
fn round_div(v: i128, unit: i128, mode: RoundMode) -> i128 {
    let neg = v < 0;
    let a = if neg { -v } else { v };
    let q = a / unit;
    let r = a % unit;
    let mut res = match mode {
        /* GNU numfmt round methods describe the direction on the real axis,
         * except from-zero, which always rounds away from zero. */
        RoundMode::Up => if neg { q } else if r != 0 { q + 1 } else { q },
        RoundMode::Down => if neg { if r != 0 { q + 1 } else { q } } else { q },
        RoundMode::FromZero => if r != 0 { q + 1 } else { q },
        RoundMode::TowardsZero => q,
        RoundMode::Nearest => if r * 2 >= unit { q + 1 } else { q },
    };
    if neg { res = -res; }
    res
}

/* Round to nearest with ties to even, used by GNU numfmt when no scaling
 * suffix is applied. */
fn round_even(v: i128, unit: i128) -> i128 {
    let neg = v < 0;
    let a = if neg { -v } else { v };
    let q = a / unit;
    let r = a % unit;
    let mut res = q;
    if r * 2 > unit || (r * 2 == unit && (q & 1) != 0) { res = q + 1; }
    if neg { res = -res; }
    res
}

struct NumBuf { buf: [u8; 128], len: usize }

impl NumBuf {
    fn new() -> Self { NumBuf { buf: [0u8; 128], len: 0 } }
    fn push(&mut self, c: u8) {
        if self.len < self.buf.len() { self.buf[self.len] = c; self.len += 1; }
    }
    fn push_u128(&mut self, mut v: u128) {
        let mut tmp = [0u8; 40];
        let mut n = 0usize;
        if v == 0 { self.push(b'0'); return; }
        while v > 0 { tmp[n] = b'0' + (v % 10) as u8; v /= 10; n += 1; }
        while n > 0 { n -= 1; self.push(tmp[n]); }
    }
    fn as_slice(&self) -> &[u8] { &self.buf[..self.len] }
}

/* Format a value scaled to 10^-p units with exactly p decimal places. */
fn format_fixed(out: &mut dyn Sink, rounded: i128, p: u32, grouping: bool, suffix: &[u8], pad: i32, force_neg: bool) {
    let neg = rounded < 0 || force_neg;
    let a = if neg { -rounded } else { rounded };
    let div: i128 = if p == 0 { 1 } else if p == 1 { 10 } else if p == 2 { 100 } else if p == 3 { 1000 } else if p == 4 { 10000 } else if p == 5 { 100000 } else { 1000000 };
    let ip = (a / div) as u128;
    let fp = (a % div) as u128;
    let mut ipbuf = NumBuf::new();
    if grouping && ip >= 1000 {
        let mut digits = [0u8; 40];
        let mut n = 0usize;
        let mut v = ip;
        if v == 0 { digits[0] = b'0'; n = 1; }
        while v > 0 { digits[n] = b'0' + (v % 10) as u8; v /= 10; n += 1; }
        let mut k = n;
        while k > 0 {
            k -= 1;
            ipbuf.push(digits[k]);
            if k > 0 && k % 3 == 0 { ipbuf.push(b','); }
        }
    } else {
        ipbuf.push_u128(ip);
    }
    let mut frac = [0u8; 8];
    let mut fn_ = 0usize;
    if p > 0 {
        let mut v = fp;
        let mut k = p as usize;
        while k > 0 {
            frac[k - 1] = b'0' + (v % 10) as u8;
            v /= 10;
            k -= 1;
        }
        fn_ = p as usize;
    }
    let mut body = [0u8; 128];
    let mut bl = 0usize;
    if neg { body[bl] = b'-'; bl += 1; }
    let mut i = 0usize;
    while i < ipbuf.len { body[bl] = ipbuf.buf[i]; bl += 1; i += 1; }
    if fn_ > 0 {
        body[bl] = b'.'; bl += 1;
        i = 0;
        while i < fn_ { body[bl] = frac[i]; bl += 1; i += 1; }
    }
    i = 0;
    while i < suffix.len() { body[bl] = suffix[i]; bl += 1; i += 1; }
    let w = if pad < 0 { -pad } else { pad } as usize;
    if pad > 0 && bl < w {
        let mut n = w - bl;
        while n > 0 { out.write(b" "); n -= 1; }
        out.write(&body[..bl]);
    } else if pad < 0 && bl < w {
        out.write(&body[..bl]);
        let mut n = w - bl;
        while n > 0 { out.write(b" "); n -= 1; }
    } else {
        out.write(&body[..bl]);
    }
}

fn prefix_factor(mode: UnitMode, idx: usize) -> Option<(u128, &'static [u8])> {
    const SI: [&[u8]; 9] = [b"", b"K", b"M", b"G", b"T", b"P", b"E", b"Z", b"Y"];
    const IEC: [&[u8]; 9] = [b"", b"K", b"M", b"G", b"T", b"P", b"E", b"Z", b"Y"];
    const IECI: [&[u8]; 9] = [b"", b"Ki", b"Mi", b"Gi", b"Ti", b"Pi", b"Ei", b"Zi", b"Yi"];
    let base: u128 = if mode == UnitMode::Si { 1000 } else { 1024 };
    let mut f = 1u128;
    let mut k = 0usize;
    while k < idx { f = f.checked_mul(base)?; k += 1; }
    let names = if mode == UnitMode::Si { &SI } else if mode == UnitMode::Iec { &IEC } else { &IECI };
    Some((f, names[idx]))
}

/* Parse the scale suffix after the digits, GNU-style: uppercase KMGTPEZY,
 * with the extra 'i' only under --from=iec-i/auto. Every rejection carries
 * the byte that stopped the scan so the diagnostic can quote it. */
fn parse_suffix(rest: &[u8], mode: UnitMode) -> Result<(usize, usize), NumErr> {
    if rest.is_empty() { return Ok((0, 0)); }
    /* GNU validates the suffix character first and only then asks whether
     * scaling was enabled, so a non-unit letter reports "invalid suffix"
     * while a real unit without --from reports "rejecting suffix". */
    let idx = match rest[0] {
        b'K' => 1,
        b'M' => 2,
        b'G' => 3,
        b'T' => 4,
        b'P' => 5,
        b'E' => 6,
        b'Z' => 7,
        b'Y' => 8,
        _ => return Err(NumErr::Suffix),
    };
    if mode == UnitMode::None { return Err(NumErr::RejectSuffix); }
    let allow_i = mode == UnitMode::IecI || mode == UnitMode::Auto;
    if rest.len() >= 2 && rest[1] == b'i' {
        if !allow_i { return Err(NumErr::Trail(1)); }
        if rest.len() > 2 { return Err(NumErr::Trail(2)); }
        return Ok((2, idx));
    }
    if mode == UnitMode::IecI { return Err(NumErr::MissingI); }
    if rest.len() > 1 { return Err(NumErr::Trail(1)); }
    Ok((1, idx))
}

struct Parsed {
    micro: i128,
    frac_digits: u32,
    had_prefix: bool,
}

#[derive(Clone, Copy, PartialEq)]
enum NumErr {
    /// No number could be read at all.
    Invalid,
    /// A suffix followed the number but `--from` allows none.
    RejectSuffix,
    /// The text is not a number with an optional scale suffix.
    Suffix,
    /// A valid number and suffix were read, but junk follows at this byte.
    Trail(u32),
    /// `--from=iec-i` needs the trailing 'i' (Ki/Mi/Gi).
    MissingI,
    /// The scaled value does not fit.
    TooLarge,
}

fn parse_number(tok0: &[u8], o: &Opts) -> Result<Parsed, NumErr> {
    let mut tok = tok0;
    /* An explicit --suffix is optional on input; strip it when present. */
    if o.suffix_len > 0 && tok.len() >= o.suffix_len && &tok[tok.len() - o.suffix_len..] == &o.suffix[..o.suffix_len] {
        tok = &tok[..tok.len() - o.suffix_len];
    }
    if tok.is_empty() { return Err(NumErr::Invalid); }
    let mut i = 0usize;
    let mut neg = false;
    if tok[0] == b'-' { neg = true; i = 1; }
    else if tok[0] == b'+' { i = 1; }
    let start_digits = i;
    let mut int_part: u128 = 0;
    let mut overflow = false;
    while i < tok.len() && tok[i] >= b'0' && tok[i] <= b'9' {
        match int_part.checked_mul(10).and_then(|v| v.checked_add((tok[i] - b'0') as u128)) {
            Some(v) => int_part = v,
            None => overflow = true,
        }
        i += 1;
    }
    let had_int = i > start_digits;
    let mut frac: u128 = 0;
    let mut frac_digits: u32 = 0;
    let mut had_frac = false;
    let mut written_frac: u32 = 0;
    if i < tok.len() && tok[i] == b'.' {
        i += 1;
        let fst = i;
        while i < tok.len() && tok[i] >= b'0' && tok[i] <= b'9' {
            written_frac += 1;
            if frac_digits < 6 {
                frac = frac * 10 + (tok[i] - b'0') as u128;
                frac_digits += 1;
            }
            i += 1;
        }
        had_frac = i > fst;
    }
    if !had_int && !had_frac {
        /* If there is a digit-ish body followed by junk, report a suffix error. */
        let mut any_digit = false;
        for &c in tok0 { if c >= b'0' && c <= b'9' { any_digit = true; break; } }
        return Err(if any_digit { NumErr::Suffix } else { NumErr::Invalid });
    }
    if overflow { return Err(NumErr::TooLarge); }
    let rest = &tok[i..];
    let (consumed, pidx) = match parse_suffix(rest, o.from) {
        Ok(v) => v,
        Err(NumErr::Trail(off)) => return Err(NumErr::Trail((i + off as usize) as u32)),
        Err(e) => return Err(e),
    };
    if consumed != rest.len() { return Err(NumErr::Suffix); }
    let mut frac_scaled = frac;
    while frac_digits < 6 { frac_scaled *= 10; frac_digits += 1; }
    let mut micro = match int_part.checked_mul(SCALE as u128).and_then(|v| v.checked_add(frac_scaled)) {
        Some(v) if v <= i128::MAX as u128 => v as i128,
        _ => return Err(NumErr::TooLarge),
    };
    if pidx > 0 {
        let factor = if o.from == UnitMode::Auto {
            if consumed == 2 { prefix_factor(UnitMode::IecI, pidx).map(|(f, _)| f).unwrap_or(1) }
            else { prefix_factor(UnitMode::Si, pidx).map(|(f, _)| f).unwrap_or(1) }
        } else if o.from == UnitMode::Si {
            prefix_factor(UnitMode::Si, pidx).map(|(f, _)| f).unwrap_or(1)
        } else {
            prefix_factor(UnitMode::IecI, pidx).map(|(f, _)| f).unwrap_or(1)
        };
        micro = match micro.checked_mul(factor as i128) {
            Some(v) => v,
            None => return Err(NumErr::TooLarge),
        };
    }
    if o.from_unit != 1 {
        micro = match micro.checked_mul(o.from_unit as i128) {
            Some(v) => v,
            None => return Err(NumErr::TooLarge),
        };
    }
    if neg { micro = -micro; }
    Ok(Parsed { micro, frac_digits: written_frac, had_prefix: pidx > 0 })
}

/* GNU numfmt's simple_strtod_fatal() wording, one branch per error kind:
 * a rejected suffix suggests --from, a suffix that starts after a valid
 * number is quoted separately, and an iec-i input without its 'i' says so. */
fn report_err(out: &mut dyn Sink, tok: &[u8], e: NumErr, warn: bool) {
    puts(out, "numfmt: ");
    if warn { puts(out, "warning: "); }
    match e {
        NumErr::Invalid => {
            puts(out, "invalid number: '");
            putb(out, tok);
            puts(out, "'\n");
        }
        NumErr::RejectSuffix => {
            puts(out, "rejecting suffix in input: '");
            putb(out, tok);
            puts(out, "' (consider using --from)\n");
        }
        NumErr::Suffix => {
            puts(out, "invalid suffix in input: '");
            putb(out, tok);
            puts(out, "'\n");
        }
        NumErr::Trail(off) => {
            puts(out, "invalid suffix in input '");
            putb(out, tok);
            puts(out, "': '");
            let from = (off as usize).min(tok.len());
            putb(out, &tok[from..]);
            puts(out, "'\n");
        }
        NumErr::MissingI => {
            puts(out, "missing 'i' suffix in input: '");
            putb(out, tok);
            puts(out, "' (e.g Ki/Mi/Gi)\n");
        }
        NumErr::TooLarge => {
            puts(out, "value too large to be converted: '");
            putb(out, tok);
            puts(out, "'\n");
        }
    }
}

fn pad_leading(out: &mut dyn Sink, auto_width: usize, field_len: usize) {
    let mut n = auto_width.saturating_sub(field_len);
    while n > 0 { out.write(b" "); n -= 1; }
}

fn handle_field(field: &[u8], o: &mut Opts, out: &mut dyn Sink, auto_width: usize) -> bool {
    match parse_number(field, o) {
        Ok(p) => { emit_converted(out, &p, o, auto_width); true }
        Err(e) => {
            if o.invalid != InvalidMode::Abort { pad_leading(out, auto_width, field.len()); }
            match o.invalid {
                InvalidMode::Abort => {
                    report_err(out, field, e, false);
                    o.stop = true;
                    o.rc = 2;
                    return false;
                }
                InvalidMode::Fail => {
                    report_err(out, field, e, false);
                    o.rc = 2;
                    putb(out, field);
                }
                InvalidMode::Warn => {
                    report_err(out, field, e, false);
                    putb(out, field);
                }
                InvalidMode::Ignore => {
                    putb(out, field);
                }
            }
            true
        }
    }
}

fn scaled_ge(v: i128, to_unit: u128, whole: u128) -> bool {
    let a = v.unsigned_abs();
    let rhs = match to_unit.checked_mul(whole).and_then(|x| x.checked_mul(SCALE as u128)) {
        Some(x) => x,
        None => return false,
    };
    a >= rhs
}

fn emit_converted(out: &mut dyn Sink, p: &Parsed, o: &Opts, auto_width: usize) {
    let v = p.micro;
    let pad = if o.padding != 0 {
        o.padding
    } else if auto_width > 0 && auto_width <= i32::MAX as usize {
        auto_width as i32
    } else {
        0
    };
    let eff_suffix = &o.suffix[..o.suffix_len];
    if o.to == UnitMode::None {
        if o.to_unit == 1 {
            if p.had_prefix {
                /* Scaling by an input prefix (K/M/...) yields an integer
                 * result in GNU numfmt; fractional remainders are rounded
                 * with the requested mode. */
                let rounded = round_div(v, SCALE, o.round);
                format_fixed(out, rounded, 0, o.grouping, eff_suffix, pad, false);
                return;
            }
            /* GNU numfmt keeps the precision written in the input for
             * --to=none instead of trimming trailing fractional zeros. */
            let p_count = p.frac_digits.min(6);
            let neg = v < 0;
            let a = if neg { -v } else { v };
            let ip = (a / SCALE) as u128;
            let mut fp = ((a % SCALE) as u128) / pow10(6 - p_count as usize) as u128;
            let mut nb = NumBuf::new();
            if neg && a != 0 { nb.push(b'-'); }
            if o.grouping && ip >= 1000 {
                let mut digits = [0u8; 40];
                let mut n = 0usize;
                let mut vv = ip;
                while vv > 0 { digits[n] = b'0' + (vv % 10) as u8; vv /= 10; n += 1; }
                let mut k = n;
                while k > 0 {
                    k -= 1;
                    nb.push(digits[k]);
                    if k > 0 && k % 3 == 0 { nb.push(b','); }
                }
            } else {
                nb.push_u128(ip);
            }
            if p_count > 0 {
                nb.push(b'.');
                let mut digits = [0u8; 8];
                let mut k = p_count as usize;
                while k > 0 { digits[k - 1] = b'0' + (fp % 10) as u8; fp /= 10; k -= 1; }
                let mut j = 0usize;
                while j < p_count as usize { nb.push(digits[j]); j += 1; }
            }
            let mut i = 0usize;
            while i < eff_suffix.len() { nb.push(eff_suffix[i]); i += 1; }
            let w = (if pad < 0 { -pad } else { pad }) as usize;
            let bl = nb.len;
            if pad > 0 && bl < w {
                let mut n = w - bl; while n > 0 { out.write(b" "); n -= 1; }
                out.write(nb.as_slice());
            } else if pad < 0 && bl < w {
                out.write(nb.as_slice());
                let mut n = w - bl; while n > 0 { out.write(b" "); n -= 1; }
            } else {
                out.write(nb.as_slice());
            }
            return;
        }
        /* --to-unit without scaling: keep the input's written precision
         * (unless an input prefix already folded the value into an integer). */
        let prec = if p.had_prefix { 0 } else { p.frac_digits.min(6) };
        let denom = (o.to_unit as i128).saturating_mul(SCALE);
        let rounded = round_div(v.saturating_mul(pow10(prec as usize)), denom, o.round);
        format_fixed(out, rounded, prec, o.grouping, eff_suffix, pad, v < 0 && rounded == 0);
        return;
    }
    let base_mode = if o.to == UnitMode::Si { UnitMode::Si } else if o.to == UnitMode::Iec { UnitMode::Iec } else { UnitMode::IecI };
    let base: u128 = if base_mode == UnitMode::Si { 1000 } else { 1024 };
    let den0 = (o.to_unit as i128).saturating_mul(SCALE);
    /* Pick the initial prefix from the unrounded scaled magnitude. */
    let mut idx = 0usize;
    while idx < 8 {
        let f = prefix_factor(base_mode, idx + 1).map(|(f, _)| f).unwrap_or(u128::MAX);
        if f == u128::MAX { break; }
        if scaled_ge(v, o.to_unit, f) { idx += 1; } else { break; }
    }
    loop {
        let factor = prefix_factor(base_mode, idx).map(|(f, _)| f).unwrap_or(1);
        let name = prefix_factor(base_mode, idx).map(|(_, n)| n).unwrap_or(b"");
        let den = den0.saturating_mul(factor as i128);
        if idx == 0 {
            if scaled_ge(v, o.to_unit, 10) {
                let units = round_div(v, den0, o.round);
                let au = if units < 0 { -units } else { units };
                if au >= base as i128 && idx < 8 { idx += 1; continue; }
                format_fixed(out, units, 0, o.grouping, eff_suffix, pad, v < 0 && units == 0);
            } else {
                /* Below ten whole units GNU rounds to one decimal first and
                 * then applies the final integer half-even rounding. */
                let tenths = round_div(v.saturating_mul(10), den0, o.round);
                let units = round_even(tenths, 10);
                let au = if units < 0 { -units } else { units };
                if au >= base as i128 && idx < 8 { idx += 1; continue; }
                format_fixed(out, units, 0, o.grouping, eff_suffix, pad, v < 0 && units == 0 && tenths != 0);
            }
            return;
        }
        if scaled_ge(v, o.to_unit, (factor as u128).saturating_mul(10)) {
            let units = round_div(v, den, o.round);
            let au = if units < 0 { -units } else { units };
            if au >= base as i128 && idx < 8 { idx += 1; continue; }
            let mut sfx = [0u8; 32];
            let mut sl = 0usize;
            for &c in name { sfx[sl] = c; sl += 1; }
            for &c in eff_suffix { sfx[sl] = c; sl += 1; }
            format_fixed(out, units, 0, false, &sfx[..sl], pad, v < 0 && units == 0);
            return;
        }
        let tenths = round_div(v.saturating_mul(10), den, o.round);
        let abs_t = if tenths < 0 { -tenths } else { tenths };
        let mut sfx = [0u8; 32];
        let mut sl = 0usize;
        for &c in name { sfx[sl] = c; sl += 1; }
        for &c in eff_suffix { sfx[sl] = c; sl += 1; }
        if abs_t >= 100 {
            let units = round_even(tenths, 10);
            format_fixed(out, units, 0, false, &sfx[..sl], pad, v < 0 && units == 0);
        } else {
            format_fixed(out, tenths, 1, false, &sfx[..sl], pad, false);
        }
        return;
    }
}

fn pow10(n: usize) -> i128 {
    let mut v = 1i128;
    let mut i = 0usize;
    while i < n { v *= 10; i += 1; }
    v
}

/* Compute round(value * 10 / denom) with the requested rounding mode. */
/* Header lines are a property of the input stream: `--header=N` passes the
 * first N lines of stdin through untouched, while command-line operands are
 * always converted (GNU numfmt behaves the same way). */
fn process_item(
    line: &[u8],
    o: &mut Opts,
    out: &mut dyn Sink,
    terminated: bool,
    from_stdin: bool,
) -> bool {
    if from_stdin && o.header_done < o.header {
        o.header_done += 1;
        putb(out, line);
        if terminated { out.write(if o.zero_term { b"\0" } else { b"\n" }); }
        return true;
    }
    if o.delim_set {
        let mut st = 0usize;
        let mut idx: u32 = 0;
        let mut first = true;
        let mut i = 0usize;
        loop {
            let at_end = i == line.len();
            if at_end || line[i] == o.delim {
                if !first { out.write(&[o.delim]); }
                first = false;
                idx += 1;
                let field = &line[st..i];
                if field_selected(o, idx) {
                    if !handle_field(field, o, out, 0) { return false; }
                } else {
                    putb(out, field);
                }
                if at_end { break; }
                st = i + 1;
            }
            i += 1;
        }
    } else {
        let mut i = 0usize;
        let mut idx: u32 = 0;
        while i < line.len() {
            /* GNU numfmt treats the whitespace run before a selected field
             * as part of that field: the converted value is right-aligned to
             * the full field width (leading blanks included), not appended
             * after the prefix verbatim. */
            let ws_start = i;
            while i < line.len() && (line[i] == b' ' || line[i] == b'\t') { i += 1; }
            if i >= line.len() {
                putb(out, &line[ws_start..i]);
                break;
            }
            let lead = i - ws_start;
            let st = i;
            while i < line.len() && line[i] != b' ' && line[i] != b'\t' { i += 1; }
            idx += 1;
            let field = &line[st..i];
            if field_selected(o, idx) {
                if o.padding != 0 && lead > 0 && idx > 1 {
                    /* Explicit --padding measures the converted token; GNU
                     * keeps one separator blank before it and drops any
                     * extra input whitespace. */
                    out.write(b" ");
                }
                let auto_width = if o.padding == 0 && lead > 0 { lead + field.len() } else { 0 };
                if !handle_field(field, o, out, auto_width) { return false; }
            } else {
                putb(out, &line[ws_start..i]);
            }
        }
        /* An empty or whitespace-only line still has an (empty) first field. */
        if idx == 0 && field_selected(o, 1) {
            if !handle_field(b"", o, out, 0) { return false; }
        }
    }
    if terminated { out.write(if o.zero_term { b"\0" } else { b"\n" }); }
    true
}

fn read_and_process(stdin: &mut Stdin, o: &mut Opts, out: &mut dyn Sink) -> bool {
    let lb = linebuf();
    let mut len = 0usize;
    let delim = if o.zero_term { 0u8 } else { b'\n' };
    let mut buf = [0u8; 512];
    loop {
        let r = stdin.read(&mut buf);
        if r == 0 { break; }
        let mut i = 0usize;
        while i < r {
            let c = buf[i];
            i += 1;
            if c == delim {
                if !process_item(&lb[..len], o, out, true, true) { return false; }
                len = 0;
                if o.stop { return false; }
            } else if len < LINE_CAP {
                lb[len] = c;
                len += 1;
            } else {
                /* Flush the full buffer as a line fragment; documented 8 KiB cap. */
                if !process_item(&lb[..len], o, out, false, true) { return false; }
                lb[0] = c;
                len = 1;
            }
        }
    }
    if len > 0 {
        let _ = process_item(&lb[..len], o, out, false, true);
    }
    true
}

fn err(out: &mut dyn Sink, msg: &str) -> i32 {
    puts(out, "numfmt: ");
    puts(out, msg);
    puts(out, "\n");
    1
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'numfmt --help' for more information.\n");
}

/* `numfmt: <lead> '<value>'` for the options that quote the offending text
 * instead of listing valid arguments (unit sizes, padding, header, fields). */
fn err_val(out: &mut dyn Sink, lead: &str, val: &[u8]) -> i32 {
    puts(out, "numfmt: ");
    puts(out, lead);
    puts(out, " '");
    putb(out, val);
    puts(out, "'\n");
    1
}

const FROM_VALUES: [&str; 5] = ["none", "auto", "si", "iec", "iec-i"];
const TO_VALUES: [&str; 4] = ["none", "si", "iec", "iec-i"];
const ROUND_VALUES: [&str; 5] = ["up", "down", "from-zero", "towards-zero", "nearest"];
const INVALID_VALUES: [&str; 4] = ["abort", "fail", "warn", "ignore"];

/* GNU getopt's argument failure for a --long=value with an enum argument. */
fn invalid_arg(out: &mut dyn Sink, val: &[u8], opt: &str, valid: &[&str]) -> i32 {
    puts(out, "numfmt: invalid argument '");
    putb(out, val);
    puts(out, "' for '");
    puts(out, opt);
    puts(out, "'\nValid arguments are:\n");
    for v in valid {
        puts(out, "  - '");
        puts(out, v);
        puts(out, "'\n");
    }
    try_help(out);
    1
}

fn field_err(out: &mut dyn Sink, code: u8, val: &[u8]) -> i32 {
    match code {
        FIELDS_ZERO => puts(out, "numfmt: fields are numbered from 1\n"),
        FIELDS_DESC => puts(out, "numfmt: invalid decreasing range\n"),
        _ => {
            puts(out, "numfmt: invalid field value '");
            putb(out, val);
            puts(out, "'\n");
        }
    }
    try_help(out);
    1
}

/* --from-unit/--to-unit take a size with an optional scale suffix: K..Y are
 * decimal powers and a trailing 'i' switches that letter to 1024. */
fn parse_unit_size(s: &[u8]) -> Option<u128> {
    if s.is_empty() { return None; }
    let mut i = 0usize;
    let mut v: u128 = 0;
    while i < s.len() && s[i] >= b'0' && s[i] <= b'9' {
        v = v.checked_mul(10)?.checked_add((s[i] - b'0') as u128)?;
        i += 1;
    }
    /* A bare suffix letter means one of that unit: `--to-unit=K` is 1000. */
    if i == 0 { v = 1; }
    if v == 0 { return None; }
    if i == s.len() { return Some(v); }
    let p = match s[i] {
        b'K' => 1,
        b'M' => 2,
        b'G' => 3,
        b'T' => 4,
        b'P' => 5,
        b'E' => 6,
        b'Z' => 7,
        b'Y' => 8,
        _ => return None,
    };
    i += 1;
    let mut base: u128 = 1000;
    if i < s.len() && s[i] == b'i' {
        base = 1024;
        i += 1;
    }
    if i != s.len() { return None; }
    let mut k = 0usize;
    while k < p {
        v = v.checked_mul(base)?;
        k += 1;
    }
    Some(v)
}

pub(super) fn cmd_numfmt(
    _shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = Opts {
        from: UnitMode::None,
        to: UnitMode::None,
        from_unit: 1,
        to_unit: 1,
        round: RoundMode::FromZero,
        suffix: [0u8; 16],
        suffix_len: 0,
        padding: 0,
        grouping: false,
        header: 0,
        invalid: InvalidMode::Abort,
        delim: 0,
        delim_set: false,
        zero_term: false,
        ranges: [(0, 0); MAX_RANGES],
        nranges: 0,
        header_done: 0,
        rc: 0,
        stop: false,
    };
    let mut operands: [usize; 64] = [0; 64];
    let mut nops = 0usize;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if a == b"--" {
            let mut j = i + 1;
            while j < cmd.argc {
                if nops < 64 { operands[nops] = j; nops += 1; }
                else { return err(out, "too many operands"); }
                j += 1;
            }
            break;
        }
        if a == b"--help" {
            puts(out, NUMFMT_HELP);
            return 0;
        }
        if a == b"--version" {
            puts(out, "numfmt (Novus OS nsh) 1.0\n");
            return 0;
        }
        if a == b"-z" || a == b"--zero-terminated" {
            o.zero_term = true;
        } else if a == b"--grouping" {
            o.grouping = true;
        } else if a == b"--header" {
            /* Optional argument: only `--header=N` attaches a count. */
            o.header = 1;
        } else if a.starts_with(b"--header=") {
            let v = &a[9..];
            match parse_u128(v) {
                Some(n) if n > 0 && n <= u32::MAX as u128 => o.header = n as u32,
                _ => return err_val(out, "invalid header value", v),
            }
        } else if a == b"-d" || a == b"--delimiter" {
            if i + 1 >= cmd.argc {
                puts(out, "numfmt: option requires an argument -- 'd'\n");
                return 1;
            }
            i += 1;
            let v = cmd.argv[i];
            if v.len() > 1 { return err(out, "the delimiter must be a single character"); }
            o.delim = if v.is_empty() { 0 } else { v[0] };
            o.delim_set = !v.is_empty();
        } else if a.starts_with(b"-d") && a.len() > 2 {
            let v = &a[2..];
            if v.len() > 1 { return err(out, "the delimiter must be a single character"); }
            o.delim = v[0];
            o.delim_set = true;
        } else if a.starts_with(b"--delimiter=") {
            let v = &a[12..];
            if v.len() > 1 { return err(out, "the delimiter must be a single character"); }
            o.delim = if v.is_empty() { 0 } else { v[0] };
            o.delim_set = !v.is_empty();
        } else if a.starts_with(b"--to=") {
            match parse_to_unit(&a[5..]) {
                Some(u) => o.to = u,
                None => return invalid_arg(out, &a[5..], "--to", &TO_VALUES),
            }
        } else if a == b"--to" {
            if i + 1 >= cmd.argc {
                puts(out, "numfmt: option '--to' requires an argument\n");
                try_help(out);
                return 1;
            }
            i += 1;
            match parse_to_unit(cmd.argv[i]) {
                Some(u) => o.to = u,
                None => return invalid_arg(out, cmd.argv[i], "--to", &TO_VALUES),
            }
        } else if a.starts_with(b"--from=") {
            match parse_unit(&a[7..]) {
                Some(u) => o.from = u,
                None => return invalid_arg(out, &a[7..], "--from", &FROM_VALUES),
            }
        } else if a == b"--from" {
            if i + 1 >= cmd.argc {
                puts(out, "numfmt: option '--from' requires an argument\n");
                try_help(out);
                return 1;
            }
            i += 1;
            match parse_unit(cmd.argv[i]) {
                Some(u) => o.from = u,
                None => return invalid_arg(out, cmd.argv[i], "--from", &FROM_VALUES),
            }
        } else if a.starts_with(b"--from-unit=") || a == b"--from-unit" {
            let v = if a == b"--from-unit" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--from-unit' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[12..]
            };
            match parse_unit_size(v) {
                Some(n) => o.from_unit = n,
                None => return err_val(out, "invalid unit size:", v),
            }
        } else if a.starts_with(b"--to-unit=") || a == b"--to-unit" {
            let v = if a == b"--to-unit" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--to-unit' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[10..]
            };
            match parse_unit_size(v) {
                Some(n) => o.to_unit = n,
                None => return err_val(out, "invalid unit size:", v),
            }
        } else if a.starts_with(b"--round=") || a == b"--round" {
            let v = if a == b"--round" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--round' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[8..]
            };
            match parse_round(v) {
                Some(r) => o.round = r,
                None => return invalid_arg(out, v, "--round", &ROUND_VALUES),
            }
        } else if a.starts_with(b"--suffix=") || a == b"--suffix" {
            let v = if a == b"--suffix" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--suffix' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[9..]
            };
            if v.len() > 16 { return err(out, "suffix too long"); }
            o.suffix[..v.len()].copy_from_slice(v);
            o.suffix_len = v.len();
        } else if a.starts_with(b"--padding=") || a == b"--padding" {
            let v = if a == b"--padding" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--padding' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[10..]
            };
            match parse_i32(v) {
                Some(n) if n != 0 => o.padding = n,
                _ => return err_val(out, "invalid padding value", v),
            }
        } else if a.starts_with(b"--invalid=") || a == b"--invalid" {
            let v = if a == b"--invalid" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--invalid' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[10..]
            };
            match parse_invalid(v) {
                Some(m) => o.invalid = m,
                None => return invalid_arg(out, v, "--invalid", &INVALID_VALUES),
            }
        } else if a.starts_with(b"--field=") || a == b"--field" {
            let v = if a == b"--field" {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--field' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            } else {
                &a[8..]
            };
            let code = parse_fields(v, &mut o);
            if code != FIELDS_OK { return field_err(out, code, v); }
        } else if a.starts_with(b"--") {
            puts(out, "numfmt: unrecognized option '");
            putb(out, a);
            puts(out, "'\n");
            try_help(out);
            return 1;
        } else if a.len() > 1 && a[0] == b'-' {
            puts(out, "numfmt: invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\n");
            try_help(out);
            return 1;
        } else {
            if nops < 64 {
                operands[nops] = i;
                nops += 1;
            } else {
                return err(out, "too many operands");
            }
        }
        i += 1;
    }

    if o.grouping && o.to != UnitMode::None {
        return err(out, "grouping cannot be combined with --to");
    }
    /* Novus runs in the C locale, whose thousands separator is empty, so
     * `--grouping` inserts nothing -- the same output GNU numfmt gives under
     * LC_ALL=C.  The option stays accepted so scripts remain portable. */
    o.grouping = false;
    if nops == 0 {
        if !read_and_process(stdin, &mut o, out) {
            return if o.rc != 0 { o.rc } else { 2 };
        }
    } else {
        let mut k = 0usize;
        while k < nops {
            let a = cmd.argv[operands[k]];
            if !process_item(a, &mut o, out, true, false) {
                return if o.rc != 0 { o.rc } else { 2 };
            }
            if o.stop { return if o.rc != 0 { o.rc } else { 2 }; }
            k += 1;
        }
    }
    o.rc
}
