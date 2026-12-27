//! `base32`: encode or decode file data in base32 (RFC 4648).
//!
//! Streaming encoder/decoder using the standard A-Z2-7 alphabet with `=`
//! padding and GNU's default 76-column wrapping.  Decoding accepts newlines,
//! validates padding (2/4/5/7 data symbols per final 8-symbol block), and
//! works on complete 8-symbol quanta: an incomplete final block is rejected
//! without emitting partial bytes, while a malformed full quantum flushes
//! the bytes determined by its valid prefix before diagnosing the error,
//! matching GNU base32.  `-i` skips garbage outside the alphabet; unique
//! long-option prefixes and `--help`/`--version` work like the other nsh
//! hashing/base commands.

use super::csplit::{errno_text, input_operand_path};
use super::cut::{put_filename, quote_to};
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use crate::sys::SVC_EACCES;

const TRY: &[u8] = b"Try 'base32 --help' for more information.\n";

const HELP: &[u8] = br#"Usage: base32 [OPTION]... [FILE]
Base32 encode or decode FILE, or standard input, to standard output.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -d, --decode          decode data
  -i, --ignore-garbage  when decoding, ignore non-alphabet characters
  -w, --wrap=COLS       wrap encoded lines after COLS character (default 76).
                          Use 0 to disable line wrapping

      --help     display this help and exit
      --version  output version information and exit

The data are encoded as described for the base32 alphabet in RFC 4648.
When decoding, the input may contain newlines in addition to the bytes of
the formal base32 alphabet.  Use --ignore-garbage to attempt to recover
from any other non-alphabet bytes in the encoded stream.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/base32>
or available locally via: info '(coreutils) base32 invocation'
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
        puts(out, "base32: option '--");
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
        puts(out, "base32: unrecognized option '--");
        putb(out, body);
        puts(out, "'\n");
        return Err(());
    }
    if hits > 1 && exact.is_none() {
        puts(out, "base32: option '--");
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

const ALPHABET: &[u8; 32] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

fn sextet(c: u8) -> i8 {
    match c {
        b'A'..=b'Z' => (c - b'A') as i8,
        b'2'..=b'7' => (c - b'2' + 26) as i8,
        _ => -2,
    }
}

struct Encoder<'a> {
    out: &'a mut dyn Sink,
    wrap: u64,
    col: u64,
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
        let mut v: u64 = 0;
        let mut k = 0usize;
        while k < n {
            v = (v << 8) | b[k] as u64;
            k += 1;
        }
        let mut bits = 8 * n as u32;
        let mut emitted = 0usize;
        while bits > 0 {
            if bits >= 5 {
                let shift = bits - 5;
                self.push(ALPHABET[((v >> shift) & 31) as usize]);
                bits -= 5;
            } else {
                self.push(ALPHABET[((v << (5 - bits)) & 31) as usize]);
                bits = 0;
            }
            emitted += 1;
        }
        while emitted < 8 {
            self.push(b'=');
            emitted += 1;
        }
    }

    fn finish(&mut self) {
        if self.wrap > 0 && self.wrote && self.col != 0 {
            self.out.write(b"\n");
            self.col = 0;
        }
    }
}

/// Emit the complete bytes already determined by the leading alphabet
/// symbols of a partial 8-symbol block.
fn flush_partial(q: &[i8; 8], n: usize, out: &mut dyn Sink) {
    if n >= 2 && q[0] >= 0 && q[1] >= 0 {
        let a = q[0] as u8;
        let b = q[1] as u8;
        out.write(&[(a << 3) | (b >> 2)]);
        if n >= 4 && q[2] >= 0 && q[3] >= 0 {
            let c = q[2] as u8;
            let d = q[3] as u8;
            out.write(&[((b & 3) << 6) | (c << 1) | (d >> 4)]);
            if n >= 5 && q[4] >= 0 {
                let e = q[4] as u8;
                out.write(&[((d & 15) << 4) | (e >> 1)]);
                if n >= 7 && q[5] >= 0 && q[6] >= 0 {
                    let f = q[5] as u8;
                    let g = q[6] as u8;
                    out.write(&[((e & 1) << 7) | (f << 2) | (g >> 3)]);
                    if n >= 8 && q[7] >= 0 {
                        let h = q[7] as u8;
                        out.write(&[((g & 7) << 5) | h]);
                    }
                }
            }
        }
    }
}

