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
    "Usage: numfmt [OPTION]... [NUMBER]...\nReformat NUMBER(s), or the numbers from standard input if none are specified.\n\nMandatory arguments to long options are mandatory for short options too.\n      --debug          print warnings about invalid input\n  -d, --delimiter=X    use X instead of whitespace for field delimiter\n      --field=FIELDS   replace the numbers in these input fields (default=1)\n                         see FIELDS below\n      --format=FORMAT  use printf style floating-point FORMAT;\n                         see FORMAT below for details\n      --from=UNIT      auto-scale input numbers to UNITs; default is 'none';\n                         see UNIT below\n      --from-unit=N    specify the input unit size (instead of the default 1)\n      --grouping       use locale-defined grouping of digits, e.g. 1,000,000\n                         (which means it has no effect in the C/POSIX locale)\n      --header[=N]     print (without converting) the first N header lines;\n                         N defaults to 1 if not specified\n      --invalid=MODE   failure mode for invalid numbers: MODE can be:\n                         abort (default), fail, warn, ignore\n      --padding=N      pad the output to N characters; positive N will\n                         right-align; negative N will left-align;\n                         padding is ignored if the output is wider than N;\n                         the default is to automatically pad if a whitespace\n                         is found\n      --round=METHOD   use METHOD for rounding when scaling; METHOD can be:\n                         up, down, from-zero (default), towards-zero, nearest\n      --suffix=SUFFIX  add SUFFIX to output numbers, and accept optional\n                         SUFFIX in input numbers\n      --to=UNIT        auto-scale output numbers to UNITs; see UNIT below\n      --to-unit=N      the output unit size (instead of the default 1)\n  -z, --zero-terminated    line delimiter is NUL, not newline\n      --help     display this help and exit\n      --version  output version information and exit\n\nUNIT options:\n  none       no auto-scaling is done; suffixes will trigger an error\n  auto       accept optional single/two letter suffix:\n               1K = 1000,\n               1Ki = 1024,\n               1M = 1000000,\n               1Mi = 1048576,\n  si         accept optional single letter suffix:\n               1K = 1000,\n               1M = 1000000,\n               ...\n  iec        accept optional single letter suffix:\n               1K = 1024,\n               1M = 1048576,\n               ...\n  iec-i      accept optional two-letter suffix:\n               1Ki = 1024,\n               1Mi = 1048576,\n               ...\n\nFIELDS supports cut(1) style field ranges:\n  N    N'th field, counted from 1\n  N-   from N'th field, to end of line\n  N-M  from N'th to M'th field (inclusive)\n  -M   from first to M'th field (inclusive)\n  -    all fields\nMultiple fields/ranges can be separated with commas\n\nFORMAT must be suitable for printing one floating-point argument '%f'.\nOptional quote (%'f) will enable --grouping (if supported by current locale).\nOptional width value (%10f) will pad output. Optional zero (%010f) width\nwill zero pad the number. Optional negative values (%-10f) will left align.\nOptional precision (%.1f) will override the input determined precision.\n\nExit status is 0 if all input numbers were successfully converted.\nBy default, numfmt will stop at the first conversion error with exit status 2.\nWith --invalid='fail' a warning is printed for each conversion error\nand the exit status is 2.  With --invalid='warn' each conversion error is\ndiagnosed, but the exit status is 0.  With --invalid='ignore' conversion\nerrors are not diagnosed and the exit status is 0.\n\nExamples:\n  $ numfmt --to=si 1000\n            -> \"1.0K\"\n  $ numfmt --to=iec 2048\n           -> \"2.0K\"\n  $ numfmt --to=iec-i 4096\n           -> \"4.0Ki\"\n  $ echo 1K | numfmt --from=si\n           -> \"1000\"\n  $ echo 1K | numfmt --from=iec\n           -> \"1024\"\n  $ df -B1 | numfmt --header --field 2-4 --to=si\n  $ ls -l  | numfmt --header --field 5 --to=iec\n  $ ls -lh | numfmt --header --field 5 --from=iec --padding=10\n  $ ls -lh | numfmt --header --field 5 --from=iec --format %10f\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/numfmt>\nor available locally via: info '(coreutils) numfmt invocation'\n";

const SCALE: i128 = 1_000_000;
const MAX_RANGES: usize = 16;
const LINE_CAP: usize = 8192;
/* `--format` buffers: the whole format string, plus the literal text found
 * before and after its single `%f` conversion. */
const FMT_CAP: usize = 160;
const FMT_AFFIX_CAP: usize = 64;
/* GNU accepts any printf precision; we cap it so the fixed buffers and the
 * power-of-ten tables stay bounded. */
const PREC_CAP: i32 = 64;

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
    /* --format state (GNU parse_format_string). */
    has_fmt: bool,
    fmt_raw: [u8; FMT_CAP],
    fmt_raw_len: usize,
    fmt_prefix: [u8; FMT_AFFIX_CAP],
    fmt_prefix_len: usize,
    fmt_suffix: [u8; FMT_AFFIX_CAP],
    fmt_suffix_len: usize,
    user_precision: i32,
    zero_pad: u32,
    /* GNU's padding_alignment is sticky: only ever becomes LEFT. */
    align_left: bool,
    debug: bool,
    any_invalid: bool,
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

/* Write the final token: sign, zero padding of the numeric core, integer
 * digits, optional fraction (plus extra trailing zeros), then the trailing
 * suffix (scale letter + --suffix), and finally space padding to |pad|.
 *
 * GNU numfmt builds this with "%[0<w>]['.][.*]Lf%s": zero padding covers the
 * number only (the sign is inside the width, a scale letter is appended
 * afterwards), and the space padding covers number + scale letter + suffix. */
