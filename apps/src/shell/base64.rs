//! `base64`: encode or decode file data in base64 (RFC 4648).
//!
//! nsh could not round-trip binary-ish text through base64 at all: the
//! standard `base64 FILE`, `cmd | base64 -d` and `-w 0` forms all failed with
//! "command not found". Input is streamed in 4 KiB chunks, so encoding and
//! decoding work on data much larger than any fixed buffer in the shell.
//!
//! Encoding writes the classic alphabet with `=` padding and wraps at 76
//! columns (GNU default); `-w 0` disables wrapping. Decoding ignores newlines
//! and verifies padding; `-i` additionally discards any bytes outside the
//! alphabet, like GNU base64. Long options accept unique prefixes and
//! `--help`/`--version` bypass input processing.

use super::csplit::{errno_text, input_operand_path};
use super::cut::{put_filename, quote_to};
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use crate::sys::SVC_EACCES;

const TRY: &[u8] = b"Try 'base64 --help' for more information.\n";

const HELP: &[u8] = br#"Usage: base64 [OPTION]... [FILE]
Base64 encode or decode FILE, or standard input, to standard output.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -d, --decode          decode data
  -i, --ignore-garbage  when decoding, ignore non-alphabet characters
  -w, --wrap=COLS       wrap encoded lines after COLS character (default 76).
                          Use 0 to disable line wrapping

      --help     display this help and exit
      --version  output version information and exit

The data are encoded as described for the base64 alphabet in RFC 4648.
When decoding, the input may contain newlines in addition to the bytes of
the formal base64 alphabet.  Use --ignore-garbage to attempt to recover
from any other non-alphabet bytes in the encoded stream.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/base64>
or available locally via: info '(coreutils) base64 invocation'
"#;

/// GNU long options, in table order.  Unique prefixes are accepted; an empty
/// prefix (`--=x`) is reported as ambiguous across every table entry.
const LONG_OPTS: [&[u8]; 5] = [b"decode", b"wrap", b"ignore-garbage", b"help", b"version"];

fn parse_long<'a>(body: &'a [u8], out: &mut dyn Sink) -> Result<(&'static [u8], Option<&'a [u8]>), ()> {
    let mut eq_at = None;
    let mut k = 0usize;
    while k < body.len() {
        if body[k] == b'=' {
            eq_at = Some(k);
            break;
        }
        k += 1;
    }
    let name = match eq_at { Some(k) => &body[..k], None => body };
    let val = eq_at.map(|k| &body[k + 1..]);
    if name.is_empty() {
        puts(out, "base64: option '--");
        putb(out, body);
        puts(out, "' is ambiguous; possibilities:");
        for cand in LONG_OPTS {
            puts(out, " '--");
            putb(out, cand);
            puts(out, "'");
        }
        puts(out, "\n");
        return Err(());
    }
    let mut hits = 0usize;
    let mut first: Option<&'static [u8]> = None;
    let mut exact: Option<&'static [u8]> = None;
    for cand in LONG_OPTS {
        if cand.starts_with(name) {
            hits += 1;
            if first.is_none() { first = Some(cand); }
            if cand.len() == name.len() { exact = Some(cand); }
        }
    }
    if hits == 0 {
        puts(out, "base64: unrecognized option '--");
        putb(out, body);
        puts(out, "'\n");
        return Err(());
    }
    if hits > 1 && exact.is_none() {
        puts(out, "base64: option '--");
        putb(out, body);
        puts(out, "' is ambiguous; possibilities:");
        for cand in LONG_OPTS {
            if cand.starts_with(name) {
                puts(out, " '--");
                putb(out, cand);
                puts(out, "'");
            }
        }
        puts(out, "\n");
        return Err(());
    }
    Ok((exact.or(first).unwrap(), val))
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

const ALPHABET: &[u8; 64] =
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn sextet(c: u8) -> i8 {
    match c {
        b'A'..=b'Z' => (c - b'A') as i8,
        b'a'..=b'z' => (c - b'a' + 26) as i8,
        b'0'..=b'9' => (c - b'0' + 52) as i8,
        b'+' => 62,
        b'/' => 63,
        _ => -2,
    }
}

struct Encoder<'a> {
    out: &'a mut dyn Sink,
    wrap: usize,
    col: usize,
    wrote: bool,
}

