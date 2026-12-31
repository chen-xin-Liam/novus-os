//! Integer arithmetic expansion for `nsh`: `$(( expression ))`.
//!
//! `parse.rs` recognises the `$((` ... `))` form and hands the text between
//! the double parentheses to [`eval`], which returns the value as an `i64`
//! (`intmax_t` in a POSIX shell). Before this module nsh had no arithmetic at
//! all: `$((` was read as an ordinary `$( ... )` command substitution, so
//! `echo $((1+2))` tried to run a command named `(1+2)` and printed
//! "(1+2): command not found", and `echo $((1<<4))` even created a file
//! because the `>` inside was taken for a redirection.
//!
//! The grammar follows bash's arithmetic expansion, with `i64` wrapping
//! (two's-complement, like C on x86_64):
//!
//! * literals: decimal, `0x`/`0X` hex, leading-`0` octal, and `base#digits`
//!   for bases 2..64 (`2#101` is 5, `10#12` is 12, `16#ff` is 255);
//! * variables by bare name (`x + 1`) or `$x` / `${x}`; `$?` is the last
//!   command's status. A variable's value is itself an arithmetic expression
//!   (`x=1+2; echo $((x))` is 3) and an unset one is 0, exactly as in bash;
//! * `$( ... )` command substitution inside the expression (`$(echo 3) + 1`)
//!   and nested `$(( ... ))`;
//! * prefix `+ - ! ~`; power `**` (right associative, binds tighter than
//!   prefix `-`, so `-2**2` is -4); prefix and postfix `++`/`--` on
//!   a variable (`x++` yields the old value, `++x` the new one);
//! * `* / %`, `+ -`, `<< >>`, `< <= > >=`, `== !=`, `&`, `^`, `|`, `&&`,
//!   `||`, the conditional `c ? a : b` (only the chosen arm is evaluated),
//!   assignment `= += -= *= /= %= <<= >>= &= ^= |=` and the comma operator;
//! * `&&`, `||` and `?:` short-circuit: the arm that is not taken is parsed
//!   but not evaluated, so `$((0 && 1/0))` is 0 instead of an error.
//!
//! Errors (`division by 0`, a missing operand, a bad digit for the base, ...)
//! come back as a short description; the caller refuses the statement with
//! status 1 instead of letting a half-evaluated number through.

use super::scan;
use super::{Capture, Shell, Sink};

fn is_ws(c: u8) -> bool {
    c == b' ' || c == b'\t' || c == b'\n' || c == b'\r'
}

fn skip_ws(s: &[u8], p: &mut usize) {
    while *p < s.len() && is_ws(s[*p]) {
        *p += 1;
    }
}

fn is_name_start(c: u8) -> bool {
    c == b'_' || c.is_ascii_alphabetic()
}

fn is_name_char(c: u8) -> bool {
    c == b'_' || c.is_ascii_alphanumeric()
}

fn trim_ws(b: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut e = b.len();
    while a < e && is_ws(b[a]) {
        a += 1;
    }
    while e > a && is_ws(b[e - 1]) {
        e -= 1;
    }
    &b[a..e]
}

/// Format `v` in decimal into `buf`, returning the number of bytes written.
/// `i64::MIN` is handled through its two's-complement magnitude so the
/// negation cannot overflow.
pub fn fmt_i64(v: i64, buf: &mut [u8; 24]) -> usize {
    let mut mag: u64 = if v < 0 { v.wrapping_neg() as u64 } else { v as u64 };
    let mut tmp = [0u8; 20];
    let mut n = 0usize;
    if mag == 0 {
        tmp[0] = b'0';
        n = 1;
    }
    while mag > 0 {
        tmp[n] = b'0' + (mag % 10) as u8;
        mag /= 10;
        n += 1;
    }
    let mut len = 0usize;
    if v < 0 {
        buf[0] = b'-';
        len = 1;
    }
    while n > 0 {
        n -= 1;
        buf[len] = tmp[n];
        len += 1;
    }
    len
}

