//! `bc`: a compact, no-heap decimal calculator language for nsh.
//!
//! Supported subset:
//!   - expressions: decimals, + - * / %, ^, unary +/-, parentheses
//!   - variables (assigned with `=`, default 0), `scale = N` (0..=12)
//!   - statements separated by newline or `;`; comments `# ...`
//!   - `quit`, `print EXPR` (no trailing newline)
//!   - input from files or stdin; `-q/--quiet` and `-i/--interactive`
//!   - arithmetic uses 128-bit signed values with at most 12 decimal digits

use core::cell::UnsafeCell;
use super::{Cmd, Sink, Stdin};
use crate::fs;

const BC_HELP: &str =
"Usage: bc [OPTION]... [FILE]...\n\
Decimal calculator language (compact Novus nsh subset).\n\
Reads expressions from FILEs, or standard input when no FILE is given.\n\
\n\
  -q, --quiet        do not print the welcome banner (accepted for compatibility)\n\
  -i, --interactive  force interactive mode (accepted for compatibility)\n\
  -h, --help         display this help and exit\n\
  -v, --version      output version information and exit\n\
\n\
Supports decimals, + - * / % ^, parentheses, variables, scale=N (0..12),\n\
comments starting with #, quit, and print. Max 12 fractional digits.\n";

const MAX_INPUT: usize = 4096;
const MAX_SCALE: u8 = 12;
const MAX_VARS: usize = 32;
const NAME_MAX: usize = 15;

struct Buf<const N: usize> { data: UnsafeCell<[u8; N]> }
unsafe impl<const N: usize> Sync for Buf<N> {}
static INPUT: Buf<MAX_INPUT> = Buf { data: UnsafeCell::new([0u8; MAX_INPUT]) };

#[derive(Clone, Copy)]
struct Dec { val: i128, scale: u8 }

impl Dec {
    const fn zero() -> Dec { Dec { val: 0, scale: 0 } }
    fn int(v: i128) -> Dec { Dec { val: v, scale: 0 } }
}

#[derive(Clone, Copy)]
struct Var { name: [u8; NAME_MAX], nlen: u8, val: Dec }

impl Var {
    const fn blank() -> Var { Var { name: [0u8; NAME_MAX], nlen: 0, val: Dec::zero() } }
}

struct State {
    vars: [Var; MAX_VARS],
    scale: u8,
}

impl State {
    fn new() -> State { State { vars: [Var::blank(); MAX_VARS], scale: 0 } }
    fn get(&self, name: &[u8]) -> Dec {
        for v in self.vars.iter() {
            if v.nlen as usize == name.len() && &v.name[..name.len()] == name {
                return v.val;
            }
        }
        Dec::zero()
    }
    fn set(&mut self, name: &[u8], val: Dec) -> bool {
        if name.is_empty() || name.len() > NAME_MAX { return false; }
        for v in self.vars.iter_mut() {
            if v.nlen as usize == name.len() && &v.name[..name.len()] == name {
                v.val = val;
                return true;
            }
        }
        for v in self.vars.iter_mut() {
            if v.nlen == 0 {
                v.name[..name.len()].copy_from_slice(name);
                v.nlen = name.len() as u8;
                v.val = val;
                return true;
            }
        }
        false
    }
}

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }
fn putc(out: &mut dyn Sink, c: u8) { out.write(&[c]); }

fn pow10(n: u8) -> Option<i128> {
    let mut v = 1i128;
    let mut i = 0u8;
    while i < n {
        v = v.checked_mul(10)?;
        i += 1;
    }
    Some(v)
}

fn trim_scale(mut val: i128, mut scale: u8) -> Dec {
    while scale > MAX_SCALE {
        val /= 10;
        scale -= 1;
    }
    Dec { val, scale }
}

fn align(a: Dec, b: Dec) -> Option<(i128, i128, u8)> {
    if a.scale == b.scale { return Some((a.val, b.val, a.scale)); }
    if a.scale < b.scale {
        let k = pow10(b.scale - a.scale)?;
        Some((a.val.checked_mul(k)?, b.val, b.scale))
    } else {
        let k = pow10(a.scale - b.scale)?;
        Some((a.val, b.val.checked_mul(k)?, a.scale))
    }
}

