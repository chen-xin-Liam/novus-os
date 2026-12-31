//! `seq`: print a sequence of numbers.
//!
//! nsh had no `seq` builtin, so common loops and generators failed with
//! "seq: command not found". Numbers are parsed as exact fixed-point decimals
//! into a scaled `i128` (up to 18 fractional digits), so ordinary decimal
//! sequences such as `seq 0.1 0.1 0.3` do not accumulate binary floating-point
//! error. The builtin supports GNU's FIRST/INCREMENT/LAST operand forms,
//! `-s/--separator` and `-w/--equal-width`.

use super::cut::quote_to;
use super::cmds::PfFloat;
use super::{Cmd, Sink, Stdin};

const SEQ_TRY: &[u8] = b"Try 'seq --help' for more information.\n";
const SEQ_HELP_USAGE: &[u8] = b"Usage: seq [OPTION]... LAST\n  or:  seq [OPTION]... FIRST LAST\n  or:  seq [OPTION]... FIRST INCREMENT LAST\nPrint numbers from FIRST to LAST, in steps of INCREMENT.\n\nMandatory arguments to long options are mandatory for short options too.\n  -f, --format=FORMAT      use printf style floating-point FORMAT\n  -s, --separator=STRING   use STRING to separate numbers (default: \\n)\n  -w, --equal-width        equalize width by padding with leading zeroes\n      --help     display this help and exit\n      --version  output version information and exit\n\nIf FIRST or INCREMENT is omitted, it defaults to 1.  That is, an\nomitted INCREMENT defaults to 1 even when LAST is smaller than FIRST.\nThe sequence of numbers ends when the sum of the current number and\nINCREMENT would become greater than LAST.\nFIRST, INCREMENT, and LAST are interpreted as floating point values.\nINCREMENT is usually positive if FIRST is smaller than LAST, and\nINCREMENT is usually negative if FIRST is greater than LAST.\nINCREMENT must not be 0; none of FIRST, INCREMENT and LAST may be NaN.\nFORMAT must be suitable for printing one argument of type 'double';\nit defaults to %.PRECf if FIRST, INCREMENT, and LAST are all fixed point\ndecimal numbers with maximum precision PREC, and to %g otherwise.\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/seq>\nor available locally via: info '(coreutils) seq invocation'\n";
const MAX_SCALE: u32 = 18;
const FMT_MAX: usize = 80;

#[derive(Clone, Copy)]
struct Dec {
    val: i128,
    scale: u32,
    /* GNU scan_arg's print width: input length ignoring leading blanks and
       '+', with '.' and exponent adjustments (keeps leading zeroes). */
    width: usize,
    /* GNU scan_arg's precision: number of fixed-point digits, or 0 for
       integer/hex operands; `prec_inf` records INT_MAX (hex `0x...` with a
       '.' or a lowercase 'p' exponent), which selects default `%g`. */
    precision: u32,
    prec_inf: bool,
    neg_zero: bool,
    /* -1 for -inf, +1 for +inf, 0 for a finite value. */
    inf: i8,
}

#[derive(Clone, Copy)]
enum NumErr {
    Invalid,
    Nan,
}

fn is_blank(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\n' || b == b'\r' || b == 0x0b || b == 0x0c
}

fn all_digits_p(s: &[u8]) -> bool {
    !s.is_empty() && s.iter().all(|&b| is_digit(b))
}

fn cmp_digit_bytes(a: &[u8], b: &[u8]) -> i32 {
    if a.len() < b.len() {
        return -1;
    }
    if a.len() > b.len() {
        return 1;
    }
    let mut i = 0usize;
    while i < a.len() {
        if a[i] < b[i] {
            return -1;
        }
        if a[i] > b[i] {
            return 1;
        }
        i += 1;
    }
    0
}

fn trim_leading_zeros(s: &[u8]) -> &[u8] {
    let mut i = 0usize;
    while i + 1 < s.len() && s[i] == b'0' {
        i += 1;
    }
    &s[i..]
}

fn fast_step_value(s: &[u8]) -> Option<u32> {
    if !all_digits_p(s) {
        return None;
    }
    let t = trim_leading_zeros(s);
    if t.len() > 3 {
        return None;
    }
    let mut v = 0u32;
    for &b in t {
        v = v * 10 + (b - b'0') as u32;
    }
    if v >= 1 && v <= 200 {
        Some(v)
    } else {
        None
    }
}

const FAST_MAX: usize = 512;