/// Evaluate the text of one `$(( ... ))` expansion.
pub fn eval(shell: &mut Shell, expr: &[u8]) -> Result<i64, &'static str> {
    eval_depth(shell, expr, 0)
}

fn eval_depth(shell: &mut Shell, expr: &[u8], depth: usize) -> Result<i64, &'static str> {
    if depth > 8 {
        return Err("expression recursion level exceeded");
    }
    let mut p = 0usize;
    let v = parse_comma(shell, expr, &mut p, depth, true)?;
    skip_ws(expr, &mut p);
    if p < expr.len() {
        return Err("syntax error in expression");
    }
    Ok(v)
}

/// Evaluate a variable's text: empty or unset is 0, anything else is read as
/// an arithmetic expression of its own (bash does the same, so `x=abc` makes
/// `$((x+1))` equal 1 - `abc` is an unset variable name).
fn eval_text(shell: &mut Shell, text: &[u8], depth: usize) -> Result<i64, &'static str> {
    let t = trim_ws(text);
    if t.is_empty() {
        return Ok(0);
    }
    eval_depth(shell, t, depth)
}

fn var_value(shell: &mut Shell, name: &[u8], depth: usize) -> Result<i64, &'static str> {
    let mut buf = [0u8; 64];
    let mut n = 0usize;
    let mut found = false;
    if let Some(v) = shell.get_var(name) {
        n = v.len().min(64);
        buf[..n].copy_from_slice(&v[..n]);
        found = true;
    }
    if !found && shell.opt_u {
        shell.raise_xerr(name, b"unbound variable");
        return Err("unbound variable");
    }
    eval_text(shell, &buf[..n], depth)
}

fn hex_val(b: u8) -> Option<u32> {
    match b {
        b'0'..=b'9' => Some((b - b'0') as u32),
        b'a'..=b'f' => Some((b - b'a') as u32 + 10),
        b'A'..=b'F' => Some((b - b'A') as u32 + 10),
        _ => None,
    }
}

fn digit_val(b: u8, base: u32) -> Option<u32> {
    let d = if b.is_ascii_digit() {
        (b - b'0') as u32
    } else if b.is_ascii_lowercase() {
        (b - b'a') as u32 + 10
    } else if b.is_ascii_uppercase() {
        if base <= 36 {
            (b - b'A') as u32 + 10
        } else {
            (b - b'A') as u32 + 36
        }
    } else if b == b'@' {
        62
    } else if b == b'_' {
        63
    } else {
        return None;
    };
    if d < base {
        Some(d)
    } else {
        None
    }
}

fn parse_int_token(tok: &[u8]) -> Result<u64, &'static str> {
    if tok.is_empty() {
        return Err("operand expected");
    }
    if tok.len() > 2 && tok[0] == b'0' && (tok[1] == b'x' || tok[1] == b'X') {
        let mut v: u64 = 0;
        for &b in &tok[2..] {
            let d = hex_val(b).ok_or("value too great for base")?;
            v = v.wrapping_mul(16).wrapping_add(d as u64);
        }
        return Ok(v);
    }
    if let Some(hash) = tok.iter().position(|&b| b == b'#') {
        let base_tok = &tok[..hash];
        let digits = &tok[hash + 1..];
        if base_tok.is_empty() || digits.is_empty() {
            return Err("invalid number");
        }
        let mut base: u32 = 0;
        for &b in base_tok {
            if !b.is_ascii_digit() {
                return Err("invalid number");
            }
            base = base * 10 + (b - b'0') as u32;
            if base > 64 {
                return Err("invalid arithmetic base");
            }
        }
        if base < 2 {
            return Err("invalid arithmetic base");
        }
        let mut v: u64 = 0;
        for &b in digits {
            let d = digit_val(b, base).ok_or("value too great for base")?;
            v = v.wrapping_mul(base as u64).wrapping_add(d as u64);
        }
        return Ok(v);
    }
    if tok[0] == b'0' && tok.len() > 1 {
        let mut v: u64 = 0;
        for &b in &tok[1..] {
            if !(b'0'..=b'7').contains(&b) {
                return Err("value too great for base");
            }
            v = v.wrapping_mul(8).wrapping_add((b - b'0') as u64);
        }
        return Ok(v);
    }
    let mut v: u64 = 0;
    for &b in tok {
        if !b.is_ascii_digit() {
            return Err("syntax error in expression");
        }
        v = v.wrapping_mul(10).wrapping_add((b - b'0') as u64);
    }
    Ok(v)
}

