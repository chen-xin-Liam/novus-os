//! `dc`: a compact, no-heap reverse-polish decimal calculator for nsh.
//!
//! Supported subset:
//!   - numbers: decimal digits with optional '.' and '_' negative sign
//!   - stack: + - * / % ^, p (print top), n (print/pop), f (print stack),
//!     c (clear), d (duplicate), r (swap), z (depth)
//!   - scale register `k` (pop and set 0..=12, default 0); `K` pushes scale
//!   - registers: `sX` stores top, `lX` loads register X (ASCII 33..=126)
//!   - `#` line comments and `q` to quit
//!   - input from `-e SCRIPT`, `-f FILE`, FILEs or standard input
//! Arithmetic uses 128-bit signed values with at most 12 fractional digits.

use core::cell::UnsafeCell;
use super::{Cmd, Sink, Stdin};
use crate::fs;

const DC_HELP: &str = concat!(
    "Usage: dc [OPTION]... [FILE]...\n",
    "Reverse-polish decimal calculator (compact Novus nsh subset).\n",
    "Reads commands from FILEs, or standard input when no FILE is given.\n",
    "\n",
    "  -e, --expression=SCRIPT  add SCRIPT to the commands to be executed\n",
    "  -f, --file=FILE          add the contents of FILE to the commands to be executed\n",
    "  -h, --help               display this help and exit\n",
    "  -V, -v, --version        output version information and exit\n",
    "\n",
    "Numbers are decimal; prefix a negative number with '_'. Commands:\n",
    "  + - * / % ^   arithmetic (top two stack values; / and % use scale)\n",
    "  p             print top of stack without removing it\n",
    "  n             print top of stack and remove it (no newline)\n",
    "  f             print the whole stack, top first\n",
    "  c             clear the stack\n",
    "  d             duplicate top of stack\n",
    "  r             swap the top two stack values\n",
    "  z             push current stack depth\n",
    "  k             pop and set fractional scale (integer 0..12, default 0)\n",
    "  K             push current fractional scale\n",
    "  sX / lX       store top in register X / push register X (default 0)\n",
    "  # ...         comment to end of line\n",
    "  q             quit\n",
);

const MAX_INPUT: usize = 4096;
const MAX_SCALE: u8 = 12;
const MAX_STACK: usize = 64;
const MAX_REG: usize = 94;

struct Buf<const N: usize> { data: UnsafeCell<[u8; N]> }
unsafe impl<const N: usize> Sync for Buf<N> {}
static INPUT: Buf<MAX_INPUT> = Buf { data: UnsafeCell::new([0u8; MAX_INPUT]) };

#[derive(Clone, Copy)]
struct Dec { val: i128, scale: u8 }

impl Dec {
    const fn zero() -> Dec { Dec { val: 0, scale: 0 } }
    fn int(v: i128) -> Dec { Dec { val: v, scale: 0 } }
}

struct DcState {
    stack: [Dec; MAX_STACK],
    sp: usize,
    regs: [Dec; MAX_REG],
    scale: u8,
}

impl DcState {
    fn new() -> DcState {
        DcState {
            stack: [Dec::zero(); MAX_STACK],
            sp: 0,
            regs: [Dec::zero(); MAX_REG],
            scale: 0,
        }
    }
    fn push(&mut self, v: Dec) -> Result<(), &'static str> {
        if self.sp >= MAX_STACK { return Err("dc: stack overflow"); }
        self.stack[self.sp] = v;
        self.sp += 1;
        Ok(())
    }
    fn pop(&mut self) -> Result<Dec, &'static str> {
        if self.sp == 0 { return Err("dc: stack empty"); }
        self.sp -= 1;
        Ok(self.stack[self.sp])
    }
    fn top(&self) -> Result<Dec, &'static str> {
        if self.sp == 0 { return Err("dc: stack empty"); }
        Ok(self.stack[self.sp - 1])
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

fn dec_pow(a: Dec, exp: Dec) -> Result<Dec, &'static str> {
    if exp.scale != 0 || exp.val < 0 || exp.val > 100 {
        return Err("dc: exponent must be integer 0..100");
    }
    let mut n = exp.val as u32;
    let mut base = a;
    let mut acc = Dec::int(1);
    while n > 0 {
        if n & 1 == 1 {
            acc = dec_mul(acc, base).ok_or("dc: numeric overflow")?;
        }
        n >>= 1;
        if n > 0 {
            base = dec_mul(base, base).ok_or("dc: numeric overflow")?;
        }
    }
    Ok(acc)
}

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

fn reg_index(name: u8) -> Option<usize> {
    if name >= 33 && name <= 126 { Some((name - 33) as usize) } else { None }
}