/// GNU seq_fast: print arbitrary-precision non-negative decimal integers from
/// `a` to `b` in steps of `step` (1..=200), with a single-byte separator.
/// Returns false only when an operand exceeds the local digit buffer, so the
/// caller can fall back to the general scanner.
fn seq_fast_digits(
    out: &mut dyn Sink,
    a: &[u8],
    b: &[u8],
    step: u32,
    sep: u8,
) -> bool {
    let a = trim_leading_zeros(a);
    let b = trim_leading_zeros(b);
    if a.len() > FAST_MAX - 2 || b.len() > FAST_MAX - 2 {
        return false;
    }
    let mut buf = [0u8; FAST_MAX];
    let mut start = FAST_MAX - a.len();
    buf[start..].copy_from_slice(a);
    if cmp_digit_bytes(&buf[start..], b) > 0 {
        return true;
    }
    loop {
        out.write(&buf[start..]);
        let ord = cmp_digit_bytes(&buf[start..], b);
        if ord == 0 {
            break;
        }
        let mut idx = FAST_MAX;
        let mut carry = step;
        while carry > 0 {
            if idx == start {
                if start == 0 {
                    return true;
                }
                start -= 1;
                buf[start] = b'0';
            }
            idx -= 1;
            let sum = (buf[idx] - b'0') as u32 + carry;
            buf[idx] = b'0' + (sum % 10) as u8;
            carry = sum / 10;
        }
        if cmp_digit_bytes(&buf[start..], b) > 0 {
            break;
        }
        out.write(&[sep]);
    }
    out.write(b"\n");
    true
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn pow10(n: u32) -> Option<i128> {
    let mut v: i128 = 1;
    let mut k = 0;
    while k < n {
        v = v.checked_mul(10)?;
        k += 1;
    }
    Some(v)
}

fn is_digit(b: u8) -> bool {
    b >= b'0' && b <= b'9'
}

/// Print width that GNU seq's scan_arg computes for a decimal/exponent
/// operand.  Spaces and '+' are ignored; leading zeroes are significant and
/// a '.' or exponent adjusts the width to match the fixed-point form.
fn dec_width(s: &[u8]) -> usize {
    let mut st = 0usize;
    while st < s.len() && (s[st] == b' ' || s[st] == b'\t' || s[st] == b'\n'
        || s[st] == b'\r' || s[st] == 0x0b || s[st] == 0x0c || s[st] == b'+')
    {
        st += 1;
    }
    let arg = &s[st..];
    let mut dot: Option<usize> = None;
    let mut epos: Option<usize> = None;
    let mut k = 0usize;
    while k < arg.len() {
        if dot.is_none() && arg[k] == b'.' {
            dot = Some(k);
        }
        if arg[k] == b'e' || arg[k] == b'E' {
            epos = Some(k);
            break;
        }
        k += 1;
    }
    let mut width = arg.len() as i64;
    let mut fraction_len = 0i64;
    if let Some(d) = dot {
        let mut q = d + 1;
        while q < arg.len() && is_digit(arg[q]) {
            q += 1;
        }
        fraction_len = (q - (d + 1)) as i64;
        if fraction_len == 0 {
            width -= 1;
        } else if d == 0 || !is_digit(arg[d - 1]) {
            width += 1;
        }
    }
    if let Some(e) = epos {
        let mut exp: i64 = 0;
        let mut q = e + 1;
        let mut neg = false;
        if q < arg.len() && (arg[q] == b'+' || arg[q] == b'-') {
            neg = arg[q] == b'-';
            q += 1;
        }
        while q < arg.len() && is_digit(arg[q]) {
            exp = exp * 10 + (arg[q] - b'0') as i64;
            q += 1;
        }
        if neg {
            exp = -exp;
        }
        width -= (arg.len() - e) as i64;
        if exp < 0 {
            if let Some(d) = dot {
                if e == d + 1 {
                    width += 1;
                }
            } else {
                width += 1;
            }
            width += -exp;
        } else {
            let prec = fraction_len - fraction_len.min(exp);
            if dot.is_some() && prec == 0 && fraction_len > 0 {
                width -= 1;
            }
            let used = fraction_len.min(exp);
            width += exp - used;
        }
    }
    if width < 0 { 0 } else { width as usize }
}

/// Parse a decimal/exponent or hexadecimal floating operand (`+`/`-`,
/// digits, optional fraction, optional exponent) into an exact scaled
/// integer. Trailing fractional zeros are preserved in `scale`, because GNU
/// seq uses the precision of FIRST and INCREMENT for the printed values
/// (`seq 1.0 3` prints `1.0`, `2.0`, `3.0`).  Leading C-locale whitespace is
/// accepted like strtold; inf, nan and hex operands are recognized too.
fn parse_dec(s: &[u8]) -> Result<Dec, NumErr> {
    if s.is_empty() {
        return Err(NumErr::Invalid);
    }
    let mut i = 0usize;
    while i < s.len() && is_blank(s[i]) {
        i += 1;
    }
    if i >= s.len() {
        return Err(NumErr::Invalid);
    }
    let mut neg = false;
    if s[i] == b'+' || s[i] == b'-' {
        neg = s[i] == b'-';
        i += 1;
        if i == s.len() {
            return Err(NumErr::Invalid);
        }
    }
    if s.len() - i >= 3 && s[i..i + 3].eq_ignore_ascii_case(b"inf") {
        let mut j = i + 3;
        if s.len() - j >= 5 && s[j..j + 5].eq_ignore_ascii_case(b"inity") {
            j += 5;
        }
        if j != s.len() {
            return Err(NumErr::Invalid);
        }
        return Ok(Dec {
            val: 0,
            scale: 0,
            width: 0,
            precision: 0,
            prec_inf: false,
            neg_zero: false,
            inf: if neg { -1 } else { 1 },
        });
    }
    if s.len() - i >= 3 && s[i..i + 3].eq_ignore_ascii_case(b"nan") {
        let mut j = i + 3;
        if j < s.len() && s[j] == b'(' {
            j += 1;
            let mut closed = false;
            while j < s.len() {
                let c = s[j];
                if c == b')' {
                    j += 1;
                    closed = true;
                    break;
                }
                if c.is_ascii_alphanumeric() || c == b'_' {
                    j += 1;
                } else {
                    return Err(NumErr::Invalid);
                }
            }
            if !closed {
                return Err(NumErr::Invalid);
            }
        }
        if j != s.len() {
            return Err(NumErr::Invalid);
        }
        return Err(NumErr::Nan);
    }
    if i + 1 < s.len() && s[i] == b'0' && (s[i + 1] == b'x' || s[i + 1] == b'X') {
        /* GNU scan_arg leaves width at zero for hex operands and marks
           precision INT_MAX when a '.' or a lowercase 'p' appears (else 0).
           Reuse cmds' strtold-compatible hex parser for the exact value. */
        let mut t = 0usize;
        while t < s.len() && (is_blank(s[t]) || s[t] == b'+') {
            t += 1;
        }
        let arg = &s[t..];
        let mut has_dot = false;
        let mut has_lower_p = false;
        for &c in arg {
            if c == b'.' {
                has_dot = true;
            }
            if c == b'p' {
                has_lower_p = true;
            }
        }
        let (pf, trailing) = match super::cmds::pf_float_parse(Some(s)) {
            Some(v) => v,
            None => return Err(NumErr::Invalid),
        };
        if trailing {
            return Err(NumErr::Invalid);
        }
        match pf {
            PfFloat::Inf(nv) => {
                return Ok(Dec {
                    val: 0,
                    scale: 0,
                    width: 0,
                    precision: 0,
                    prec_inf: false,
                    neg_zero: false,
                    inf: if nv { -1 } else { 1 },
                })
            }
            PfFloat::Nan(_) => return Err(NumErr::Nan),
            PfFloat::Num(nv, mant, exp10) => {
                let mut m = mant;
                let sc: u32;
                if exp10 >= 0 {
                    let mut k = exp10;
                    while k > 0 {
                        m = match m.checked_mul(10) {
                            Some(v) => v,
                            None => return Err(NumErr::Invalid),
                        };
                        k -= 1;
                    }
                    sc = 0;
                } else {
                    let q = (-exp10) as u32;
                    if q > MAX_SCALE {
                        return Err(NumErr::Invalid);
                    }
                    sc = q;
                }
                if m > i128::MAX as u128 {
                    return Err(NumErr::Invalid);
                }
                let mut v = m as i128;
                if nv {
                    v = -v;
                }
                return Ok(Dec {
                    val: v,
                    scale: sc,
                    width: 0,
                    precision: 0,
                    prec_inf: has_dot || has_lower_p,
                    neg_zero: nv && v == 0,
                    inf: 0,
                });
            }
        }
    }
    let mut digits: i128 = 0;
    let mut any = false;
    while i < s.len() && is_digit(s[i]) {
        any = true;
        digits = match digits
            .checked_mul(10)
            .and_then(|v| v.checked_add((s[i] - b'0') as i128))
        {
            Some(v) => v,
            None => return Err(NumErr::Invalid),
        };
        i += 1;
    }
    let mut frac: u32 = 0;
    if i < s.len() && s[i] == b'.' {
        i += 1;
        while i < s.len() && is_digit(s[i]) {
            any = true;
            digits = match digits
                .checked_mul(10)
                .and_then(|v| v.checked_add((s[i] - b'0') as i128))
            {
                Some(v) => v,
                None => return Err(NumErr::Invalid),
            };
            frac = match frac.checked_add(1) {
                Some(v) => v,
                None => return Err(NumErr::Invalid),
            };
            if frac > MAX_SCALE {
                return Err(NumErr::Invalid);
            }
            i += 1;
        }
    }
    if !any {
        return Err(NumErr::Invalid);
    }
    let mut exp: i32 = 0;
    if i < s.len() && (s[i] == b'e' || s[i] == b'E') {
        i += 1;
        let mut eneg = false;
        if i < s.len() && (s[i] == b'+' || s[i] == b'-') {
            eneg = s[i] == b'-';
            i += 1;
        }
        if i == s.len() || !is_digit(s[i]) {
            return Err(NumErr::Invalid);
        }
        while i < s.len() && is_digit(s[i]) {
            exp = match exp
                .checked_mul(10)
                .and_then(|v| v.checked_add((s[i] - b'0') as i32))
            {
                Some(v) => v,
                None => return Err(NumErr::Invalid),
            };
            if exp > 1000 {
                return Err(NumErr::Invalid);
            }
            i += 1;
        }
        if eneg {
            exp = -exp;
        }
    }
    if i != s.len() {
        return Err(NumErr::Invalid);
    }
    let mut scale: i32 = frac as i32 - exp;
    let val = if scale < 0 {
        let mul = (-scale) as u32;
        scale = 0;
        match pow10(mul).and_then(|p| digits.checked_mul(p)) {
            Some(v) => v,
            None => return Err(NumErr::Invalid),
        }
    } else {
        digits
    };
    if scale as u32 > MAX_SCALE {
        return Err(NumErr::Invalid);
    }
    let signed = if neg {
        match val.checked_neg() {
            Some(v) => v,
            None => return Err(NumErr::Invalid),
        }
    } else {
        val
    };
    Ok(Dec {
        val: signed,
        scale: scale as u32,
        width: dec_width(s),
        precision: scale as u32,
        prec_inf: false,
        neg_zero: neg && signed == 0,
        inf: 0,
    })
}

fn scale_to(d: Dec, target: u32) -> Option<i128> {
    if target < d.scale {
        return None;
    }
    d.val.checked_mul(pow10(target - d.scale)?)
}

/// Format `val / 10^scale` in plain fixed-point notation.  `neg_zero`
/// renders a zero first term as `-0`/`-0.0` like a negative long double.
fn format_fixed(val: i128, scale: u32, neg_zero: bool, buf: &mut [u8; FMT_MAX]) -> usize {
    let mut neg = neg_zero;
    let mut mag = val;
    if mag < 0 {
        neg = true;
        mag = -mag;
    }
    let div = pow10(scale).unwrap_or(1);
    let int_part = mag / div;
    let frac_part = mag % div;
    let mut rev = [0u8; 40];
    let mut rn = 0usize;
    let mut v = int_part;
    if v == 0 {
        rev[0] = b'0';
        rn = 1;
    } else {
        while v > 0 {
            rev[rn] = b'0' + (v % 10) as u8;
            v /= 10;
            rn += 1;
        }
    }
    let mut n = 0usize;
    if neg {
        buf[n] = b'-';
        n += 1;
    }
    while rn > 0 {
        rn -= 1;
        buf[n] = rev[rn];
        n += 1;
    }
    if scale > 0 {
        buf[n] = b'.';
        n += 1;
        let mut fdiv = div / 10;
        let mut f = frac_part;
        let mut k = 0u32;
        while k < scale {
            let d = if fdiv > 0 { (f / fdiv) as u8 } else { 0 };
            if fdiv > 0 {
                f %= fdiv;
                fdiv /= 10;
            }
            buf[n] = b'0' + d;
            n += 1;
            k += 1;
        }
    }
    n
}

fn write_padded(out: &mut dyn Sink, val: i128, scale: u32, width: usize, neg_zero: bool) {
    let mut buf = [0u8; FMT_MAX];
    let n = format_fixed(val, scale, neg_zero, &mut buf);
    if n >= width || width > FMT_MAX {
        out.write(&buf[..n]);
        return;
    }
    let mut pad = width - n;
    if val < 0 || neg_zero {
        out.write(&[b'-']);
        /* Skip the '-' in the formatted buffer while inserting zeros. */
        while pad > 0 {
            out.write(&[b'0']);
            pad -= 1;
        }
        out.write(&buf[1..n]);
    } else {
        while pad > 0 {
            out.write(&[b'0']);
            pad -= 1;
        }
        out.write(&buf[..n]);
    }
}

fn numeric_operand_start(a: &[u8]) -> bool {
    if a.len() < 2 || a[0] != b'-' {
        return false;
    }
    is_digit(a[1]) || a[1] == b'.'
}

/// Parsed `seq -f FORMAT` specification.  GNU seq accepts exactly one
/// floating conversion (after optional flags, width, precision and `L`
/// length modifier) plus literal text and `%%` escapes; backslashes are
/// ordinary bytes because seq does not interpret C escapes in the format.
#[derive(Clone, Copy)]
struct SeqFmt {
    start: usize,
    end: usize,
    conv: u8,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
}

fn seq_fmt_err_head(out: &mut dyn Sink, fmt: &[u8], tail: &[u8]) {
    puts(out, "seq: format ");
    quote_to(out, fmt);
    out.write(tail);
}

fn parse_seq_fmt(fmt: &[u8], out: &mut dyn Sink) -> Option<SeqFmt> {
    let n = fmt.len();
    /* Prefix scan: skip literal bytes and `%%`, stopping at the first real
       conversion.  GNU long_double_format reports "no % directive" if none. */
    let mut i = 0usize;
    loop {
        if i >= n {
            seq_fmt_err_head(out, fmt, b" has no % directive\n");
            return None;
        }
        if fmt[i] == b'%' && (i + 1 >= n || fmt[i + 1] != b'%') {
            break;
        }
        if fmt[i] == b'%' {
            i += 2;
        } else {
            i += 1;
        }
    }
    let start = i;
    i += 1;
    let mut plus = false;
    let mut space = false;
    let mut alt = false;
    let mut left = false;
    let mut zero = false;
    while i < n {
        match fmt[i] {
            b'-' => left = true,
            b'+' => plus = true,
            b' ' => space = true,
            b'#' => alt = true,
            b'0' => zero = true,
            b'\'' => { /* C-locale thousands flag: accepted, no grouping */ }
            _ => break,
        }
        i += 1;
    }
    let mut width = 0usize;
    while i < n && is_digit(fmt[i]) {
        width = width
            .saturating_mul(10)
            .saturating_add((fmt[i] - b'0') as usize)
            .min(1_000_000);
        i += 1;
    }
    let mut prec: Option<usize> = None;
    if i < n && fmt[i] == b'.' {
        i += 1;
        let mut p = 0usize;
        while i < n && is_digit(fmt[i]) {
            p = p
                .saturating_mul(10)
                .saturating_add((fmt[i] - b'0') as usize)
                .min(1_000_000);
            i += 1;
        }
        prec = Some(p);
    }
    /* GNU allows at most one `L` length modifier. */
    if i < n && fmt[i] == b'L' {
        i += 1;
    }
    if i >= n {
        seq_fmt_err_head(out, fmt, b" ends in %\n");
        return None;
    }
    let conv = fmt[i];
    if !matches!(conv, b'a' | b'A' | b'e' | b'E' | b'f' | b'F' | b'g' | b'G') {
        puts(out, "seq: format ");
        quote_to(out, fmt);
        puts(out, " has unknown %");
        out.write(&[conv]);
        puts(out, " directive\n");
        return None;
    }
    i += 1;
    let end = i;
    /* Suffix scan: any later real conversion (even a trailing bare `%`) is
       "too many % directives". */
    while i < n {
        if fmt[i] == b'%' && (i + 1 >= n || fmt[i + 1] != b'%') {
            seq_fmt_err_head(out, fmt, b" has too many % directives\n");
            return None;
        }
        if fmt[i] == b'%' {
            i += 2;
        } else {
            i += 1;
        }
    }
    Some(SeqFmt {
        start,
        end,
        conv,
        plus,
        space,
        alt,
        width,
        left,
        zero,
        prec,
    })
}

fn emit_seq_literals(out: &mut dyn Sink, part: &[u8]) {
    let mut k = 0usize;
    while k < part.len() {
        if part[k] == b'%' && k + 1 < part.len() && part[k + 1] == b'%' {
            out.write(b"%");
            k += 2;
        } else {
            out.write(&part[k..k + 1]);
            k += 1;
        }
    }
}

/// Small fixed capture used to compare the formatted rounding of the
/// next (out-of-range) term with LAST, mirroring GNU seq's extra-number
/// check for formats like `%.0f`.  Oversized fields fall back to direct
/// streaming formatting.
struct SeqCap {
    buf: [u8; 512],
    len: usize,
    over: bool,
}

impl SeqCap {
    fn new() -> SeqCap {
        SeqCap { buf: [0u8; 512], len: 0, over: false }
    }
}

impl Sink for SeqCap {
    fn write(&mut self, data: &[u8]) {
        if self.len + data.len() > self.buf.len() {
            self.over = true;
            return;
        }
        self.buf[self.len..self.len + data.len()].copy_from_slice(data);
        self.len += data.len();
    }
}

/// Round a scaled integer to the nearest multiple of `unit` (half to even),
/// used when an operand's display precision is lower than its exact scale
/// (e.g. hex operands whose GNU print precision is 0).
fn div_round_half_even(v: i128, unit: i128) -> i128 {
    if unit <= 1 {
        return v;
    }
    if v < 0 {
        return -div_round_half_even(-v, unit);
    }
    let q = v / unit;
    let r = v % unit;
    let twice = r.saturating_mul(2);
    if twice > unit || (twice == unit && (q & 1) == 1) {
        q + 1
    } else {
        q
    }
}

#[allow(clippy::too_many_arguments)]
fn seq_render(
    out: &mut dyn Sink,
    shown: i128,
    scale: u32,
    equal_width: bool,
    width: usize,
    sf: Option<SeqFmt>,
    neg_zero: bool,
    g_default: bool,
) {
    if let Some(sf) = sf {
        let mut vb = [0u8; FMT_MAX];
        let vn = format_fixed(shown, scale, neg_zero, &mut vb);
        super::cmds::seq_emit_float(
            out, sf.conv, sf.plus, sf.space, sf.alt, sf.width, sf.left,
            sf.zero, sf.prec, &vb[..vn],
        );
    } else if g_default {
        let mut vb = [0u8; FMT_MAX];
        let vn = format_fixed(shown, scale, neg_zero, &mut vb);
        super::cmds::seq_emit_float(
            out, b'g', false, false, false, 0, false, false, None, &vb[..vn],
        );
    } else if equal_width {
        write_padded(out, shown, scale, width, neg_zero);
    } else {
        let mut b = [0u8; FMT_MAX];
        let n = format_fixed(shown, scale, neg_zero, &mut b);
        out.write(&b[..n]);
    }
}

fn seq_emit_captured(
    out: &mut dyn Sink,
    fmt: Option<&[u8]>,
    sf: Option<SeqFmt>,
    cap: &SeqCap,
) {
    if let (Some(fmt), Some(sf)) = (fmt, sf) {
        emit_seq_literals(out, &fmt[..sf.start]);
        out.write(&cap.buf[..cap.len]);
        emit_seq_literals(out, &fmt[sf.end..]);
    } else {
        out.write(&cap.buf[..cap.len]);
    }
}

fn dec_trim_eq(bytes: &[u8], last: Dec) -> bool {
    let mut a = 0usize;
    let mut b = bytes.len();
    while a < b && (bytes[a] == b' ' || bytes[a] == b'\t') {
        a += 1;
    }
    while b > a && (bytes[b - 1] == b' ' || bytes[b - 1] == b'\t') {
        b -= 1;
    }
    let d = match parse_dec(&bytes[a..b]) {
        Ok(v) => v,
        Err(_) => return false,
    };
    if d.inf != 0 || last.inf != 0 {
        return d.inf == last.inf;
    }
    let sc = d.scale.max(last.scale);
    match (scale_to(d, sc), scale_to(last, sc)) {
        (Some(x), Some(y)) => x == y,
        _ => false,
    }
}

fn seq_scan_arg(out: &mut dyn Sink, arg: &[u8]) -> Option<Dec> {
    match parse_dec(arg) {
        Ok(d) => Some(d),
        Err(NumErr::Nan) => {
            puts(out, "seq: invalid ");
            quote_to(out, b"not-a-number");
            puts(out, " argument: ");
            quote_to(out, arg);
            out.write(b"\n");
            out.write(SEQ_TRY);
            None
        }
        Err(NumErr::Invalid) => {
            puts(out, "seq: invalid floating point argument: ");
            quote_to(out, arg);
            out.write(b"\n");
            out.write(SEQ_TRY);
            None
        }
    }
}

fn dec_cmp(a: Dec, b: Dec) -> i32 {
    if a.inf != 0 || b.inf != 0 {
        let ai = a.inf as i32;
        let bi = b.inf as i32;
        return if ai < bi { -1 } else if ai > bi { 1 } else { 0 };
    }
    let sc = a.scale.max(b.scale);
    match (scale_to(a, sc), scale_to(b, sc)) {
        (Some(x), Some(y)) => {
            if x < y { -1 } else if x > y { 1 } else { 0 }
        }
        _ => {
            if a.val < 0 && b.val >= 0 {
                return -1;
            }
            if a.val >= 0 && b.val < 0 {
                return 1;
            }
            if a.val == b.val {
                if a.scale == b.scale {
                    return 0;
                }
                let a_bigger = (a.val > 0) == (a.scale < b.scale);
                return if a_bigger { 1 } else { -1 };
            }
            if a.val < b.val { -1 } else { 1 }
        }
    }
}

pub(super) fn cmd_seq(
    _shell: &mut super::Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut sep: &[u8] = b"\n";
    let mut equal_width = false;
    let mut format_opt: Option<&[u8]> = None;
    let mut operands: [&[u8]; 3] = [b""; 3];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut only_operands = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if only_operands {
            if nops >= 3 {
                puts(out, "seq: extra operand ");
                quote_to(out, a);
                out.write(b"\n");
                out.write(SEQ_TRY);
                return 1;
            }
            operands[nops] = a;
            nops += 1;
            i += 1;
            continue;
        }
        if a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at = None;
            let mut k = 0;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let name: &[u8] = match eq_at {
                Some(k) => &body[..k],
                None => body,
            };
            let eq: Option<&[u8]> = match eq_at {
                Some(k) => Some(&body[k + 1..]),
                None => None,
            };
            let opts: [&[u8]; 5] = [b"equal-width", b"format", b"separator", b"help", b"version"];
            let mut found: Option<usize> = None;
            let mut count = 0usize;
            let mut q = 0usize;
            while q < opts.len() {
                if name.len() <= opts[q].len() && &opts[q][..name.len()] == name {
                    count += 1;
                    if found.is_none() {
                        found = Some(q);
                    }
                }
                q += 1;
            }
            if count == 0 {
                puts(out, "seq: unrecognized option '");
                out.write(a);
                puts(out, "'\n");
                out.write(SEQ_TRY);
                return 1;
            }
            if count > 1 {
                puts(out, "seq: option '");
                out.write(a);
                puts(out, "' is ambiguous; possibilities:");
                let mut z = 0usize;
                while z < opts.len() {
                    if name.len() <= opts[z].len() && &opts[z][..name.len()] == name {
                        puts(out, " '--");
                        out.write(opts[z]);
                        puts(out, "'");
                    }
                    z += 1;
                }
                puts(out, "\n");
                out.write(SEQ_TRY);
                return 1;
            }
            let which = found.unwrap();
            if which == 0 {
                if eq.is_some() {
                    puts(out, "seq: option '--equal-width' doesn't allow an argument\n");
                    out.write(SEQ_TRY);
                    return 1;
                }
                equal_width = true;
            } else if which == 1 || which == 2 {
                let val: &[u8];
                if let Some(v) = eq {
                    val = v;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    puts(out, "seq: option '--");
                    out.write(opts[which]);
                    puts(out, "' requires an argument\n");
                    out.write(SEQ_TRY);
                    return 1;
                }
                if which == 1 {
                    format_opt = Some(val);
                } else {
                    sep = val;
                }
            } else {
                if eq.is_some() {
                    puts(out, "seq: option '--");
                    out.write(opts[which]);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(SEQ_TRY);
                    return 1;
                }
                if which == 3 {
                    out.write(SEQ_HELP_USAGE);
                } else {
                    puts(out, "seq (Novus OS nsh) 1.0\n");
                }
                return 0;
            }
            i += 1;
            continue;
        }
        if numeric_operand_start(a) {
            only_operands = true;
            continue;
        }
        if a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                let ch = a[j];
                match ch {
                    b'w' => {
                        equal_width = true;
                        j += 1;
                    }
                    b's' => {
                        if j + 1 < a.len() {
                            sep = &a[j + 1..];
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            sep = cmd.argv[i];
                        } else {
                            puts(out, "seq: option requires an argument -- 's'\n");
                            out.write(SEQ_TRY);
                            return 1;
                        }
                        j = a.len();
                    }
                    b'f' => {
                        if j + 1 < a.len() {
                            format_opt = Some(&a[j + 1..]);
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            format_opt = Some(cmd.argv[i]);
                        } else {
                            puts(out, "seq: option requires an argument -- 'f'\n");
                            out.write(SEQ_TRY);
                            return 1;
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "seq: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(SEQ_TRY);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        /* Bare word operand: stop option processing so a later `-2` is an
         * operand rather than an option cluster. */
        only_operands = true;
    }

    let (first_s, inc_s, last_s): (&[u8], &[u8], &[u8]) = match nops {
        1 => (b"1", b"1", operands[0]),
        2 => (operands[0], b"1", operands[1]),
        3 => (operands[0], operands[1], operands[2]),
        _ => {
            puts(out, "seq: missing operand\n");
            out.write(SEQ_TRY);
            return 1;
        }
    };
    let seq_fmt = match format_opt {
        Some(fmt) => {
            let parsed = match parse_seq_fmt(fmt, out) {
                Some(v) => v,
                None => return 1,
            };
            if equal_width {
                puts(out, "seq: format string may not be specified when printing equal width strings\n");
                puts(out, "Try 'seq --help' for more information.\n");
                return 1;
            }
            Some(parsed)
        }
        None => None,
    };

    /* GNU seq_fast: arbitrary-precision digit-string stepping for the common
       plain-integer case (no -w/-f, single-byte separator, step 1..=200). */
    if !equal_width && seq_fmt.is_none() && sep.len() == 1 {
        let fast = match nops {
            1 if all_digits_p(operands[0]) => {
                Some(seq_fast_digits(out, b"1", operands[0], 1, sep[0]))
            }
            2 if all_digits_p(operands[0]) && all_digits_p(operands[1]) => {
                Some(seq_fast_digits(out, operands[0], operands[1], 1, sep[0]))
            }
            3 if all_digits_p(operands[0])
                && all_digits_p(operands[1])
                && all_digits_p(operands[2]) =>
            {
                match fast_step_value(operands[1]) {
                    Some(st) => Some(seq_fast_digits(out, operands[0], operands[2], st, sep[0])),
                    None => None,
                }
            }
            _ => None,
        };
        if let Some(true) = fast {
            return 0;
        }
    }

    let first = match seq_scan_arg(out, first_s) {
        Some(v) => v,
        None => return 1,
    };
    let step = match seq_scan_arg(out, inc_s) {
        Some(v) => v,
        None => return 1,
    };
    if step.inf == 0 && step.val == 0 {
        puts(out, "seq: invalid Zero increment value: ");
        quote_to(out, inc_s);
        out.write(b"\n");
        out.write(SEQ_TRY);
        return 1;
    }
    let last = match seq_scan_arg(out, last_s) {
        Some(v) => v,
        None => return 1,
    };

    /* Infinite operands have a finite, empty range in cases such as
       `seq inf 1`, `seq 1 -inf` or `seq 1 inf -inf`.  Non-empty infinite
       ranges are guarded instead of streaming forever. */
    if first.inf != 0 || step.inf != 0 || last.inf != 0 {
        let step_neg = if step.inf != 0 { step.inf < 0 } else { step.val < 0 };
        let out_of_range = if step_neg {
            dec_cmp(first, last) < 0
        } else {
            dec_cmp(last, first) < 0
        };
        if out_of_range {
            return 0;
        }
        puts(out, "seq: number out of range\n");
        return 1;
    }

    let g_default = first.prec_inf || step.prec_inf || last.prec_inf;
    let work = first.scale.max(step.scale).max(last.scale);
    let dbg_prec = first.precision.max(step.precision);
    let scale = if g_default { work } else { dbg_prec };
    let (mut cur, _f, s, l) = match (
        scale_to(first, work),
        scale_to(first, work),
        scale_to(step, work),
        scale_to(last, work),
    ) {
        (_, Some(f), Some(s), Some(l)) => (f, f, s, l),
        _ => {
            puts(out, "seq: number out of range\n");
            return 1;
        }
    };
    let unit = pow10(work - scale).unwrap_or(1);
    let mut width = 0usize;
    if equal_width && !g_default {
        /* GNU get_default_format: expand FIRST/LAST widths to the printed
           precision, accounting for a missing/extra decimal point. */
        let prec = scale as i64;
        let mut fw = first.width as i64 + (prec - first.precision as i64);
        let mut lw = last.width as i64 + (prec - last.precision as i64);
        if last.precision != 0 && prec == 0 {
            lw -= 1;
        }
        if last.precision == 0 && prec != 0 {
            lw += 1;
        }
        if first.precision == 0 && prec != 0 {
            fw += 1;
        }
        let w = if fw > lw { fw } else { lw };
        if w > 0 && w <= FMT_MAX as i64 {
            width = w as usize;
        } else if w > FMT_MAX as i64 {
            width = FMT_MAX;
        }
    }
    let first_neg_zero = first.neg_zero;
    let mut first_out = true;
    loop {
        if (s > 0 && cur > l) || (s < 0 && cur < l) {
            break;
        }
        if !first_out {
            out.write(sep);
        }
        first_out = false;
        let shown = if work > scale { div_round_half_even(cur, unit) } else { cur };
        let negz = first_neg_zero && cur == 0;
        let mut cap_cur = SeqCap::new();
        seq_render(&mut cap_cur, shown, scale, equal_width, width, seq_fmt, negz, g_default);
        if cap_cur.over {
            seq_render(out, shown, scale, equal_width, width, seq_fmt, negz, g_default);
        } else {
            seq_emit_captured(out, format_opt, seq_fmt, &cap_cur);
        }
        let next = match cur.checked_add(s) {
            Some(v) => v,
            None => {
                puts(out, "\nseq: number out of range\n");
                return 1;
            }
        };
        let next_out = (s > 0 && next > l) || (s < 0 && next < l);
        if !next_out {
            cur = next;
            continue;
        }
        /* GNU seq prints one extra rounded term when the first term past
         * LAST formats to a value equal to LAST but differs from the last
         * printed term (e.g. `seq -f %.0f 0.25 3` ends with 3). */
        let is_hex = matches!(seq_fmt, Some(sf) if matches!(sf.conv, b'a' | b'A'));
        if !is_hex {
            let next_shown = if work > scale { div_round_half_even(next, unit) } else { next };
            let mut cap_next = SeqCap::new();
            seq_render(&mut cap_next, next_shown, scale, equal_width, width, seq_fmt, false, g_default);
            if !cap_cur.over
                && !cap_next.over
                && cap_next.buf[..cap_next.len] != cap_cur.buf[..cap_cur.len]
                && dec_trim_eq(&cap_next.buf[..cap_next.len], last)
            {
                out.write(sep);
                seq_emit_captured(out, format_opt, seq_fmt, &cap_next);
            }
        }
        break;
    }
    if !first_out {
        out.write(b"\n");
    }
    0
}