fn parse_number(s: &[u8], p: &mut usize) -> Result<i64, &'static str> {
    let start = *p;
    let mut q = start;
    while q < s.len() && (s[q].is_ascii_alphanumeric() || s[q] == b'#' || s[q] == b'@' || s[q] == b'_') {
        q += 1;
    }
    let tok = &s[start..q];
    *p = q;
    parse_int_token(tok).map(|u| u as i64)
}

fn parse_comma(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_assign(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p < s.len() && s[*p] == b',' {
            *p += 1;
            v = parse_assign(sh, s, p, depth, live)?;
        } else {
            return Ok(v);
        }
    }
}

/// Store one arithmetic result into a shell variable. Names longer than the
/// shell's 16-byte identifier slot cannot exist in the table anyway.
fn store_arith_var(sh: &mut Shell, name: &[u8], v: i64) -> Result<(), &'static str> {
    if name.len() <= 16 {
        if sh.is_var_readonly(name) {
            return Err("readonly variable");
        }
        let mut buf = [0u8; 24];
        let n = fmt_i64(v, &mut buf);
        sh.set_var(name, &buf[..n]);
    }
    Ok(())
}

fn parse_assign(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let save = *p;
    skip_ws(s, p);
    if *p < s.len() && is_name_start(s[*p]) {
        let start = *p;
        let mut q = *p + 1;
        while q < s.len() && is_name_char(s[q]) {
            q += 1;
        }
        let mut r = q;
        while r < s.len() && is_ws(s[r]) {
            r += 1;
        }
        let mut op: u8 = 0;
        let mut oplen = 0usize;
        if r < s.len() {
            let c = s[r];
            if c == b'=' && !(r + 1 < s.len() && s[r + 1] == b'=') {
                op = b'=';
                oplen = 1;
            } else if r + 1 < s.len() && s[r + 1] == b'=' {
                match c {
                    b'+' | b'-' | b'*' | b'/' | b'%' | b'&' | b'^' | b'|' => {
                        op = c;
                        oplen = 2;
                    }
                    b'<' if r + 2 < s.len() && s[r + 2] == b'=' => {
                        op = b'<';
                        oplen = 3;
                    }
                    b'>' if r + 2 < s.len() && s[r + 2] == b'=' => {
                        op = b'>';
                        oplen = 3;
                    }
                    _ => {}
                }
            }
        }
        if op != 0 {
            let name = &s[start..q];
            *p = r + oplen;
            /* Bash reads the left operand before evaluating the right side
             * of a compound assignment: `x=2; x += ++x` is 2+3=5, not
             * 3+3=6. Capture it before the recursive parse can change x. */
            let cur = if op == b'=' || !live {
                0
            } else {
                var_value(sh, name, depth + 1)?
            };
            let rhs = parse_assign(sh, s, p, depth, live)?;
            if !live {
                return Ok(0);
            }
            let v = match op {
                b'=' => rhs,
                b'+' => cur.wrapping_add(rhs),
                b'-' => cur.wrapping_sub(rhs),
                b'*' => cur.wrapping_mul(rhs),
                b'/' => {
                    if rhs == 0 {
                        return Err("division by 0");
                    }
                    cur.wrapping_div(rhs)
                }
                b'%' => {
                    if rhs == 0 {
                        return Err("division by 0");
                    }
                    cur.wrapping_rem(rhs)
                }
                b'&' => cur & rhs,
                b'^' => cur ^ rhs,
                b'|' => cur | rhs,
                b'<' => cur.wrapping_shl((rhs & 63) as u32),
                b'>' => cur.wrapping_shr((rhs & 63) as u32),
                _ => rhs,
            };
            store_arith_var(sh, name, v)?;
            return Ok(v);
        }
    }
    *p = save;
    parse_ternary(sh, s, p, depth, live)
}