fn eval_chunk(st: &mut DcState, src: &[u8], out: &mut dyn Sink) -> Result<bool, &'static str> {
    let mut pos = 0usize;
    while pos < src.len() {
        let c = src[pos];
        if c == b' ' || c == b'\t' || c == b'\r' || c == b'\n' {
            pos += 1;
            continue;
        }
        if c == b'#' {
            while pos < src.len() && src[pos] != b'\n' { pos += 1; }
            continue;
        }
        if (c >= b'0' && c <= b'9') || c == b'.' || c == b'_' {
            let mut neg = false;
            if src[pos] == b'_' {
                neg = true;
                pos += 1;
            }
            let mut val = 0i128;
            let mut frac = 0u8;
            let mut seen_dot = false;
            let mut digits = 0usize;
            let mut overflow = false;
            while pos < src.len() {
                let d = src[pos];
                if d == b'.' {
                    if seen_dot { break; }
                    seen_dot = true;
                    pos += 1;
                    continue;
                }
                if d >= b'0' && d <= b'9' {
                    pos += 1;
                    digits += 1;
                    if !seen_dot || frac < MAX_SCALE {
                        match val.checked_mul(10).and_then(|v| v.checked_add((d - b'0') as i128)) {
                            Some(v) => val = v,
                            None => overflow = true,
                        }
                        if seen_dot { frac += 1; }
                    }
                    continue;
                }
                break;
            }
            if digits == 0 { return Err("dc: invalid number"); }
            if overflow { return Err("dc: numeric overflow"); }
            if neg { val = -val; }
            st.push(Dec { val, scale: frac })?;
            continue;
        }
        pos += 1;
        match c {
            b'+' | b'-' | b'*' | b'/' | b'%' | b'^' => {
                let b = st.pop()?;
                let a = st.pop()?;
                let r = match c {
                    b'+' => dec_add(a, b).ok_or("dc: numeric overflow")?,
                    b'-' => dec_sub(a, b).ok_or("dc: numeric overflow")?,
                    b'*' => dec_mul(a, b).ok_or("dc: numeric overflow")?,
                    b'/' => {
                        if b.val == 0 { return Err("dc: divide by zero"); }
                        dec_div(a, b, st.scale).ok_or("dc: numeric overflow")?
                    }
                    b'%' => {
                        if b.val == 0 { return Err("dc: divide by zero"); }
                        dec_rem(a, b).ok_or("dc: numeric overflow")?
                    }
                    _ => dec_pow(a, b)?,
                };
                st.push(r)?;
            }
            b'p' => {
                let v = st.top()?;
                write_dec(out, v);
                puts(out, "\n");
            }
            b'n' => {
                let v = st.pop()?;
                write_dec(out, v);
            }
            b'f' => {
                let mut i = st.sp;
                while i > 0 {
                    i -= 1;
                    write_dec(out, st.stack[i]);
                    puts(out, "\n");
                }
            }
            b'c' => { st.sp = 0; }
            b'd' => {
                let v = st.top()?;
                st.push(v)?;
            }
            b'r' => {
                if st.sp < 2 { return Err("dc: stack empty"); }
                let a = st.stack[st.sp - 1];
                st.stack[st.sp - 1] = st.stack[st.sp - 2];
                st.stack[st.sp - 2] = a;
            }
            b'z' => {
                let depth = st.sp as i128;
                st.push(Dec::int(depth))?;
            }
            b'k' => {
                let v = st.pop()?;
                if v.scale != 0 || v.val < 0 || v.val > MAX_SCALE as i128 {
                    return Err("dc: scale must be integer 0..12");
                }
                st.scale = v.val as u8;
            }
            b'K' => {
                let s = st.scale as i128;
                st.push(Dec::int(s))?;
            }
            b's' => {
                let name = match src.get(pos) {
                    Some(&n) => n,
                    None => return Err("dc: invalid register"),
                };
                pos += 1;
                let idx = reg_index(name).ok_or("dc: invalid register")?;
                let v = st.pop()?;
                st.regs[idx] = v;
            }
            b'l' => {
                let name = match src.get(pos) {
                    Some(&n) => n,
                    None => return Err("dc: invalid register"),
                };
                pos += 1;
                let idx = reg_index(name).ok_or("dc: invalid register")?;
                let v = st.regs[idx];
                st.push(v)?;
            }
            b'[' => return Err("dc: strings are not supported"),
            b'q' => { return Ok(true); }
            _ => return Err("dc: invalid command"),
        }
    }
    Ok(false)
}

fn read_all_stdin(stdin: &mut Stdin) -> usize {
    let buf = unsafe { &mut *INPUT.data.get() };
    let mut used = 0usize;
    let mut tmp = [0u8; 512];
    loop {
        let r = stdin.read(&mut tmp);
        if r <= 0 { break; }
        for &b in &tmp[..r as usize] {
            if used < MAX_INPUT {
                buf[used] = b;
                used += 1;
            }
        }
    }
    used
}