impl<'a> Encoder<'a> {
    fn push(&mut self, ch: u8) {
        self.out.write(&[ch]);
        self.wrote = true;
        if self.wrap > 0 {
            self.col += 1;
            if self.col == self.wrap {
                self.out.write(b"\n");
                self.col = 0;
            }
        }
    }

    fn group(&mut self, b: &[u8]) {
        let n = b.len();
        let v = ((b[0] as u32) << 16)
            | (if n > 1 { (b[1] as u32) << 8 } else { 0 })
            | (if n > 2 { b[2] as u32 } else { 0 });
        self.push(ALPHABET[((v >> 18) & 63) as usize]);
        self.push(ALPHABET[((v >> 12) & 63) as usize]);
        if n > 1 {
            self.push(ALPHABET[((v >> 6) & 63) as usize]);
        } else {
            self.push(b'=');
        }
        if n > 2 {
            self.push(ALPHABET[(v & 63) as usize]);
        } else {
            self.push(b'=');
        }
    }

    fn finish(&mut self) {
        if self.wrap > 0 && self.wrote && self.col != 0 {
            self.out.write(b"\n");
            self.col = 0;
        }
    }
}

/// Emit whatever complete bytes the leading sextets of a partial quartet
/// already determine.  GNU base64 flushes these before diagnosing a missing
/// pad or an invalid character in the middle of a quartet.
fn flush_partial(q: &[i8; 4], n: usize, out: &mut dyn Sink) {
    if n >= 2 && q[0] >= 0 && q[1] >= 0 {
        let a = q[0] as u8;
        let b = q[1] as u8;
        out.write(&[(a << 2) | (b >> 4)]);
        if n >= 3 && q[2] >= 0 {
            let c = q[2] as u8;
            out.write(&[(b << 4) | (c >> 2)]);
        }
    }
}

/// One decoding pass. When `ignore` is true non-alphabet bytes are skipped;
/// otherwise only newlines are skipped and anything else is an error. Padding
/// rules follow GNU base64: `=` may only complete the fourth or third and
/// fourth positions of a quartet, and a partial quartet at EOF is invalid.
fn decode_stream(
    data: &[u8],
    ignore: bool,
    q: &mut [i8; 4],
    n: &mut usize,
    out: &mut dyn Sink,
) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        let mut v = sextet(ch);
        if ch == b'=' {
            v = -1;
        }
        if v == -2 {
            if ignore {
                continue;
            }
            flush_partial(q, *n, out);
            *n = 0;
            return Err(());
        }
        q[*n] = v;
        *n += 1;
        if *n == 4 {
            let (a, b, c, d) = (q[0], q[1], q[2], q[3]);
            if a < 0 || b < 0 {
                *n = 0;
                return Err(());
            }
            let mut buf = [0u8; 3];
            let m;
            if c < 0 {
                buf[0] = ((a as u8) << 2) | ((b as u8) >> 4);
                m = 1;
                *n = 0;
                out.write(&buf[..m]);
                if d >= 0 {
                    return Err(());
                }
                continue;
            } else if d < 0 {
                buf[0] = ((a as u8) << 2) | ((b as u8) >> 4);
                buf[1] = ((b as u8) << 4) | ((c as u8) >> 2);
                m = 2;
            } else {
                buf[0] = ((a as u8) << 2) | ((b as u8) >> 4);
                buf[1] = ((b as u8) << 4) | ((c as u8) >> 2);
                buf[2] = ((c as u8) << 6) | (d as u8);
                m = 3;
            }
            out.write(&buf[..m]);
            *n = 0;
        }
    }
    Ok(())
}