fn dec_add(a: Dec, b: Dec) -> Option<Dec> {
    let (x, y, s) = align(a, b)?;
    Some(Dec { val: x.checked_add(y)?, scale: s })
}
fn dec_sub(a: Dec, b: Dec) -> Option<Dec> {
    let (x, y, s) = align(a, b)?;
    Some(Dec { val: x.checked_sub(y)?, scale: s })
}
fn dec_mul(a: Dec, b: Dec) -> Option<Dec> {
    let v = a.val.checked_mul(b.val)?;
    let s = a.scale as u16 + b.scale as u16;
    if s > MAX_SCALE as u16 {
        let k = pow10((s - MAX_SCALE as u16) as u8)?;
        Some(Dec { val: v / k, scale: MAX_SCALE })
    } else {
        Some(Dec { val: v, scale: s as u8 })
    }
}
fn dec_div(a: Dec, b: Dec, target: u8) -> Option<Dec> {
    if b.val == 0 { return None; }
    let target = target.min(MAX_SCALE);
    let exp = b.scale as i32 + target as i32 - a.scale as i32;
    let (num, den) = if exp >= 0 {
        (a.val.checked_mul(pow10(exp as u8)?)?, b.val)
    } else {
        (a.val, b.val.checked_mul(pow10((-exp) as u8)?)?)
    };
    Some(Dec { val: num / den, scale: target })
}
fn dec_rem(a: Dec, b: Dec) -> Option<Dec> {
    if b.val == 0 { return None; }
    let (x, y, s) = align(a, b)?;
    Some(Dec { val: x % y, scale: s })
}
fn dec_pow(a: Dec, exp: Dec) -> Option<Dec> {
    if exp.scale != 0 || exp.val < 0 || exp.val > 100 { return None; }
    let mut n = exp.val as u32;
    let mut base = a;
    let mut acc = Dec::int(1);
    while n > 0 {
        if n & 1 == 1 { acc = dec_mul(acc, base)?; }
        n >>= 1;
        if n > 0 { base = dec_mul(base, base)?; }
    }
    Some(acc)
}
fn dec_is_zero(a: Dec) -> bool { a.val == 0 }

fn write_dec(out: &mut dyn Sink, d: Dec) {
    if d.val == 0 { puts(out, "0"); return; }
    let neg = d.val < 0;
    let mut u = d.val.unsigned_abs();
    let mut digits = [0u8; 48];
    let mut n = 0usize;
    while u > 0 {
        digits[n] = b'0' + (u % 10) as u8;
        n += 1;
        u /= 10;
    }
    if neg { putc(out, b'-'); }
    let scale = d.scale as usize;
    if scale == 0 {
        let mut i = n;
        while i > 0 { i -= 1; putc(out, digits[i]); }
        return;
    }
    if n <= scale {
        putc(out, b'.');
        for _ in 0..(scale - n) { putc(out, b'0'); }
        let mut i = n;
        while i > 0 { i -= 1; putc(out, digits[i]); }
        return;
    }
    let int_len = n - scale;
    let mut i = n;
    for _ in 0..int_len { i -= 1; putc(out, digits[i]); }
    putc(out, b'.');
    while i > 0 { i -= 1; putc(out, digits[i]); }
}

struct Parser<'a, 'b, 'c> {
    src: &'a [u8],
    pos: usize,
    st: &'b mut State,
    out: &'c mut dyn Sink,
    quit: bool,
    err: Option<&'static str>,
}