pub(super) fn cmd_dc(
    _shell: &mut super::Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut entries: [&[u8]; super::MAX_ARGS] = [b"" as &[u8]; super::MAX_ARGS];
    let mut is_file = [false; super::MAX_ARGS];
    let mut nentries = 0usize;
    let mut i = 1usize;
    let mut opts_done = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" {
            opts_done = true;
            i += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a == b"-h" || a == b"--help" {
                puts(out, DC_HELP);
                return 0;
            }
            if a == b"-V" || a == b"-v" || a == b"--version" {
                puts(out, "dc (Novus OS nsh) 1.0\n");
                return 0;
            }
            if a == b"-e" || a == b"--expression" {
                i += 1;
                if i >= cmd.argc {
                    if a == b"-e" {
                        puts(out, "dc: option requires an argument -- 'e'\n");
                    } else {
                        puts(out, "dc: option '--expression' requires an argument\n");
                    }
                    puts(out, "Try 'dc --help' for more information.\n");
                    return 1;
                }
                if nentries >= super::MAX_ARGS {
                    puts(out, "dc: too many input files or expressions\n");
                    return 1;
                }
                entries[nentries] = cmd.argv[i];
                is_file[nentries] = false;
                nentries += 1;
                i += 1;
                continue;
            }
            if a.len() >= 13 && &a[..13] == b"--expression=" {
                if nentries >= super::MAX_ARGS {
                    puts(out, "dc: too many input files or expressions\n");
                    return 1;
                }
                entries[nentries] = &a[13..];
                is_file[nentries] = false;
                nentries += 1;
                i += 1;
                continue;
            }
            if a.len() > 2 && a[0] == b'-' && a[1] == b'e' {
                if nentries >= super::MAX_ARGS {
                    puts(out, "dc: too many input files or expressions\n");
                    return 1;
                }
                entries[nentries] = &a[2..];
                is_file[nentries] = false;
                nentries += 1;
                i += 1;
                continue;
            }
            if a == b"-f" || a == b"--file" {
                i += 1;
                if i >= cmd.argc {
                    if a == b"-f" {
                        puts(out, "dc: option requires an argument -- 'f'\n");
                    } else {
                        puts(out, "dc: option '--file' requires an argument\n");
                    }
                    puts(out, "Try 'dc --help' for more information.\n");
                    return 1;
                }
                if nentries >= super::MAX_ARGS {
                    puts(out, "dc: too many input files or expressions\n");
                    return 1;
                }
                entries[nentries] = cmd.argv[i];
                is_file[nentries] = true;
                nentries += 1;
                i += 1;
                continue;
            }
            if a.len() >= 7 && &a[..7] == b"--file=" {
                if nentries >= super::MAX_ARGS {
                    puts(out, "dc: too many input files or expressions\n");
                    return 1;
                }
                entries[nentries] = &a[7..];
                is_file[nentries] = true;
                nentries += 1;
                i += 1;
                continue;
            }
            if a.len() > 2 && a[0] == b'-' && a[1] == b'f' {
                if nentries >= super::MAX_ARGS {
                    puts(out, "dc: too many input files or expressions\n");
                    return 1;
                }
                entries[nentries] = &a[2..];
                is_file[nentries] = true;
                nentries += 1;
                i += 1;
                continue;
            }
            if a.len() > 1 && a[0] == b'-' && a[1] == b'-' {
                puts(out, "dc: unrecognized option '");
                out.write(a);
                puts(out, "'\nTry 'dc --help' for more information.\n");
            } else {
                puts(out, "dc: invalid option -- '");
                putc(out, a[1]);
                puts(out, "'\nTry 'dc --help' for more information.\n");
            }
            return 1;
        }
        if nentries >= super::MAX_ARGS {
            puts(out, "dc: too many input files or expressions\n");
            return 1;
        }
        entries[nentries] = a;
        is_file[nentries] = true;
        nentries += 1;
        i += 1;
    }

    let mut st = DcState::new();
    if nentries == 0 {
        let used = read_all_stdin(stdin);
        let buf = unsafe { &*INPUT.data.get() };
        match eval_chunk(&mut st, &buf[..used], out) {
            Ok(_) => return 0,
            Err(e) => { puts(out, e); puts(out, "\n"); return 1; }
        }
    }
    let mut k = 0usize;
    while k < nentries {
        if is_file[k] {
            if entries[k] == b"-" {
                let used = read_all_stdin(stdin);
                let buf = unsafe { &*INPUT.data.get() };
                match eval_chunk(&mut st, &buf[..used], out) {
                    Ok(true) => return 0,
                    Ok(false) => {}
                    Err(e) => { puts(out, e); puts(out, "\n"); return 1; }
                }
                k += 1;
                continue;
            }
            let fname = entries[k];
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
                            if used < MAX_INPUT {
                                buf[used] = b;
                                used += 1;
                            }
                        }
                    }
                    fs::close(fd);
                    match eval_chunk(&mut st, &buf[..used], out) {
                        Ok(true) => return 0,
                        Ok(false) => {}
                        Err(e) => { puts(out, e); puts(out, "\n"); return 1; }
                    }
                }
                Err(code) => {
                    puts(out, "dc: can't open file ");
                    out.write(fname);
                    puts(out, " (");
                    puts(out, super::csplit::errno_text(code));
                    puts(out, ")\n");
                    return 1;
                }
            }
        } else {
            match eval_chunk(&mut st, entries[k], out) {
                Ok(true) => return 0,
                Ok(false) => {}
                Err(e) => { puts(out, e); puts(out, "\n"); return 1; }
            }
        }
        k += 1;
    }
    0
}