/// Read chunks from `fd` (or stdin's in-memory form) and hand each to `step`.
fn pump_file(fd: u64, mut step: impl FnMut(&[u8]) -> Result<(), ()>) -> Result<(), ()> {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            return Err(());
        }
        if r == 0 {
            return Ok(());
        }
        step(&buf[..r as usize])?;
    }
}

fn pump_stdin(stdin: &mut Stdin, mut step: impl FnMut(&[u8]) -> Result<(), ()>) -> Result<(), ()> {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            return Ok(());
        }
        step(&buf[..n])?;
    }
}

pub(super) fn cmd_base64(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut decode = false;
    let mut ignore = false;
    let mut wrap: usize = 76;
    let mut operand: Option<&[u8]> = None;
    let mut extra_operand: Option<&[u8]> = None;
    let mut only_operands = false;
    let mut i = 1usize;

    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (canon, eq) = match parse_long(&a[2..], out) {
                Ok(x) => x,
                Err(()) => {
                    out.write(TRY);
                    return 1;
                }
            };
            if canon == b"wrap" {
                let val: &[u8] = match eq {
                    Some(v) => v,
                    None => {
                        if i + 1 >= cmd.argc {
                            puts(out, "base64: option '--wrap' requires an argument\n");
                            out.write(TRY);
                            return 1;
                        }
                        i += 1;
                        cmd.argv[i]
                    }
                };
                match parse_wrap(val) {
                    Ok(w) => wrap = w,
                    Err(e) => {
                        bad_wrap(out, val, e);
                        return 1;
                    }
                }
            } else {
                if eq.is_some() {
                    puts(out, "base64: option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(TRY);
                    return 1;
                }
                if canon == b"decode" {
                    decode = true;
                } else if canon == b"ignore-garbage" {
                    ignore = true;
                } else if canon == b"help" {
                    out.write(HELP);
                    return 0;
                } else {
                    puts(out, "base64 (Novus OS nsh) 1.0\n");
                    return 0;
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'd' => decode = true,
                    b'i' => ignore = true,
                    b'w' => {
                        let val: &[u8] = if j + 1 < a.len() {
                            &a[j + 1..]
                        } else {
                            if i + 1 >= cmd.argc {
                                puts(out, "base64: option requires an argument -- 'w'\n");
                                out.write(TRY);
                                return 1;
                            }
                            i += 1;
                            cmd.argv[i]
                        };
                        match parse_wrap(val) {
                            Ok(w) => wrap = w,
                            Err(e) => {
                                bad_wrap(out, val, e);
                                return 1;
                            }
                        }
                        j = a.len();
                        continue;
                    }
                    ch => {
                        puts(out, "base64: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(TRY);
                        return 1;
                    }
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        if operand.is_some() {
            if extra_operand.is_none() {
                extra_operand = Some(a);
            }
            i += 1;
            continue;
        }
        operand = Some(a);
        i += 1;
    }

    if let Some(x) = extra_operand {
        puts(out, "base64: extra operand ");
        quote_to(out, x);
        puts(out, "\n");
        out.write(TRY);
        return 1;
    }

    /* Open the operand first so a missing or unreadable file produces no
     * partial output. */
    let mut fd: Option<u64> = None;
    let use_stdin = match operand {
        None => true,
        Some(op) if op == b"-" => true,
        Some(op) => {
            let mut abs = [0u8; PATH_MAX];
            let n = match input_operand_path(shell, op, &mut abs) {
                Ok(n) => n,
                Err(e) => {
                    puts(out, "base64: ");
                    put_filename(out, op);
                    puts(out, ": ");
                    puts(out, errno_text(e));
                    puts(out, "\n");
                    return 1;
                }
            };
            let ap = to_str(&abs[..n]);
            match fs::stat(ap) {
                Some(st) if st.mode == fs::MODE_DIR => {
                    puts(out, "base64: read error: Is a directory\n");
                    return 1;
                }
                None => {
                    puts(out, "base64: ");
                    put_filename(out, op);
                    puts(out, ": No such file or directory\n");
                    return 1;
                }
                Some(_) => {}
            }
            match fs::open(ap, false) {
                Some(f) => {
                    fd = Some(f);
                    false
                }
                None => {
                    puts(out, "base64: ");
                    put_filename(out, op);
                    puts(out, ": ");
                    puts(out, errno_text(SVC_EACCES));
                    puts(out, "\n");
                    return 1;
                }
            }
        }
    };

    let mut rc = 0i32;
    if decode {
        let mut q = [0i8; 4];
        let mut n = 0usize;
        let mut bad = false;
        let res = if use_stdin {
            pump_stdin(stdin, |chunk| {
                if bad {
                    return Ok(());
                }
                match decode_stream(chunk, ignore, &mut q, &mut n, out) {
                    Ok(()) => Ok(()),
                    Err(()) => {
                        bad = true;
                        Ok(())
                    }
                }
            })
        } else {
            pump_file(fd.unwrap(), |chunk| {
                if bad {
                    return Ok(());
                }
                match decode_stream(chunk, ignore, &mut q, &mut n, out) {
                    Ok(()) => Ok(()),
                    Err(()) => {
                        bad = true;
                        Ok(())
                    }
                }
            })
        };
        if res.is_err() {
            puts(out, "base64: read error: Input/output error\n");
            rc = 1;
        } else if bad || n != 0 {
            if !bad && n != 0 {
                flush_partial(&q, n, out);
            }
            puts(out, "base64: invalid input\n");
            rc = 1;
        }
    } else {
        let mut enc = Encoder { out, wrap, col: 0, wrote: false };
        let mut pend = [0u8; 3];
        let mut pn = 0usize;
        let mut step = |chunk: &[u8]| -> Result<(), ()> {
            let mut k = 0usize;
            while k < chunk.len() {
                let want = 3 - pn;
                let take = want.min(chunk.len() - k);
                pend[pn..pn + take].copy_from_slice(&chunk[k..k + take]);
                pn += take;
                k += take;
                if pn == 3 {
                    enc.group(&pend);
                    pn = 0;
                }
            }
            Ok(())
        };
        let res = if use_stdin {
            pump_stdin(stdin, &mut step)
        } else {
            pump_file(fd.unwrap(), &mut step)
        };
        if res.is_err() {
            puts(out, "base64: read error: Input/output error\n");
            rc = 1;
        } else {
            if pn > 0 {
                enc.group(&pend[..pn]);
            }
            enc.finish();
        }
    }
    if let Some(f) = fd {
        fs::close(f);
    }
    rc
}

enum WrapErr {
    Invalid,
    Overflow,
}

fn parse_wrap(v: &[u8]) -> Result<usize, WrapErr> {
    let mut i = 0usize;
    while i < v.len() && (v[i] == b' ' || v[i] == b'\t' || v[i] == b'\n'
        || v[i] == b'\r' || v[i] == b'\x0b' || v[i] == b'\x0c')
    {
        i += 1;
    }
    if i < v.len() && v[i] == b'+' {
        i += 1;
    }
    if i >= v.len() {
        return Err(WrapErr::Invalid);
    }
    let mut n: u128 = 0;
    while i < v.len() {
        let c = v[i];
        if c < b'0' || c > b'9' {
            return Err(WrapErr::Invalid);
        }
        n = n * 10 + (c - b'0') as u128;
        if n > usize::MAX as u128 {
            return Err(WrapErr::Overflow);
        }
        i += 1;
    }
    Ok(n as usize)
}

fn bad_wrap(out: &mut dyn Sink, val: &[u8], err: WrapErr) {
    puts(out, "base64: invalid wrap size: '");
    putb(out, val);
    puts(out, "'");
    if let WrapErr::Overflow = err {
        puts(out, ": Value too large for defined data type");
    }
    puts(out, "\n");
}