fn emit_number(
    out: &mut dyn Sink,
    neg: bool,
    int_part: &[u8],
    frac: &[u8],
    extra_zeros: usize,
    zero_pad: u32,
    nsuffix: &[u8],
    pad: i32,
) {
    let has_frac = !frac.is_empty() || extra_zeros > 0;
    let core_len = (if neg { 1 } else { 0 })
        + int_part.len()
        + if has_frac { 1 + frac.len() + extra_zeros } else { 0 };
    let zpad = if zero_pad as usize > core_len { zero_pad as usize - core_len } else { 0 };
    let total = core_len + zpad + nsuffix.len();
    let w = if pad < 0 { -pad } else { pad } as usize;
    if pad > 0 && total < w {
        let mut n = w - total;
        while n > 0 { out.write(b" "); n -= 1; }
    }
    if neg { out.write(b"-"); }
    let mut z = zpad;
    while z > 0 { out.write(b"0"); z -= 1; }
    out.write(int_part);
    if has_frac {
        out.write(b".");
        out.write(frac);
        let mut e = extra_zeros;
        while e > 0 { out.write(b"0"); e -= 1; }
    }
    out.write(nsuffix);
    if pad < 0 && total < w {
        let mut n = w - total;
        while n > 0 { out.write(b" "); n -= 1; }
    }
}