fn parse_ternary(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let c = parse_lor(sh, s, p, depth, live)?;
    skip_ws(s, p);
    if *p < s.len() && s[*p] == b'?' {
        *p += 1;
        let a = parse_comma(sh, s, p, depth, live && c != 0)?;
        skip_ws(s, p);
        if *p >= s.len() || s[*p] != b':' {
            return Err("syntax error in expression");
        }
        *p += 1;
        let b = parse_assign(sh, s, p, depth, live && c == 0)?;
        if !live {
            return Ok(0);
        }
        return Ok(if c != 0 { a } else { b });
    }
    Ok(c)
}

fn parse_lor(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_land(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p + 1 < s.len() && s[*p] == b'|' && s[*p + 1] == b'|' {
            *p += 2;
            let r = parse_land(sh, s, p, depth, live && v == 0)?;
            if live {
                v = if v != 0 || r != 0 { 1 } else { 0 };
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_land(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_bor(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p + 1 < s.len() && s[*p] == b'&' && s[*p + 1] == b'&' {
            *p += 2;
            let r = parse_bor(sh, s, p, depth, live && v != 0)?;
            if live {
                v = if v != 0 && r != 0 { 1 } else { 0 };
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_bor(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_bxor(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p < s.len()
            && s[*p] == b'|'
            && !(*p + 1 < s.len() && (s[*p + 1] == b'|' || s[*p + 1] == b'='))
        {
            *p += 1;
            let r = parse_bxor(sh, s, p, depth, live)?;
            if live {
                v |= r;
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_bxor(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_band(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p < s.len() && s[*p] == b'^' && !(*p + 1 < s.len() && s[*p + 1] == b'=') {
            *p += 1;
            let r = parse_band(sh, s, p, depth, live)?;
            if live {
                v ^= r;
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_band(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_eq(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p < s.len()
            && s[*p] == b'&'
            && !(*p + 1 < s.len() && (s[*p + 1] == b'&' || s[*p + 1] == b'='))
        {
            *p += 1;
            let r = parse_eq(sh, s, p, depth, live)?;
            if live {
                v &= r;
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_eq(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_rel(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p + 1 < s.len() && s[*p] == b'=' && s[*p + 1] == b'=' {
            *p += 2;
            let r = parse_rel(sh, s, p, depth, live)?;
            if live {
                v = if v == r { 1 } else { 0 };
            }
        } else if *p + 1 < s.len() && s[*p] == b'!' && s[*p + 1] == b'=' {
            *p += 2;
            let r = parse_rel(sh, s, p, depth, live)?;
            if live {
                v = if v != r { 1 } else { 0 };
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_rel(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_shift(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p >= s.len() {
            return Ok(v);
        }
        let c = s[*p];
        let nxt = if *p + 1 < s.len() { s[*p + 1] } else { 0 };
        let (op, len): (u8, usize) = if c == b'<' && nxt == b'=' {
            (1, 2)
        } else if c == b'>' && nxt == b'=' {
            (3, 2)
        } else if c == b'<' && nxt != b'<' {
            (0, 1)
        } else if c == b'>' && nxt != b'>' {
            (2, 1)
        } else {
            return Ok(v);
        };
        *p += len;
        let r = parse_shift(sh, s, p, depth, live)?;
        if live {
            let res = match op {
                0 => v < r,
                1 => v <= r,
                2 => v > r,
                _ => v >= r,
            };
            v = if res { 1 } else { 0 };
        }
    }
}

fn parse_shift(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_add(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        let c = if *p < s.len() { s[*p] } else { 0 };
        let nxt = if *p + 1 < s.len() { s[*p + 1] } else { 0 };
        if (c == b'<' || c == b'>') && nxt == c {
            *p += 2;
            let r = parse_add(sh, s, p, depth, live)?;
            if live {
                let sh = (r & 63) as u32;
                v = if c == b'<' {
                    v.wrapping_shl(sh)
                } else {
                    v.wrapping_shr(sh)
                };
            }
        } else {
            return Ok(v);
        }
    }
}

fn parse_add(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_mul(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p >= s.len() {
            return Ok(v);
        }
        let c = s[*p];
        if c != b'+' && c != b'-' {
            return Ok(v);
        }
        if *p + 1 < s.len() && s[*p + 1] == b'=' {
            return Ok(v);
        }
        *p += 1;
        let r = parse_mul(sh, s, p, depth, live)?;
        if live {
            v = if c == b'+' { v.wrapping_add(r) } else { v.wrapping_sub(r) };
        }
    }
}

fn parse_mul(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let mut v = parse_unary(sh, s, p, depth, live)?;
    loop {
        skip_ws(s, p);
        if *p >= s.len() {
            return Ok(v);
        }
        let c = s[*p];
        if c != b'*' && c != b'/' && c != b'%' {
            return Ok(v);
        }
        let nxt = if *p + 1 < s.len() { s[*p + 1] } else { 0 };
        if c == b'*' && nxt == b'*' {
            return Ok(v);
        }
        if nxt == b'=' {
            return Ok(v);
        }
        *p += 1;
        let r = parse_unary(sh, s, p, depth, live)?;
        if live {
            v = match c {
                b'*' => v.wrapping_mul(r),
                b'/' => {
                    if r == 0 {
                        return Err("division by 0");
                    }
                    v.wrapping_div(r)
                }
                _ => {
                    if r == 0 {
                        return Err("division by 0");
                    }
                    v.wrapping_rem(r)
                }
            };
        }
    }
}

/// Read the variable token at `p` without moving past it.
fn peek_name<'a>(s: &'a [u8], p: usize) -> Option<&'a [u8]> {
    if p >= s.len() || !is_name_start(s[p]) {
        return None;
    }
    let mut q = p + 1;
    while q < s.len() && is_name_char(s[q]) {
        q += 1;
    }
    Some(&s[p..q])
}

/// Parse a primary with the increment/decrement forms Bash allows:
/// `x++` / `x--` yield the old value and then store the new one, while
/// `++x` / `--x` store first and yield the new value. Both attach only to a
/// bare variable token: `++$x` and `++(x)` stay two unary `+` operators and
/// `(x)++` is a syntax error, exactly as bash 5.3.20 parses them (probe472.sh,
/// prob472b.sh). Prefix forms bind as tightly as a primary so `++x**2` is
/// `(++x)**2`; postfix forms do the same for `x++**2`. A dead short-circuit
/// arm parses the lvalue but neither reads nor writes it. Wrapping follows the
/// rest of nsh's i64 arithmetic.
fn parse_inc_base(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    skip_ws(s, p);
    if *p + 1 < s.len() {
        let c = s[*p];
        if (c == b'+' || c == b'-') && s[*p + 1] == c {
            let save = *p;
            let mut q = *p + 2;
            skip_ws(s, &mut q);
            if let Some(name) = peek_name(s, q) {
                *p = q + name.len();
                if !live {
                    return Ok(0);
                }
                let cur = var_value(sh, name, depth + 1)?;
                let v = if c == b'+' {
                    cur.wrapping_add(1)
                } else {
                    cur.wrapping_sub(1)
                };
                store_arith_var(sh, name, v)?;
                return Ok(v);
            }
            *p = save;
        }
    }
    skip_ws(s, p);
    if let Some(name) = peek_name(s, *p) {
        let q = *p + name.len();
        let mut r = q;
        while r < s.len() && is_ws(s[r]) {
            r += 1;
        }
        if r + 1 < s.len()
            && ((s[r] == b'+' && s[r + 1] == b'+')
                || (s[r] == b'-' && s[r + 1] == b'-'))
        {
            *p = r + 2;
            if !live {
                return Ok(0);
            }
            let old = var_value(sh, name, depth + 1)?;
            let v = if s[r] == b'+' {
                old.wrapping_add(1)
            } else {
                old.wrapping_sub(1)
            };
            store_arith_var(sh, name, v)?;
            return Ok(old);
        }
        *p = q;
        if !live {
            return Ok(0);
        }
        return var_value(sh, name, depth + 1);
    }
    parse_primary(sh, s, p, depth, live)
}

fn parse_pow(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let base = parse_inc_base(sh, s, p, depth, live)?;
    skip_ws(s, p);
    if *p + 1 < s.len() && s[*p] == b'*' && s[*p + 1] == b'*' {
        *p += 2;
        let exp = parse_unary(sh, s, p, depth, live)?;
        if !live {
            return Ok(0);
        }
        if exp < 0 {
            return Err("exponent less than 0");
        }
        let mut r: i64 = 1;
        let mut b = base;
        let mut e = exp as u64;
        while e > 0 {
            if e & 1 != 0 {
                r = r.wrapping_mul(b);
            }
            e >>= 1;
            if e > 0 {
                b = b.wrapping_mul(b);
            }
        }
        return Ok(r);
    }
    Ok(base)
}

fn parse_unary(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    skip_ws(s, p);
    if *p < s.len() {
        let c = s[*p];
        /* Only `++name`/`--name` are prefix increments. `++$x`, `++1` and
         * `++(x)` keep bash's meaning of two ordinary unary signs. */
        if (c == b'+' || c == b'-') && *p + 1 < s.len() && s[*p + 1] == c {
            let mut q = *p + 2;
            skip_ws(s, &mut q);
            if peek_name(s, q).is_some() {
                return parse_pow(sh, s, p, depth, live);
            }
        }
        if c == b'+' || c == b'-' || c == b'!' || c == b'~' {
            /* `+`/`-` directly in front of `=` is not a unary operator; let the
             * primary parser report the syntax error. */
            if *p + 1 < s.len() && s[*p + 1] == b'=' && (c == b'+' || c == b'-') {
                return Err("operand expected");
            }
            /* `!` must not swallow the `!=` comparison operator when it is
             * reached in prefix position; `!=` can only follow an operand. */
            *p += 1;
            let v = parse_unary(sh, s, p, depth, live)?;
            if !live {
                return Ok(0);
            }
            return Ok(match c {
                b'+' => v,
                b'-' => v.wrapping_neg(),
                b'!' => {
                    if v == 0 {
                        1
                    } else {
                        0
                    }
                }
                _ => !v,
            });
        }
    }
    parse_pow(sh, s, p, depth, live)
}

fn parse_primary(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    skip_ws(s, p);
    if *p >= s.len() {
        return Err("operand expected");
    }
    let c = s[*p];
    if c == b'(' {
        *p += 1;
        let v = parse_comma(sh, s, p, depth, live)?;
        skip_ws(s, p);
        if *p >= s.len() || s[*p] != b')' {
            return Err("missing `)'");
        }
        *p += 1;
        return Ok(v);
    }
    if c.is_ascii_digit() {
        return parse_number(s, p);
    }
    if is_name_start(c) {
        let start = *p;
        let mut q = *p + 1;
        while q < s.len() && is_name_char(s[q]) {
            q += 1;
        }
        let name = &s[start..q];
        *p = q;
        if !live {
            return Ok(0);
        }
        return var_value(sh, name, depth + 1);
    }
    if c == b'$' {
        return parse_dollar(sh, s, p, depth, live);
    }
    Err("operand expected")
}

fn parse_dollar(
    sh: &mut Shell,
    s: &[u8],
    p: &mut usize,
    depth: usize,
    live: bool,
) -> Result<i64, &'static str> {
    let len = s.len();
    let start = *p;
    if start + 1 >= len {
        return Err("operand expected");
    }
    let c = s[start + 1];
    if c.is_ascii_digit() {
        let mut q = start + 1;
        while q < len && s[q].is_ascii_digit() {
            q += 1;
        }
        let mut idx = 0usize;
        for &b in &s[start + 1..q] {
            idx = idx.saturating_mul(10).saturating_add((b - b'0') as usize);
            if idx > 100000 {
                break;
            }
        }
        *p = q;
        if !live || idx == 0 {
            return Ok(0);
        }
        let mut buf = [0u8; 64];
        let mut n = 0usize;
        let mut found = false;
        if let Some(v) = sh.positional(idx) {
            n = v.len().min(64);
            buf[..n].copy_from_slice(&v[..n]);
            found = true;
        }
        if !found && sh.opt_u {
            let mut name = [0u8; 17];
            name[0] = b'$';
            let digits = &s[start + 1..q];
            let dn = digits.len().min(16);
            name[1..1 + dn].copy_from_slice(&digits[..dn]);
            sh.raise_xerr(&name[..1 + dn], b"unbound variable");
            return Err("unbound variable");
        }
        return eval_text(sh, &buf[..n], depth + 1);
    }
    if c == b'?' {
        *p = start + 2;
        return Ok(if live { sh.last as i64 } else { 0 });
    }
    if c == b'#' {
        /* `$#`: the number of positional parameters (`set -- a b` makes
         * `$(( $# ))` 2, as in bash). */
        *p = start + 2;
        return Ok(if live { sh.positional_count() as i64 } else { 0 });
    }
    if c == b'$' {
        /* `$$`: the shell's process id, also inside `$((...))`. */
        *p = start + 2;
        return Ok(if live { crate::sys::getpid() as i64 } else { 0 });
    }
    if c == b'{' {
        if start + 3 < len && s[start + 2] == b'#' && s[start + 3] == b'}' {
            *p = start + 4;
            return Ok(if live { sh.positional_count() as i64 } else { 0 });
        }
        if start + 3 < len && s[start + 2] == b'$' && s[start + 3] == b'}' {
            *p = start + 4;
            return Ok(if live { crate::sys::getpid() as i64 } else { 0 });
        }
        let mut q = start + 2;
        while q < len && is_name_char(s[q]) {
            q += 1;
        }
        if q > start + 2 && q < len && s[q] == b'}' {
            let name = &s[start + 2..q];
            *p = q + 1;
            if !live {
                return Ok(0);
            }
            return var_value(sh, name, depth + 1);
        }
        return Err("operand expected");
    }
    if c == b'(' {
        if start + 2 < len && s[start + 2] == b'(' {
            if let Some(j) = scan::skip_subst(s, start) {
                if j > start + 2 && s[j - 1] == b')' {
                    let inner = &s[start + 3..j - 1];
                    *p = j + 1;
                    if !live {
                        return Ok(0);
                    }
                    return eval_depth(sh, inner, depth + 1);
                }
            }
            return Err("syntax error in expression");
        }
        if let Some(close) = scan::skip_subst(s, start) {
            let inner = &s[start + 2..close];
            *p = close + 1;
            if !live {
                return Ok(0);
            }
            let mut cap = Capture::new();
            sh.run_subst(inner, &mut cap);
            return eval_text(sh, &cap.buf[..cap.len], depth + 1);
        }
        return Err("syntax error in expression");
    }
    if is_name_start(c) {
        let mut q = start + 1;
        while q < len && is_name_char(s[q]) {
            q += 1;
        }
        let name = &s[start + 1..q];
        *p = q;
        if !live {
            return Ok(0);
        }
        return var_value(sh, name, depth + 1);
    }
    Err("operand expected")
}

/// Keep `Sink` in scope for the capture buffer used by `$( ... )` inside an
/// expression (`run_subst` needs a `&mut dyn Sink`).
#[allow(dead_code)]
fn _sink_in_scope(s: &mut dyn Sink) {
    s.write(b"");
}