fn valid_pad_count(k: usize) -> bool {
    k == 2 || k == 4 || k == 5 || k == 7
}

fn pad_prefix(q: &[i8; 8], n: usize) -> usize {
    let mut k = 0usize;
    while k < n && q[k] >= 0 {
        k += 1;
    }
    k
}

struct DecState {
    q: [i8; 8],
    n: usize,
}

/// One decoding pass over a chunk.  GNU's decoder consumes complete
/// 8-symbol quanta: malformed input only reports an error once the quantum
/// is full (or at EOF for an incomplete block).  A malformed full quantum
/// first flushes the bytes determined by its leading alphabet symbols; an
/// incomplete final block is rejected without output.
fn decode_stream(data: &[u8], ignore: bool, st: &mut DecState, out: &mut dyn Sink) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        let v = sextet(ch);
        if ch == b'=' {
            st.q[st.n] = -1;
        } else if v < 0 {
            if ignore {
                continue;
            }
            st.q[st.n] = -2;
        } else {
            st.q[st.n] = v;
        }
        st.n += 1;
        if st.n == 8 {
            let k = pad_prefix(&st.q, 8);
            if k == 8 {
                flush_partial(&st.q, 8, out);
                st.n = 0;
                continue;
            }
            let is_pad = st.q[k] == -1;
            let mut all_pad = is_pad;
            if is_pad {
                let mut j = k;
                while j < 8 {
                    if st.q[j] != -1 { all_pad = false; break; }
                    j += 1;
                }
            }
            let ok = is_pad && all_pad && valid_pad_count(k);
            flush_partial(&st.q, k, out);
            st.n = 0;
            if !ok {
                return Err(());
            }
        }
    }
    Ok(())
}

/// Read chunks from `fd` (or stdin) and hand each to `step`.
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

enum WrapErr {
    Invalid,
    Overflow,
}

fn parse_wrap(v: &[u8]) -> Result<u64, WrapErr> {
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
        if n > u64::MAX as u128 {
            return Err(WrapErr::Overflow);
        }
        i += 1;
    }
    Ok(n as u64)
}

fn bad_wrap(out: &mut dyn Sink, val: &[u8], err: WrapErr) {
    puts(out, "base32: invalid wrap size: '");
    putb(out, val);
    puts(out, "'");
    if let WrapErr::Overflow = err {
        puts(out, ": Value too large for defined data type");
    }
    puts(out, "\n");
}

pub(super) fn cmd_base32(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut decode = false;
    let mut ignore = false;
    let mut wrap: u64 = 76;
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
                            puts(out, "base32: option '--wrap' requires an argument\n");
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
                    puts(out, "base32: option '--");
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
                    puts(out, "base32 (Novus OS nsh) 1.0\n");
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
                                puts(out, "base32: option requires an argument -- 'w'\n");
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
                        puts(out, "base32: invalid option -- '");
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
        puts(out, "base32: extra operand ");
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
                    puts(out, "base32: ");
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
                    puts(out, "base32: read error: Is a directory\n");
                    return 1;
                }
                None => {
                    puts(out, "base32: ");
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
                    puts(out, "base32: ");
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
        let mut st = DecState { q: [0i8; 8], n: 0 };
        let mut bad = false;
        let mut step = |chunk: &[u8]| -> Result<(), ()> {
            if bad {
                return Ok(());
            }
            match decode_stream(chunk, ignore, &mut st, out) {
                Ok(()) => Ok(()),
                Err(()) => {
                    bad = true;
                    Ok(())
                }
            }
        };
        let res = if use_stdin {
            pump_stdin(stdin, &mut step)
        } else {
            pump_file(fd.unwrap(), &mut step)
        };
        if res.is_err() {
            puts(out, "base32: read error: Input/output error\n");
            rc = 1;
        } else if bad || st.n != 0 {
            puts(out, "base32: invalid input\n");
            rc = 1;
        }
    } else {
        let mut enc = Encoder { out, wrap, col: 0, wrote: false };
        let mut pend = [0u8; 5];
        let mut pn = 0usize;
        let mut step = |chunk: &[u8]| -> Result<(), ()> {
            let mut k = 0usize;
            while k < chunk.len() {
                let want = 5 - pn;
                let take = want.min(chunk.len() - k);
                pend[pn..pn + take].copy_from_slice(&chunk[k..k + take]);
                pn += take;
                k += take;
                if pn == 5 {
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
            puts(out, "base32: read error: Input/output error\n");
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