impl<'a, 'b, 'c> Parser<'a, 'b, 'c> {
    fn peek(&self) -> Option<u8> { self.src.get(self.pos).copied() }
    fn bump(&mut self) -> Option<u8> {
        let c = self.peek()?;
        self.pos += 1;
        Some(c)
    }
    fn skip_spaces(&mut self) {
        loop {
            match self.peek() {
                Some(b' ') | Some(b'\t') | Some(b'\r') => self.pos += 1,
                Some(b'\\') if self.src.get(self.pos + 1) == Some(&b'\n') => self.pos += 2,
                Some(b'#') => {
                    while let Some(c) = self.peek() {
                        if c == b'\n' { break; }
                        self.pos += 1;
                    }
                }
                Some(b'/') if self.src.get(self.pos + 1) == Some(&b'*') => {
                    self.pos += 2;
                    while self.pos + 1 < self.src.len()
                        && !(self.src[self.pos] == b'*' && self.src[self.pos + 1] == b'/')
                    {
                        self.pos += 1;
                    }
                    if self.pos + 1 < self.src.len() { self.pos += 2; }
                    else { self.pos = self.src.len(); }
                }
                _ => break,
            }
        }
    }
    fn skip_blank(&mut self) {
        while matches!(self.peek(), Some(b' ') | Some(b'\t') | Some(b'\r')) { self.pos += 1; }
    }
    fn at_end(&self) -> bool { self.pos >= self.src.len() }
    fn fail(&mut self, msg: &'static str) {
        if self.err.is_none() { self.err = Some(msg); }
    }
    fn parse_ident(&mut self) -> Option<&'a [u8]> {
        let start = self.pos;
        match self.peek() {
            Some(c) if c.is_ascii_alphabetic() || c == b'_' => self.pos += 1,
            _ => return None,
        }
        while let Some(c) = self.peek() {
            if c.is_ascii_alphanumeric() || c == b'_' { self.pos += 1; } else { break; }
        }
        Some(&self.src[start..self.pos])
    }
    fn parse_number(&mut self) -> Option<Dec> {
        let mut val = 0i128;
        let mut digits = 0usize;
        let mut frac = 0u8;
        let mut seen_dot = false;
        let mut overflow = false;
        while let Some(c) = self.peek() {
            if c == b'.' {
                if seen_dot { break; }
                seen_dot = true;
                self.pos += 1;
            } else if c.is_ascii_digit() {
                self.pos += 1;
                while self.pos < self.src.len() && self.src[self.pos] == b'\\' && self.src.get(self.pos + 1) == Some(&b'\n') {
                    self.pos += 2;
                }
                let keep = !seen_dot || frac < MAX_SCALE;
                if keep {
                    match val.checked_mul(10).and_then(|v| v.checked_add((c - b'0') as i128)) {
                        Some(v) => val = v,
                        None => overflow = true,
                    }
                    if seen_dot { frac += 1; }
                }
                digits += 1;
            } else {
                break;
            }
        }
        if digits == 0 { self.fail("bc: syntax error: expected number"); return None; }
        if overflow { self.fail("bc: number too large"); return None; }
        Some(Dec { val, scale: frac })
    }
    fn parse_primary(&mut self) -> Option<Dec> {
        self.skip_spaces();
        match self.peek() {
            Some(c) if c.is_ascii_digit() || c == b'.' => self.parse_number(),
            Some(c) if c.is_ascii_alphabetic() || c == b'_' => {
                let name = self.parse_ident()?;
                if name == b"scale" { return Some(Dec::int(self.st.scale as i128)); }
                Some(self.st.get(name))
            }
            Some(b'(') => {
                self.pos += 1;
                let v = self.parse_expr()?;
                self.skip_spaces();
                if self.bump() != Some(b')') { self.fail("bc: syntax error: missing ')'"); return None; }
                Some(v)
            }
            Some(b'=') => { self.fail("bc: syntax error: unexpected '='"); None }
            _ => { self.fail("bc: syntax error: expected expression"); None }
        }
    }
    fn parse_power(&mut self) -> Option<Dec> {
        let base = self.parse_primary()?;
        self.skip_spaces();
        if self.peek() == Some(b'^') {
            self.pos += 1;
            let exp = self.parse_unary()?;
            let v = dec_pow(base, exp).or_else(|| { self.fail("bc: exponent must be integer 0..100"); None })?;
            return Some(v);
        }
        Some(base)
    }
    fn parse_unary(&mut self) -> Option<Dec> {
        self.skip_spaces();
        if self.peek() == Some(b'-') {
            self.pos += 1;
            let v = self.parse_unary()?;
            return Some(Dec { val: -v.val, scale: v.scale });
        }
        if self.peek() == Some(b'+') {
            self.pos += 1;
            return self.parse_unary();
        }
        self.parse_power()
    }
    fn parse_term(&mut self) -> Option<Dec> {
        let mut left = self.parse_unary()?;
        loop {
            self.skip_spaces();
            let op = match self.peek() { Some(c @ (b'*' | b'/' | b'%')) => c, _ => break };
            self.pos += 1;
            let right = self.parse_unary()?;
            left = match op {
                b'*' => dec_mul(left, right).or_else(|| { self.fail("bc: overflow"); None })?,
                b'/' => {
                    if dec_is_zero(right) { self.fail("bc: divide by zero"); return None; }
                    dec_div(left, right, self.st.scale).or_else(|| { self.fail("bc: overflow"); None })?
                }
                _ => {
                    if dec_is_zero(right) { self.fail("bc: divide by zero"); return None; }
                    dec_rem(left, right).or_else(|| { self.fail("bc: overflow"); None })?
                }
            };
        }
        Some(left)
    }
    fn parse_expr(&mut self) -> Option<Dec> {
        let mut left = self.parse_term()?;
        loop {
            self.skip_spaces();
            let op = match self.peek() { Some(c @ (b'+' | b'-')) => c, _ => break };
            self.pos += 1;
            let right = self.parse_term()?;
            left = if op == b'+' {
                dec_add(left, right).or_else(|| { self.fail("bc: overflow"); None })?
            } else {
                dec_sub(left, right).or_else(|| { self.fail("bc: overflow"); None })?
            };
        }
        Some(left)
    }
    fn statement(&mut self) {
        self.skip_spaces();
        if self.at_end() || matches!(self.peek(), Some(b'\n' | b';')) {
            if self.peek().is_some() { self.pos += 1; }
            return;
        }
        /* quit / print keywords */
        let save = self.pos;
        if let Some(id) = self.parse_ident() {
            if id == b"quit" {
                self.quit = true;
                return;
            }
            if id == b"print" {
                let v = match self.parse_expr() { Some(v) => v, None => return };
                write_dec(self.out, v);
                return self.finish_statement();
            }
            self.skip_spaces();
            if self.peek() == Some(b'=') && self.src.get(self.pos + 1) != Some(&b'=') {
                self.pos += 1;
                let v = match self.parse_expr() { Some(v) => v, None => return };
                if id == b"scale" {
                    if v.scale != 0 || v.val < 0 || v.val > MAX_SCALE as i128 {
                        self.fail("bc: scale must be an integer between 0 and 12");
                        return;
                    }
                    self.st.scale = v.val as u8;
                    return self.finish_statement();
                }
                if !self.st.set(id, v) {
                    self.fail("bc: too many variables or name too long");
                }
                return self.finish_statement();
            }
            self.pos = save;
        } else {
            self.pos = save;
        }
        let v = match self.parse_expr() { Some(v) => v, None => return };
        write_dec(self.out, v);
        putc(self.out, b'\n');
        self.finish_statement();
    }
    fn finish_statement(&mut self) {
        self.skip_blank();
        match self.peek() {
            None => {}
            Some(b'\n') | Some(b';') => { self.pos += 1; }
            Some(b'#') => {
                while let Some(c) = self.peek() {
                    if c == b'\n' { self.pos += 1; break; }
                    self.pos += 1;
                }
            }
            _ => { self.fail("bc: syntax error: unexpected token"); }
        }
    }
    fn run(&mut self) {
        while !self.at_end() && self.err.is_none() && !self.quit {
            self.statement();
        }
    }
}