/* Format a value scaled to 10^-p units with exactly p decimal places. */
fn format_fixed(
    out: &mut dyn Sink,
    rounded: i128,
    p: u32,
    grouping: bool,
    suffix: &[u8],
    pad: i32,
    force_neg: bool,
    zero_pad: u32,
) {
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
    emit_number(out, neg, ipbuf.as_slice(), &frac[..fn_], 0, zero_pad, suffix, pad);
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
    let mut int_sig = 0u32;
    while i < tok.len() && tok[i] >= b'0' && tok[i] <= b'9' {
        let d = (tok[i] - b'0') as u128;
        /* GNU counts digits after the first non-zero one (leading zeros
         * do not count towards the 27-digit limit). */
        if int_part != 0 || d != 0 { int_sig += 1; }
        match int_part.checked_mul(10).and_then(|v| v.checked_add(d)) {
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
    let mut frac_sig = 0u32;
    if i < tok.len() && tok[i] == b'.' {
        i += 1;
        let fst = i;
        let mut frac_all: u128 = 0;
        while i < tok.len() && tok[i] >= b'0' && tok[i] <= b'9' {
            written_frac += 1;
            let d = (tok[i] - b'0') as u128;
            if frac_all != 0 || d != 0 { frac_sig += 1; }
            frac_all = frac_all.wrapping_mul(10).wrapping_add(d);
            if frac_digits < 6 {
                frac = frac * 10 + d;
                frac_digits += 1;
            }
            i += 1;
        }
        had_frac = i > fst;
    }
    /* GNU's simple_strtod_int rejects more than 27 significant digits in
     * either part as overflow. */
    if int_sig > 27 || frac_sig > 27 { return Err(NumErr::TooLarge); }
    if !had_int && !had_frac {
        /* Nothing numeric was consumed before the first bad byte: GNU's
         * strtod-style scan reports this as an invalid number (not a suffix
         * error), even when digits appear later, e.g. "x1". */
        return Err(NumErr::Invalid);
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
/* GNU quote() in the C locale (gnulib quotearg, locale_quoting_style):
 * wraps the text in '...' and C-escapes `'`, `\`, the C control escapes,
 * and any other non-printable byte as a three-digit octal escape. */
fn quote_to(out: &mut dyn Sink, b: &[u8]) {
    out.write(b"'");
    let mut i = 0usize;
    while i < b.len() {
        let c = b[i];
        i += 1;
        match c {
            b'\'' => out.write(b"\\'"),
            b'\\' => out.write(b"\\\\"),
            0x07 => out.write(b"\\a"),
            0x08 => out.write(b"\\b"),
            0x0c => out.write(b"\\f"),
            b'\n' => out.write(b"\\n"),
            b'\r' => out.write(b"\\r"),
            b'\t' => out.write(b"\\t"),
            0x0b => out.write(b"\\v"),
            0x20..=0x7e => out.write(&[c]),
            _ => {
                out.write(b"\\");
                out.write(&[b'0' + (c >> 6), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
            }
        }
    }
    out.write(b"'");
}

fn report_err(out: &mut dyn Sink, tok: &[u8], e: NumErr, warn: bool) {
    puts(out, "numfmt: ");
    if warn { puts(out, "warning: "); }
    match e {
        NumErr::Invalid => {
            puts(out, "invalid number: ");
            quote_to(out, tok);
            puts(out, "\n");
        }
        NumErr::RejectSuffix => {
            puts(out, "rejecting suffix in input: ");
            quote_to(out, tok);
            puts(out, " (consider using --from)\n");
        }
        NumErr::Suffix => {
            puts(out, "invalid suffix in input: ");
            quote_to(out, tok);
            puts(out, "\n");
        }
        NumErr::Trail(off) => {
            puts(out, "invalid suffix in input ");
            quote_to(out, tok);
            puts(out, ": ");
            let from = (off as usize).min(tok.len());
            quote_to(out, &tok[from..]);
            puts(out, "\n");
        }
        NumErr::MissingI => {
            puts(out, "missing 'i' suffix in input: ");
            quote_to(out, tok);
            puts(out, " (e.g Ki/Mi/Gi)\n");
        }
        NumErr::TooLarge => {
            puts(out, "value too large to be converted: ");
            quote_to(out, tok);
            puts(out, "\n");
        }
    }
}

/* Write |micro| the way C's printf("%Lg", value) would (6 significant
 * digits, trailing zeros trimmed, scientific notation when the decimal
 * exponent is < -4 or >= 6).  Only used in "value too large" diagnostics. */
fn write_g(out: &mut dyn Sink, micro_abs: u128) {
    if micro_abs == 0 { puts(out, "0"); return; }
    let ip = micro_abs / SCALE as u128;
    let fp = micro_abs % SCALE as u128;
    let mut d = [0u8; 96];
    let mut n = 0usize;
    let mut ip_digits = [0u8; 48];
    let mut k = 0usize;
    if ip > 0 {
        let mut t = ip;
        while t > 0 { ip_digits[k] = (t % 10) as u8; t /= 10; k += 1; }
        let mut j = k;
        while j > 0 { j -= 1; d[n] = ip_digits[j]; n += 1; }
    }
    let int_len = n;
    let mut f = fp;
    let mut fd = [0u8; 6];
    let mut j = 6usize;
    while j > 0 { j -= 1; fd[j] = (f % 10) as u8; f /= 10; }
    let mut j = 0usize;
    while j < 6 { d[n] = fd[j]; n += 1; j += 1; }
    let mut s = 0usize;
    while s < n && d[s] == 0 { s += 1; }
    if s >= n { puts(out, "0"); return; }
    let mut e: i32 = int_len as i32 - 1 - s as i32;
    /* Round to 6 significant digits (half-even). */
    let mut m = [0u8; 8];
    let mut cnt = 0usize;
    while cnt < 6 && s + cnt < n { m[cnt] = d[s + cnt]; cnt += 1; }
    let mut round_up = false;
    if s + 6 < n {
        let next = d[s + 6];
        if next > 5 { round_up = true; }
        else if next == 5 {
            let mut later = false;
            let mut q = s + 7;
            while q < n { if d[q] != 0 { later = true; break; } q += 1; }
            round_up = later || (m[5] % 2 == 1);
        }
    }
    if round_up {
        let mut q = cnt;
        loop {
            if q == 0 { /* carry out */ 
                let mut z = 5usize;
                while z > 0 { m[z] = m[z - 1]; z -= 1; }
                m[0] = 1;
                e += 1;
                break;
            }
            q -= 1;
            if m[q] == 9 { m[q] = 0; continue; }
            m[q] += 1;
            break;
        }
    }
    let mut sig = 6usize;
    while sig > 1 && m[sig - 1] == 0 { sig -= 1; }
    let mut dig = [0u8; 8];
    let mut q = 0usize;
    while q < sig { dig[q] = b'0' + m[q]; q += 1; }
    if e < -4 || e >= 6 {
        out.write(&dig[..1]);
        if sig > 1 {
            out.write(b".");
            out.write(&dig[1..sig]);
        }
        out.write(b"e");
        let (sign, ae): (u8, i32) = if e < 0 { (b'-', -e) } else { (b'+', e) };
        out.write(&[sign]);
        if ae < 10 { out.write(&[b'0', b'0' + ae as u8]); }
        else {
            let mut tmp = [0u8; 8];
            let mut t = 0usize;
            let mut v = ae;
            while v > 0 { tmp[t] = b'0' + (v % 10) as u8; v /= 10; t += 1; }
            while t > 0 { t -= 1; out.write(&[tmp[t]]); }
        }
    } else if e >= 0 {
        let before = (e + 1) as usize;
        if sig <= before {
            out.write(&dig[..sig]);
            let mut z = before - sig;
            while z > 0 { out.write(b"0"); z -= 1; }
        } else {
            out.write(&dig[..before]);
            out.write(b".");
            out.write(&dig[before..sig]);
        }
    } else {
        out.write(b"0.");
        let mut z = (-e - 1) as usize;
        while z > 0 { out.write(b"0"); z -= 1; }
        out.write(&dig[..sig]);
    }
}

/* GNU's prepare_padded_number refuses values it cannot print:
 *  1. unscaled output whose decimal exponent plus output precision
 *     exceeds LDBL_DIG (18)  -> "value[/precision] too large ... --to"
 *  2. any value with exponent past 26 (>= 1e27, beyond 999Y).
 * Returns 0 = fine, 1 = precision guard, 2 = 999Y guard. */
fn size_guard(p: &Parsed, o: &Opts) -> u8 {
    let a = p.micro.unsigned_abs();
    let ip = a / SCALE as u128;
    let mut x = 0u32;
    let mut t = ip;
    while t >= 10 { t /= 10; x += 1; }
    let prec = if o.user_precision >= 0 { o.user_precision as u32 } else { p.frac_digits };
    if o.to == UnitMode::None && x + prec > 18 { return 1; }
    if x > 26 { return 2; }
    0
}

fn report_size_err(out: &mut dyn Sink, p: &Parsed, o: &Opts, code: u8) {
    let prec = if o.user_precision >= 0 { o.user_precision as u32 } else { p.frac_digits };
    puts(out, "numfmt: ");
    if code == 1 && prec > 0 {
        puts(out, "value/precision too large to be printed: '");
        write_g(out, p.micro.unsigned_abs());
        puts(out, "/");
        let mut tmp = [0u8; 12];
        let mut t = 0usize;
        let mut v = prec;
        if v == 0 { tmp[0] = b'0'; t = 1; }
        while v > 0 { tmp[t] = b'0' + (v % 10) as u8; v /= 10; t += 1; }
        while t > 0 { t -= 1; out.write(&[tmp[t]]); }
        puts(out, "' (consider using --to)\n");
    } else if code == 1 {
        puts(out, "value too large to be printed: '");
        write_g(out, p.micro.unsigned_abs());
        puts(out, "' (consider using --to)\n");
    } else {
        puts(out, "value too large to be printed: '");
        write_g(out, p.micro.unsigned_abs());
        puts(out, "' (cannot handle values > 999Y)\n");
    }
}

/* Convert one field.  `field` is the token to parse (leading blanks already
 * stripped); `orig` is the raw field text GNU prints back verbatim when the
 * conversion fails (padding is never applied to a failed conversion). */
fn handle_field(field: &[u8], orig: &[u8], o: &mut Opts, out: &mut dyn Sink, auto_width: usize) -> bool {
    match parse_number(field, o) {
        Ok(p) => {
            let g = size_guard(&p, o);
            if g != 0 {
                o.any_invalid = true;
                if o.invalid != InvalidMode::Ignore {
                    report_size_err(out, &p, o, g);
                }
                if o.invalid == InvalidMode::Abort {
                    o.stop = true;
                    o.rc = 2;
                    return false;
                }
                if o.invalid == InvalidMode::Fail { o.rc = 2; }
                putb(out, orig);
                return true;
            }
            /* The literal text around --format's %f directive wraps the
             * converted number; an unconvertible input passes through
             * untouched, without the affixes. */
            if o.fmt_prefix_len > 0 { putb(out, &o.fmt_prefix[..o.fmt_prefix_len]); }
            emit_converted(out, &p, o, auto_width);
            if o.fmt_suffix_len > 0 { putb(out, &o.fmt_suffix[..o.fmt_suffix_len]); }
            true
        }
        Err(e) => {
            o.any_invalid = true;
            if o.invalid == InvalidMode::Abort {
                report_err(out, field, e, false);
                o.stop = true;
                o.rc = 2;
                return false;
            }
            if o.invalid != InvalidMode::Ignore {
                report_err(out, field, e, false);
            }
            if o.invalid == InvalidMode::Fail { o.rc = 2; }
            putb(out, orig);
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

/* Round v (in 10^-6 units) to A decimal places, after scaling by to_unit
 * and by factor (a scale prefix).  Returns the scaled value in 10^-A units. */
fn round_at(v: i128, to_unit: u128, factor: u128, a: usize, mode: RoundMode) -> i128 {
    let denom = (to_unit as i128).saturating_mul(factor as i128);
    if a <= 6 {
        let den = denom.saturating_mul(pow10(6 - a));
        round_div(v, den, mode)
    } else {
        let num = v.saturating_mul(pow10(a - 6));
        round_div(num, denom, mode)
    }
}

/* Emit |a| scaled to 10^-scale_digits units with exactly `prec` decimal
 * places (prec may exceed scale_digits, in which case trailing zeros follow). */
fn emit_scaled_digits(
    out: &mut dyn Sink,
    neg: bool,
    abs_units: u128,
    scale_digits: usize,
    prec: usize,
    grouping: bool,
    zero_pad: u32,
    nsuffix: &[u8],
    pad: i32,
) {
    let div = pow10(scale_digits.min(38)) as u128;
    let ip = if scale_digits == 0 { abs_units } else { abs_units / div };
    let fp = if scale_digits == 0 { 0 } else { abs_units % div };
    let mut ipbuf = NumBuf::new();
    if grouping && ip >= 1000 {
        let mut digits = [0u8; 40];
        let mut n = 0usize;
        let mut v = ip;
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
    let mut frac = [0u8; 40];
    let mut fn_ = 0usize;
    if prec > 0 {
        /* Only the first min(prec, scale_digits) fraction digits are real;
         * the rest are zero padded by emit_number. */
        let real = prec.min(scale_digits);
        let mut f = fp;
        let mut k = real;
        while k > 0 {
            frac[k - 1] = b'0' + (f % 10) as u8;
            f /= 10;
            k -= 1;
        }
        fn_ = real;
    }
    emit_number(out, neg, ipbuf.as_slice(), &frac[..fn_], prec.saturating_sub(fn_), zero_pad, nsuffix, pad);
}

/* The path taken when --format supplied an explicit precision (GNU
 * double_to_human's user_precision branch). */
fn emit_precise(out: &mut dyn Sink, v: i128, o: &Opts, pad: i32) {
    let prec = if o.user_precision > PREC_CAP { PREC_CAP as usize } else { o.user_precision as usize };
    let eff_suffix = &o.suffix[..o.suffix_len];
    if o.to == UnitMode::None {
        if prec <= 6 {
            let den = (o.to_unit as i128).saturating_mul(pow10(6 - prec));
            let units = round_div(v, den, o.round);
            let neg = units < 0;
            let a = if neg { -units } else { units } as u128;
            emit_scaled_digits(out, neg, a, prec, prec, o.grouping, o.zero_pad, eff_suffix, pad);
        } else {
            let m = if o.to_unit == 1 { v } else { round_div(v, o.to_unit as i128, o.round) };
            let neg = m < 0;
            let a = if neg { -m } else { m } as u128;
            emit_scaled_digits(out, neg, a, 6, prec, o.grouping, o.zero_pad, eff_suffix, pad);
        }
        return;
    }
    let base_mode = if o.to == UnitMode::Si { UnitMode::Si } else if o.to == UnitMode::Iec { UnitMode::Iec } else { UnitMode::IecI };
    let base: u128 = if base_mode == UnitMode::Si { 1000 } else { 1024 };
    let mut idx = 0usize;
    while idx < 8 {
        let f = prefix_factor(base_mode, idx + 1).map(|(f, _)| f).unwrap_or(u128::MAX);
        if f == u128::MAX { break; }
        if scaled_ge(v, o.to_unit, f) { idx += 1; } else { break; }
    }
    loop {
        let factor = prefix_factor(base_mode, idx).map(|(f, _)| f).unwrap_or(1);
        let name = prefix_factor(base_mode, idx).map(|(_, n)| n).unwrap_or(b"");
        /* The rounding scale: GNU uses MIN(power*3, user_precision), so
         * rounding happens at the coefficient's own precision when it has
         * fewer decimals than requested. */
        let a = if idx * 3 < prec { idx * 3 } else { prec };
        let u = round_at(v, o.to_unit, factor, a, o.round);
        let neg = u < 0;
        let au = if neg { -u } else { u } as u128;
        let base_scaled = (base as u128).saturating_mul(pow10(a) as u128);
        if au >= base_scaled && idx < 8 { idx += 1; continue; }
        let mut sfx = [0u8; 32];
        let mut sl = 0usize;
        for &c in name { sfx[sl] = c; sl += 1; }
        for &c in eff_suffix { sfx[sl] = c; sl += 1; }
        emit_scaled_digits(out, neg, au, a, prec, false, o.zero_pad, &sfx[..sl], pad);
        return;
    }
}

fn emit_converted(out: &mut dyn Sink, p: &Parsed, o: &Opts, auto_width: usize) {
    let v = p.micro;
    let width = if o.padding != 0 {
        o.padding
    } else if auto_width > 0 && auto_width <= i32::MAX as usize {
        auto_width as i32
    } else {
        0
    };
    let pad = if o.align_left { -width } else { width };
    let eff_suffix = &o.suffix[..o.suffix_len];
    if o.user_precision >= 0 {
        emit_precise(out, v, o, pad);
        return;
    }
    if o.to == UnitMode::None {
        if o.to_unit == 1 {
            if p.had_prefix {
                /* Scaling by an input prefix (K/M/...) yields an integer
                 * result in GNU numfmt; fractional remainders are rounded
                 * with the requested mode. */
                let rounded = round_div(v, SCALE, o.round);
                format_fixed(out, rounded, 0, o.grouping, eff_suffix, pad, false, o.zero_pad);
                return;
            }
            /* GNU numfmt keeps the precision written in the input for
             * --to=none instead of trimming trailing fractional zeros. */
            let p_count = p.frac_digits.min(6);
            let neg = v < 0;
            let a = if neg { -v } else { v };
            let ip = (a / SCALE) as u128;
            let mut fp = ((a % SCALE) as u128) / pow10(6 - p_count as usize) as u128;
            let mut ipbuf = NumBuf::new();
            if o.grouping && ip >= 1000 {
                let mut digits = [0u8; 40];
                let mut n = 0usize;
                let mut vv = ip;
                while vv > 0 { digits[n] = b'0' + (vv % 10) as u8; vv /= 10; n += 1; }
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
            if p_count > 0 {
                let mut k = p_count as usize;
                while k > 0 {
                    frac[k - 1] = b'0' + (fp % 10) as u8;
                    fp /= 10;
                    k -= 1;
                }
                fn_ = p_count as usize;
            }
            emit_number(out, neg && a != 0, ipbuf.as_slice(), &frac[..fn_], 0, o.zero_pad, eff_suffix, pad);
            return;
        }
        /* --to-unit without scaling: keep the input's written precision
         * (unless an input prefix already folded the value into an integer). */
        let prec = if p.had_prefix { 0 } else { p.frac_digits.min(6) };
        let denom = (o.to_unit as i128).saturating_mul(SCALE);
        let rounded = round_div(v.saturating_mul(pow10(prec as usize)), denom, o.round);
        format_fixed(out, rounded, prec, o.grouping, eff_suffix, pad, v < 0 && rounded == 0, o.zero_pad);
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
                format_fixed(out, units, 0, o.grouping, eff_suffix, pad, v < 0 && units == 0, o.zero_pad);
            } else {
                /* Below ten whole units GNU rounds to one decimal first and
                 * then applies the final integer half-even rounding. */
                let tenths = round_div(v.saturating_mul(10), den0, o.round);
                let units = round_even(tenths, 10);
                let au = if units < 0 { -units } else { units };
                if au >= base as i128 && idx < 8 { idx += 1; continue; }
                format_fixed(out, units, 0, o.grouping, eff_suffix, pad, v < 0 && units == 0 && tenths != 0, o.zero_pad);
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
            format_fixed(out, units, 0, false, &sfx[..sl], pad, v < 0 && units == 0, o.zero_pad);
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
            format_fixed(out, units, 0, false, &sfx[..sl], pad, v < 0 && units == 0, o.zero_pad);
        } else {
            format_fixed(out, tenths, 1, false, &sfx[..sl], pad, false, o.zero_pad);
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
/* GNU numfmt's field_sep(): blanks plus newline (so a newline inside a
 * zero-terminated record still separates fields). */
fn is_field_sep(c: u8) -> bool { c == b' ' || c == b'\t' || c == b'\n' }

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
                    if !handle_field(field, field, o, out, 0) { return false; }
                } else {
                    putb(out, field);
                }
                if at_end { break; }
                st = i + 1;
            }
            i += 1;
        }
    } else {
        /* Whitespace mode follows GNU's next_field()/process_line(): a field
         * is its leading blanks plus the token, one single space is emitted
         * after every field except the last, and exactly one separator byte
         * is consumed there (extra blanks belong to the next field). */
        let mut i = 0usize;
        let mut idx: u32 = 0;
        loop {
            let fstart = i;
            while i < line.len() && is_field_sep(line[i]) { i += 1; }
            let lead = i - fstart;
            let tstart = i;
            while i < line.len() && !is_field_sep(line[i]) { i += 1; }
            idx += 1;
            let field = &line[tstart..i];
            let ftext = &line[fstart..i];
            if field_selected(o, idx) {
                /* GNU's auto-padding: the width is the full field text
                 * (blanks included) for any field with leading blanks or
                 * index > 1; a lone first field gets no auto width. */
                let auto_width = if o.padding == 0 && (lead > 0 || idx > 1) { ftext.len() } else { 0 };
                if !handle_field(field, ftext, o, out, auto_width) { return false; }
            } else {
                putb(out, ftext);
            }
            if i >= line.len() { break; }
            out.write(b" ");
            i += 1;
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
        /* The last record need not end with the delimiter (GNU's getdelim
         * returns it too); an aborting conversion error must stop here
         * before the --debug summary. */
        if !process_item(&lb[..len], o, out, false, true) { return false; }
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
    puts(out, " ");
    quote_to(out, val);
    puts(out, "\n");
    1
}

const FROM_VALUES: [&str; 5] = ["none", "auto", "si", "iec", "iec-i"];
const TO_VALUES: [&str; 4] = ["none", "si", "iec", "iec-i"];
const ROUND_VALUES: [&str; 5] = ["up", "down", "from-zero", "towards-zero", "nearest"];
const INVALID_VALUES: [&str; 4] = ["abort", "fail", "warn", "ignore"];

/* GNU getopt's argument failure for a --long=value with an enum argument. */
fn invalid_arg(out: &mut dyn Sink, val: &[u8], opt: &str, valid: &[&str]) -> i32 {
    puts(out, "numfmt: invalid argument ");
    quote_to(out, val);
    puts(out, " for '");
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
            puts(out, "numfmt: invalid field value ");
            quote_to(out, val);
            puts(out, "\n");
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

/* Long option table in GNU numfmt's order; the index is the canonical
 * option id used by the parser.  "-debug" is GNU's hidden development
 * switch: it is listed so ambiguity diagnostics name the same candidates
 * (`---debug`), and behaves as a quiet alias of --debug here. */
const LONG_OPTS: [&[u8]; 18] = [
    b"from", b"from-unit", b"to", b"to-unit", b"round", b"padding", b"suffix",
    b"grouping", b"delimiter", b"field", b"debug", b"-debug", b"header",
    b"format", b"invalid", b"zero-terminated", b"help", b"version",
];

/* Resolve a long option name: exact match wins, then a unique prefix.
 * Returns the option index, -1 when nothing matches, -2 when ambiguous. */
fn long_lookup(name: &[u8]) -> i32 {
    let mut k = 0usize;
    while k < LONG_OPTS.len() {
        if LONG_OPTS[k] == name { return k as i32; }
        k += 1;
    }
    let mut found = -1i32;
    let mut count = 0u32;
    k = 0;
    while k < LONG_OPTS.len() {
        let n = LONG_OPTS[k];
        if n.len() >= name.len() && &n[..name.len()] == name {
            count += 1;
            found = k as i32;
        }
        k += 1;
    }
    if count == 0 { -1 } else if count == 1 { found } else { -2 }
}

fn fmt_die(out: &mut dyn Sink, lead: &str, fmt: &[u8], tail: &str) -> bool {
    puts(out, "numfmt: ");
    puts(out, lead);
    quote_to(out, fmt);
    puts(out, tail);
    puts(out, "\n");
    false
}

/* Parse --format's %[0]['][-][N][.][N]f directive, filling the padding,
 * grouping, precision and literal-affix fields on `o` (GNU
 * parse_format_string).  A zero-padding width goes to zero_pad and never
 * touches --padding; an explicit width always overrides --padding. */
fn parse_format(o: &mut Opts, out: &mut dyn Sink) -> bool {
    let mut fmtb = [0u8; FMT_CAP];
    let n = o.fmt_raw_len;
    fmtb[..n].copy_from_slice(&o.fmt_raw[..n]);
    let fmt = &fmtb[..n];

    /* Locate the first % that is not the first half of %%.  GNU counts %%
     * as one byte of prefix (i += (fmt[i]=='%') + 1), then copies prefix_len
     * raw bytes from the start of the string -- so a %% in the prefix shows
     * up verbatim (both characters) in the emitted prefix. */
    let mut i = 0usize;
    let mut prefix_len = 0usize;
    loop {
        if i >= n {
            return fmt_die(out, "format ", fmt, " has no % directive");
        }
        if fmt[i] == b'%' && (i + 1 >= n || fmt[i + 1] != b'%') { break; }
        if fmt[i] == b'%' { i += 2; } else { i += 1; }
        prefix_len += 1;
    }
    i += 1;
    let mut zero_padding = false;
    loop {
        let mut skip = 0usize;
        while i < n && fmt[i] == b' ' { i += 1; skip += 1; }
        if i < n && fmt[i] == b'\'' {
            o.grouping = true;
            i += 1;
        } else if i < n && fmt[i] == b'0' {
            zero_padding = true;
            i += 1;
        } else if skip == 0 {
            break;
        }
    }
    /* Width: strtol base 10; a lone sign with no digit is not a number. */
    let wstart = i;
    let mut wneg = false;
    if i < n && (fmt[i] == b'+' || fmt[i] == b'-') {
        wneg = fmt[i] == b'-';
        i += 1;
    }
    let dstart = i;
    let mut wval: i64 = 0;
    let mut wovf = false;
    while i < n && fmt[i].is_ascii_digit() {
        match wval.checked_mul(10).and_then(|x| x.checked_add((fmt[i] - b'0') as i64)) {
            Some(x) => wval = x,
            None => wovf = true,
        }
        i += 1;
    }
    if i == dstart {
        i = wstart;
        wval = 0;
    } else if wneg {
        wval = -wval;
    }
    if wovf || wval > i32::MAX as i64 || wval < -(i32::MAX as i64) {
        return fmt_die(out, "invalid format ", fmt, " (width overflow)");
    }
    if i != wstart && wval != 0 {
        if o.debug && o.padding != 0 && !(zero_padding && wval > 0) {
            puts(out, "numfmt: --format padding overriding --padding\n");
        }
        if wval < 0 {
            o.align_left = true;
            o.padding = -wval as i32;
        } else if zero_padding {
            o.zero_pad = wval as u32;
        } else {
            o.padding = wval as i32;
        }
    }
    if i >= n {
        return fmt_die(out, "format ", fmt, " ends in %");
    }
    if fmt[i] == b'.' {
        i += 1;
        let pstart = i;
        let mut pneg = false;
        if i < n && (fmt[i] == b'+' || fmt[i] == b'-') {
            pneg = fmt[i] == b'-';
            i += 1;
        }
        let pdstart = i;
        let mut pval: i64 = 0;
        let mut povf = false;
        while i < n && fmt[i].is_ascii_digit() {
            match pval.checked_mul(10).and_then(|x| x.checked_add((fmt[i] - b'0') as i64)) {
                Some(x) => pval = x,
                None => povf = true,
            }
            i += 1;
        }
        if i == pdstart {
            i = pstart;
            pval = 0;
        } else if pneg {
            pval = -pval;
        }
        /* GNU rejects a blank or '+' right after the '.', and negatives. */
        let bad_prec = povf || pval < 0
            || (pstart < n && (fmt[pstart] == b' ' || fmt[pstart] == b'\t' || fmt[pstart] == b'+'));
        if bad_prec {
            return fmt_die(out, "invalid precision in format ", fmt, "");
        }
        o.user_precision = if pval > PREC_CAP as i64 { PREC_CAP } else { pval as i32 };
    }
    if i >= n || fmt[i] != b'f' {
        return fmt_die(out, "invalid format ", fmt, ", directive must be %[0]['][-][N][.][N]f");
    }
    i += 1;
    let suffix_pos = i;
    while i < n {
        if fmt[i] == b'%' {
            if i + 1 >= n || fmt[i + 1] != b'%' {
                return fmt_die(out, "format ", fmt, " has too many % directives");
            }
            i += 2;
        } else {
            i += 1;
        }
    }
    if prefix_len > 0 {
        let pl = if prefix_len < FMT_AFFIX_CAP { prefix_len } else { FMT_AFFIX_CAP };
        o.fmt_prefix[..pl].copy_from_slice(&fmt[..pl]);
        o.fmt_prefix_len = pl;
    }
    let suf = &fmt[suffix_pos..];
    if !suf.is_empty() {
        if suf.len() > FMT_AFFIX_CAP {
            err(out, "format string too long");
            return false;
        }
        o.fmt_suffix[..suf.len()].copy_from_slice(suf);
        o.fmt_suffix_len = suf.len();
    }
    true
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
        has_fmt: false,
        fmt_raw: [0u8; FMT_CAP],
        fmt_raw_len: 0,
        fmt_prefix: [0u8; FMT_AFFIX_CAP],
        fmt_prefix_len: 0,
        fmt_suffix: [0u8; FMT_AFFIX_CAP],
        fmt_suffix_len: 0,
        user_precision: -1,
        zero_pad: 0,
        align_left: false,
        debug: false,
        any_invalid: false,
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
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            /* Long options accept any unambiguous prefix (GNU getopt_long),
             * with an exact match always winning. */
            let body = &a[2..];
            let mut eq = body.len();
            let mut k = 0usize;
            while k < body.len() {
                if body[k] == b'=' { eq = k; break; }
                k += 1;
            }
            let name = &body[..eq];
            let has_eq = eq < body.len();
            let id = long_lookup(name);
            if id == -2 {
                puts(out, "numfmt: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut k = 0usize;
                while k < LONG_OPTS.len() {
                    let n = LONG_OPTS[k];
                    if n.len() >= name.len() && &n[..name.len()] == name {
                        puts(out, " '--");
                        putb(out, n);
                        puts(out, "'");
                    }
                    k += 1;
                }
                puts(out, "\n");
                try_help(out);
                return 1;
            }
            if id < 0 {
                puts(out, "numfmt: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                try_help(out);
                return 1;
            }
            let cname = LONG_OPTS[id as usize];
            /* Options that never take an argument. */
            if id == 7 || id == 10 || id == 11 || id == 15 || id == 16 || id == 17 {
                if has_eq {
                    puts(out, "numfmt: option '--");
                    putb(out, cname);
                    puts(out, "' doesn't allow an argument\n");
                    try_help(out);
                    return 1;
                }
                if id == 7 { o.grouping = true; }
                else if id == 10 || id == 11 { o.debug = true; }
                else if id == 15 { o.zero_term = true; }
                else if id == 16 { puts(out, NUMFMT_HELP); return 0; }
                else { puts(out, "numfmt (Novus OS nsh) 1.0\n"); return 0; }
                i += 1;
                continue;
            }
            /* --header has an optional argument: only the =N form attaches. */
            if id == 12 {
                if has_eq {
                    let v = &body[eq + 1..];
                    match parse_u128(v) {
                        Some(n) if n > 0 && n <= u32::MAX as u128 => o.header = n as u32,
                        _ => return err_val(out, "invalid header value", v),
                    }
                } else {
                    o.header = 1;
                }
                i += 1;
                continue;
            }
            let v: &[u8] = if has_eq {
                &body[eq + 1..]
            } else {
                if i + 1 >= cmd.argc {
                    puts(out, "numfmt: option '--");
                    putb(out, cname);
                    puts(out, "' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                i += 1;
                cmd.argv[i]
            };
            match id {
                0 => match parse_unit(v) {
                    Some(u) => o.from = u,
                    None => return invalid_arg(out, v, "--from", &FROM_VALUES),
                },
                1 => match parse_unit_size(v) {
                    Some(n) => o.from_unit = n,
                    None => return err_val(out, "invalid unit size:", v),
                },
                2 => match parse_to_unit(v) {
                    Some(u) => o.to = u,
                    None => return invalid_arg(out, v, "--to", &TO_VALUES),
                },
                3 => match parse_unit_size(v) {
                    Some(n) => o.to_unit = n,
                    None => return err_val(out, "invalid unit size:", v),
                },
                4 => match parse_round(v) {
                    Some(r) => o.round = r,
                    None => return invalid_arg(out, v, "--round", &ROUND_VALUES),
                },
                5 => match parse_i32(v) {
                    Some(n) if n != 0 => {
                        if n < 0 { o.align_left = true; o.padding = -n; } else { o.padding = n; }
                    }
                    _ => return err_val(out, "invalid padding value", v),
                },
                6 => {
                    if v.len() > 16 { return err(out, "suffix too long"); }
                    o.suffix[..v.len()].copy_from_slice(v);
                    o.suffix_len = v.len();
                }
                8 => {
                    if v.len() > 1 { return err(out, "the delimiter must be a single character"); }
                    o.delim = if v.is_empty() { 0 } else { v[0] };
                    o.delim_set = !v.is_empty();
                }
                9 => {
                    if o.nranges > 0 {
                        return err(out, "multiple field specifications");
                    }
                    let code = parse_fields(v, &mut o);
                    if code != FIELDS_OK { return field_err(out, code, v); }
                }
                13 => {
                    if v.len() > FMT_CAP { return err(out, "format string too long"); }
                    o.fmt_raw[..v.len()].copy_from_slice(v);
                    o.fmt_raw_len = v.len();
                    o.has_fmt = true;
                }
                14 => match parse_invalid(v) {
                    Some(m) => o.invalid = m,
                    None => return invalid_arg(out, v, "--invalid", &INVALID_VALUES),
                },
                _ => {}
            }
            i += 1;
            continue;
        }
        if a == b"-z" {
            o.zero_term = true;
        } else if a.len() > 2 && a[0] == b'-' && a[1] == b'd' {
            let v = &a[2..];
            if v.len() > 1 { return err(out, "the delimiter must be a single character"); }
            o.delim = v[0];
            o.delim_set = true;
        } else if a == b"-d" {
            if i + 1 >= cmd.argc {
                puts(out, "numfmt: option requires an argument -- 'd'\n");
                return 1;
            }
            i += 1;
            let v = cmd.argv[i];
            if v.len() > 1 { return err(out, "the delimiter must be a single character"); }
            o.delim = if v.is_empty() { 0 } else { v[0] };
            o.delim_set = !v.is_empty();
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

    if o.has_fmt && o.grouping {
        return err(out, "--grouping cannot be combined with --format");
    }
    if o.debug && o.from == UnitMode::None && o.to == UnitMode::None
        && !o.grouping && o.padding == 0 && !o.has_fmt
    {
        puts(out, "numfmt: no conversion option specified\n");
    }
    if o.has_fmt {
        if !parse_format(&mut o, out) { return 1; }
    }
    if o.grouping {
        if o.to != UnitMode::None {
            return err(out, "grouping cannot be combined with --to");
        }
        /* Novus runs in the C locale, whose thousands separator is empty, so
         * `--grouping` inserts nothing -- the same output GNU numfmt gives
         * under LC_ALL=C.  The option stays accepted so scripts remain
         * portable; --debug reports the no-op like GNU does. */
        if o.debug {
            puts(out, "numfmt: grouping has no effect in this locale\n");
        }
    }
    o.grouping = false;
    if o.debug && o.header > 0 && nops > 0 {
        puts(out, "numfmt: --header ignored with command-line input\n");
    }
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
    if o.debug && o.any_invalid {
        puts(out, "numfmt: failed to convert some of the input numbers\n");
    }
    o.rc
}