fn run_chunk(st: &mut State, chunk: &[u8], out: &mut dyn Sink) -> (bool, Option<&'static str>) {
    let mut p = Parser { src: chunk, pos: 0, st, out, quit: false, err: None };
    p.run();
    (p.quit, p.err)
}

fn read_all_stdin(stdin: &mut Stdin) -> usize {
    let buf = unsafe { &mut *INPUT.data.get() };
    let mut used = 0usize;
    let mut tmp = [0u8; 512];
    loop {
        let r = stdin.read(&mut tmp);
        if r <= 0 { break; }
        for &b in &tmp[..r as usize] {
            if used < MAX_INPUT { buf[used] = b; used += 1; }
        }
    }
    used
}

pub(super) fn cmd_bc(
    _shell: &mut super::Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut files: [usize; super::MAX_ARGS] = [0; super::MAX_ARGS];
    let mut nfiles = 0usize;
    let mut i = 1usize;
    let mut opts_done = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" { opts_done = true; i += 1; continue; }
        if !opts_done && (a == b"-q" || a == b"--quiet" || a == b"-i" || a == b"--interactive") {
            i += 1; continue;
        }
        if !opts_done && (a == b"-h" || a == b"--help") {
            puts(out, BC_HELP);
            return 0;
        }
        if !opts_done && (a == b"-v" || a == b"--version") {
            puts(out, "bc (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            puts(out, "bc: invalid option -- '");
            putc(out, a[1]);
            puts(out, "'\nTry 'bc --help' for more information.\n");
            return 1;
        }
        if a == b"-" {
            files[nfiles] = usize::MAX;
        } else {
            files[nfiles] = i;
        }
        nfiles += 1;
        i += 1;
    }
    let mut st = State::new();
    if nfiles == 0 {
        let used = read_all_stdin(stdin);
        let buf = unsafe { &*INPUT.data.get() };
        let (_, err) = run_chunk(&mut st, &buf[..used], out);
        if let Some(e) = err { puts(out, e); puts(out, "\n"); return 1; }
        return 0;
    }
    for k in 0..nfiles {
        if files[k] == usize::MAX {
            let used = read_all_stdin(stdin);
            let buf = unsafe { &*INPUT.data.get() };
            let (q, err) = run_chunk(&mut st, &buf[..used], out);
            if let Some(e) = err { puts(out, e); puts(out, "\n"); return 1; }
            if q { return 0; }
            continue;
        }
        let fname = cmd.argv[files[k]];
        let path = super::to_str(fname);
        match fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY) {
            Ok(fd) => {
                let buf = unsafe { &mut *INPUT.data.get() };
                let mut used = 0usize;
                let mut tmp = [0u8; 512];
                loop {
                    let r = fs::read(fd, &mut tmp);
                    if r <= 0 { break; }
                    for &b in &tmp[..r as usize] {
                        if used < MAX_INPUT { buf[used] = b; used += 1; }
                    }
                }
                fs::close(fd);
                let (q, err) = run_chunk(&mut st, &buf[..used], out);
                if let Some(e) = err { puts(out, e); puts(out, "\n"); return 1; }
                if q { return 0; }
            }
            Err(code) => {
                puts(out, "bc: can't open file ");
                out.write(fname);
                puts(out, " (");
                puts(out, super::csplit::errno_text(code));
                puts(out, ")\n");
                return 1;
            }
        }
    }
    0
}
