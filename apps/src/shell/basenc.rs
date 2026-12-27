//! `basenc`: encode or decode data with one of several base encodings.
//!
//! Matches GNU coreutils `basenc` 8.32: base64, base64url, base32,
//! base32hex, base16, base2msbf, base2lsbf and z85.  Input is streamed in
//! `fs::IO_MAX` chunks with no heap allocation.  Encoding wraps at 76 columns
//! by default (`-w/--wrap`, 0 disables); decoding accepts newlines and, with
//! `-i/--ignore-garbage`, arbitrary bytes outside the alphabet.

use super::csplit::{errno_text, input_operand_path};
use super::cut::{put_filename, quote_to};
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use crate::sys::SVC_EACCES;

const TRY: &[u8] = b"Try 'basenc --help' for more information.\n";
const ALPHA64: &[u8; 64] =
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
const ALPHA64URL: &[u8; 64] =
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
const ALPHA32: &[u8; 32] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
const ALPHA32HEX: &[u8; 32] = b"0123456789ABCDEFGHIJKLMNOPQRSTUV";
const ALPHA16: &[u8; 16] = b"0123456789ABCDEF";
const ALPHAZ85: &[u8; 85] =
    b"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:+=^!/*?&<>()[]{}@%$#";

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Base64,
    Base64Url,
    Base32,
    Base32Hex,
    Base16,
    Base2Msb,
    Base2Lsb,
    Z85,
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

const HELP: &[u8] = br#"Usage: basenc [OPTION]... [FILE]
basenc encode or decode FILE, or standard input, to standard output.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
      --base64          same as 'base64' program (RFC4648 section 4)
      --base64url       file- and url-safe base64 (RFC4648 section 5)
      --base32          same as 'base32' program (RFC4648 section 6)
      --base32hex       extended hex alphabet base32 (RFC4648 section 7)
      --base16          hex encoding (RFC4648 section 8)
      --base2msbf       bit string with most significant bit (msb) first
      --base2lsbf       bit string with least significant bit (lsb) first
  -d, --decode          decode data
  -i, --ignore-garbage  when decoding, ignore non-alphabet characters
  -w, --wrap=COLS       wrap encoded lines after COLS character (default 76).
                          Use 0 to disable line wrapping

      --z85             ascii85-like encoding (ZeroMQ spec:32/Z85);
                        when encoding, input length must be a multiple of 4;
                        when decoding, input length must be a multiple of 5
      --help     display this help and exit
      --version  output version information and exit

When decoding, the input may contain newlines in addition to the bytes of
the formal alphabet.  Use --ignore-garbage to attempt to recover
from any other non-alphabet bytes in the encoded stream.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/basenc>
or available locally via: info '(coreutils) basenc invocation'
"#;

fn b64_val(c: u8, url: bool) -> i8 {
    match c {
        b'A'..=b'Z' => (c - b'A') as i8,
        b'a'..=b'z' => (c - b'a' + 26) as i8,
        b'0'..=b'9' => (c - b'0' + 52) as i8,
        b'+' if !url => 62,
        b'/' if !url => 63,
        b'-' if url => 62,
        b'_' if url => 63,
        _ => -2,
    }
}

fn b32_val(c: u8, hex: bool) -> i8 {
    if hex {
        match c {
            b'0'..=b'9' => (c - b'0') as i8,
            b'A'..=b'V' => (c - b'A' + 10) as i8,
            _ => -2,
        }
    } else {
        match c {
            b'A'..=b'Z' => (c - b'A') as i8,
            b'2'..=b'7' => (c - b'2' + 26) as i8,
            _ => -2,
        }
    }
}

fn hex_val(c: u8) -> i8 {
    match c {
        b'0'..=b'9' => (c - b'0') as i8,
        b'A'..=b'F' => (c - b'A' + 10) as i8,
        _ => -1,
    }
}

fn z85_val(c: u8) -> i8 {
    let mut i = 0usize;
    while i < ALPHAZ85.len() {
        if ALPHAZ85[i] == c {
            return i as i8;
        }
        i += 1;
    }
    -1
}

fn decode_b64(data: &[u8], url: bool, ignore: bool, q: &mut [i8; 4], n: &mut usize, out: &mut dyn Sink) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        let mut v = b64_val(ch, url);
        if ch == b'=' {
            v = -1;
        }
        if v == -2 {
            if ignore {
                continue;
            }
            *n = 0;
            return Err(());
        }
        if *n == 3 && q[2] < 0 && v >= 0 {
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
            if c < 0 {
                if d >= 0 {
                    out.write(&[((a as u8) << 2) | ((b as u8) >> 4)]);
                    *n = 0;
                    return Err(());
                }
                out.write(&[((a as u8) << 2) | ((b as u8) >> 4)]);
            } else if d < 0 {
                out.write(&[
                    ((a as u8) << 2) | ((b as u8) >> 4),
                    ((b as u8) << 4) | ((c as u8) >> 2),
                ]);
            } else {
                out.write(&[
                    ((a as u8) << 2) | ((b as u8) >> 4),
                    ((b as u8) << 4) | ((c as u8) >> 2),
                    ((c as u8) << 6) | (d as u8),
                ]);
            }
            *n = 0;
        }
    }
    Ok(())
}

fn flush_b64_partial(q: &[i8; 4], n: usize, out: &mut dyn Sink) {
    if n >= 2 && q[0] >= 0 && q[1] >= 0 {
        out.write(&[((q[0] as u8) << 2) | ((q[1] as u8) >> 4)]);
        if n >= 3 && q[2] >= 0 {
            out.write(&[((q[1] as u8) << 4) | ((q[2] as u8) >> 2)]);
        }
    }
}

fn b32_flush_partial(q: &[i8; 8], n: usize, out: &mut dyn Sink) {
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
                        out.write(&[((g & 7) << 5) | (q[7] as u8)]);
                    }
                }
            }
        }
    }
}

fn decode_b32(data: &[u8], hex: bool, ignore: bool, q: &mut [i8; 8], n: &mut usize, out: &mut dyn Sink) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        let v = b32_val(ch, hex);
        if ch == b'=' {
            q[*n] = -1;
        } else if v < 0 {
            if ignore {
                continue;
            }
            q[*n] = -2;
        } else {
            q[*n] = v;
        }
        *n += 1;
        if *n == 8 {
            let mut k = 0usize;
            while k < 8 && q[k] >= 0 {
                k += 1;
            }
            if k == 8 {
                b32_flush_partial(q, 8, out);
                *n = 0;
                continue;
            }
            let mut ok = q[k] == -1;
            let mut j = k;
            while j < 8 && ok {
                if q[j] != -1 {
                    ok = false;
                }
                j += 1;
            }
            if !(k == 2 || k == 4 || k == 5 || k == 7) {
                ok = false;
            }
            b32_flush_partial(q, k, out);
            *n = 0;
            if !ok {
                return Err(());
            }
        }
    }
    Ok(())
}

fn decode_hex(data: &[u8], ignore: bool, half: &mut i8, out: &mut dyn Sink) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        let v = hex_val(ch);
        if v < 0 {
            if ignore && ch != b'=' {
                continue;
            }
            return Err(());
        }
        if *half < 0 {
            *half = v;
        } else {
            out.write(&[((*half as u8) << 4) | v as u8]);
            *half = -1;
        }
    }
    Ok(())
}

fn decode_bits(data: &[u8], lsb: bool, ignore: bool, acc: &mut u8, nbits: &mut usize, out: &mut dyn Sink) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        if ch != b'0' && ch != b'1' {
            if ignore && ch != b'=' {
                continue;
            }
            return Err(());
        }
        let bit = ch - b'0';
        if lsb {
            *acc |= bit << *nbits;
        } else {
            *acc = (*acc << 1) | bit;
        }
        *nbits += 1;
        if *nbits == 8 {
            out.write(&[*acc]);
            *acc = 0;
            *nbits = 0;
        }
    }
    Ok(())
}

fn decode_z85(data: &[u8], ignore: bool, q: &mut [u8; 5], n: &mut usize, out: &mut dyn Sink) -> Result<(), ()> {
    for &ch in data {
        if ch == b'\n' {
            continue;
        }
        let v = z85_val(ch);
        if v < 0 {
            if ignore {
                continue;
            }
            return Err(());
        }
        q[*n] = v as u8;
        *n += 1;
        if *n == 5 {
            let mut acc: u64 = 0;
            let mut k = 0usize;
            while k < 5 {
                acc = acc * 85 + q[k] as u64;
                k += 1;
            }
            if acc > u32::MAX as u64 {
                *n = 0;
                return Err(());
            }
            let v = acc as u32;
            out.write(&[
                (v >> 24) as u8,
                (v >> 16) as u8,
                (v >> 8) as u8,
                v as u8,
            ]);
            *n = 0;
        }
    }
    Ok(())
}

fn pump_file(fd: u64, mut step: impl FnMut(&[u8]) -> Result<(), ()>) -> Result<(), u8> {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            return Err(0);
        }
        if r == 0 {
            return Ok(());
        }
        step(&buf[..r as usize]).map_err(|_| 1u8)?;
    }
}

fn pump_stdin(stdin: &mut Stdin, mut step: impl FnMut(&[u8]) -> Result<(), ()>) -> Result<(), u8> {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            return Ok(());
        }
        step(&buf[..n]).map_err(|_| 1u8)?;
    }
}

fn parse_wrap(v: &[u8]) -> Result<usize, bool> {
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
        return Err(false);
    }
    let mut n: u128 = 0;
    while i < v.len() {
        let c = v[i];
        if c < b'0' || c > b'9' {
            return Err(false);
        }
        n = n * 10 + (c - b'0') as u128;
        if n > usize::MAX as u128 {
            return Err(true);
        }
        i += 1;
    }
    Ok(n as usize)
}

fn bad_wrap(out: &mut dyn Sink, v: &[u8], overflow: bool) {
    puts(out, "basenc: invalid wrap size: '");
    putb(out, v);
    puts(out, "'");
    if overflow {
        puts(out, ": Value too large for defined data type");
    }
    puts(out, "\n");
}

#[derive(Clone, Copy)]
enum KindOpt {
    Kind(Kind),
    Decode,
    Ignore,
    Wrap,
    Help,
    Version,
}

const NAMES: [(&[u8], KindOpt); 13] = [
    (b"decode", KindOpt::Decode),
    (b"wrap", KindOpt::Wrap),
    (b"ignore-garbage", KindOpt::Ignore),
    (b"base64", KindOpt::Kind(Kind::Base64)),
    (b"base64url", KindOpt::Kind(Kind::Base64Url)),
    (b"base32", KindOpt::Kind(Kind::Base32)),
    (b"base32hex", KindOpt::Kind(Kind::Base32Hex)),
    (b"base16", KindOpt::Kind(Kind::Base16)),
    (b"base2msbf", KindOpt::Kind(Kind::Base2Msb)),
    (b"base2lsbf", KindOpt::Kind(Kind::Base2Lsb)),
    (b"z85", KindOpt::Kind(Kind::Z85)),
    (b"help", KindOpt::Help),
    (b"version", KindOpt::Version),
];

/// Parse `--name[=value]` with GNU getopt_long prefix matching.  On an error,
/// the diagnostic is written and `Err(())` returned; the caller appends TRY.
fn parse_long<'a>(
    body: &'a [u8],
    out: &mut dyn Sink,
) -> Result<(KindOpt, Option<&'a [u8]>), ()> {
    let mut eq = None;
    let mut k = 0usize;
    while k < body.len() {
        if body[k] == b'=' {
            eq = Some(k);
            break;
        }
        k += 1;
    }
    let name = match eq {
        Some(k) => &body[..k],
        None => body,
    };
    let val = eq.map(|k| &body[k + 1..]);
    if name.is_empty() {
        puts(out, "basenc: option '--");
        putb(out, body);
        puts(out, "' is ambiguous; possibilities:");
        for &(cand, _) in NAMES.iter() {
            puts(out, " '--");
            putb(out, cand);
            puts(out, "'");
        }
        puts(out, "\n");
        return Err(());
    }
    let mut hits = 0usize;
    let mut first: Option<(KindOpt, &[u8])> = None;
    let mut exact: Option<(KindOpt, &[u8])> = None;
    for &(cand, id) in NAMES.iter() {
        if cand.starts_with(name) {
            hits += 1;
            if first.is_none() {
                first = Some((id, cand));
            }
            if cand.len() == name.len() {
                exact = Some((id, cand));
            }
        }
    }
    if hits == 0 {
        puts(out, "basenc: unrecognized option '--");
        putb(out, body);
        puts(out, "'\n");
        return Err(());
    }
    if hits > 1 && exact.is_none() {
        puts(out, "basenc: option '--");
        putb(out, body);
        puts(out, "' is ambiguous; possibilities:");
        for &(cand, _) in NAMES.iter() {
            if cand.starts_with(name) {
                puts(out, " '--");
                putb(out, cand);
                puts(out, "'");
            }
        }
        puts(out, "\n");
        return Err(());
    }
    let (id, canon) = exact.or(first).unwrap();
    if val.is_some() && !matches!(id, KindOpt::Wrap) {
        puts(out, "basenc: option '--");
        putb(out, canon);
        puts(out, "' doesn't allow an argument\n");
        return Err(());
    }
    Ok((id, val))
}

pub(super) fn cmd_basenc(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut kind: Option<Kind> = None;
    let mut decode = false;
    let mut ignore = false;
    let mut wrap: usize = 76;
    let mut operand: Option<&[u8]> = None;
    let mut extra: Option<&[u8]> = None;
    let mut only = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (opt, val) = match parse_long(&a[2..], out) {
                Ok(x) => x,
                Err(()) => {
                    out.write(TRY);
                    return 1;
                }
            };
            match opt {
                KindOpt::Wrap => {
                    let v: &[u8] = match val {
                        Some(v) => v,
                        None => {
                            if i + 1 >= cmd.argc {
                                puts(out, "basenc: option '--wrap' requires an argument\n");
                                out.write(TRY);
                                return 1;
                            }
                            i += 1;
                            cmd.argv[i]
                        }
                    };
                    match parse_wrap(v) {
                        Ok(w) => wrap = w,
                        Err(overflow) => {
                            bad_wrap(out, v, overflow);
                            return 1;
                        }
                    }
                }
                KindOpt::Kind(k) => kind = Some(k),
                KindOpt::Decode => decode = true,
                KindOpt::Ignore => ignore = true,
                KindOpt::Help => {
                    out.write(HELP);
                    return 0;
                }
                KindOpt::Version => {
                    puts(out, "basenc (Novus OS nsh) 1.0\n");
                    return 0;
                }
            }
            i += 1;
            continue;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'd' => decode = true,
                    b'i' => ignore = true,
                    b'w' => {
                        let val: &[u8] = if j + 1 < a.len() {
                            &a[j + 1..]
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            cmd.argv[i]
                        } else {
                            puts(out, "basenc: option requires an argument -- 'w'\n");
                            out.write(TRY);
                            return 1;
                        };
                        match parse_wrap(val) {
                            Ok(w) => wrap = w,
                            Err(overflow) => {
                                bad_wrap(out, val, overflow);
                                return 1;
                            }
                        }
                        j = a.len();
                        continue;
                    }
                    c => {
                        puts(out, "basenc: invalid option -- '");
                        out.write(&[c]);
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
        if operand.is_none() {
            operand = Some(a);
        } else if extra.is_none() {
            extra = Some(a);
        }
        i += 1;
    }
    let k = match kind {
        Some(k) => k,
        None => {
            puts(out, "basenc: missing encoding type\n");
            out.write(TRY);
            return 1;
        }
    };
    if let Some(x) = extra {
        puts(out, "basenc: extra operand ");
        quote_to(out, x);
        puts(out, "\n");
        out.write(TRY);
        return 1;
    }

    let mut fd: Option<u64> = None;
    let use_stdin = match operand {
        None => true,
        Some(op) if op == b"-" => true,
        Some(op) => {
            let mut abs = [0u8; PATH_MAX];
            let n = match input_operand_path(shell, op, &mut abs) {
                Ok(n) => n,
                Err(e) => {
                    puts(out, "basenc: ");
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
                    puts(out, "basenc: read error: Is a directory\n");
                    return 1;
                }
                None => {
                    puts(out, "basenc: ");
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
                    puts(out, "basenc: ");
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
        let mut q64 = [0i8; 4];
        let mut n64 = 0usize;
        let mut q32 = [0i8; 8];
        let mut n32 = 0usize;
        let mut half: i8 = -1;
        let mut acc: u8 = 0;
        let mut nbits = 0usize;
        let mut qz = [0u8; 5];
        let mut nz = 0usize;
        let mut fail = false;
        let res = {
            let mut step = |chunk: &[u8]| -> Result<(), ()> {
                if fail {
                    return Ok(());
                }
                let r = match k {
                    Kind::Base64 => decode_b64(chunk, false, ignore, &mut q64, &mut n64, out),
                    Kind::Base64Url => decode_b64(chunk, true, ignore, &mut q64, &mut n64, out),
                    Kind::Base32 => decode_b32(chunk, false, ignore, &mut q32, &mut n32, out),
                    Kind::Base32Hex => decode_b32(chunk, true, ignore, &mut q32, &mut n32, out),
                    Kind::Base16 => decode_hex(chunk, ignore, &mut half, out),
                    Kind::Base2Msb => decode_bits(chunk, false, ignore, &mut acc, &mut nbits, out),
                    Kind::Base2Lsb => decode_bits(chunk, true, ignore, &mut acc, &mut nbits, out),
                    Kind::Z85 => decode_z85(chunk, ignore, &mut qz, &mut nz, out),
                };
                if r.is_err() {
                    fail = true;
                    return Err(());
                }
                Ok(())
            };
            if use_stdin {
                pump_stdin(stdin, &mut step)
            } else {
                pump_file(fd.unwrap(), &mut step)
            }
        };
        match res {
            Err(0) => {
                puts(out, "basenc: read error: Input/output error\n");
                rc = 1;
            }
            Err(_) => {
                puts(out, "basenc: invalid input\n");
                rc = 1;
            }
            Ok(()) => {
                let leftover = match k {
                    Kind::Base64 | Kind::Base64Url => {
                        if n64 != 0 {
                            flush_b64_partial(&q64, n64, out);
                            true
                        } else {
                            false
                        }
                    }
                    Kind::Base32 | Kind::Base32Hex => n32 != 0,
                    Kind::Base16 => half >= 0,
                    Kind::Base2Msb | Kind::Base2Lsb => nbits != 0,
                    Kind::Z85 => nz != 0,
                };
                if leftover {
                    puts(out, "basenc: invalid input\n");
                    rc = 1;
                }
            }
        }
    } else {
        let mut enc = BitEncoder::new(k, wrap);
        let mut zenc = Z85Encoder::new(wrap);
        let res = {
            let mut step = |chunk: &[u8]| -> Result<(), ()> {
                if k == Kind::Z85 {
                    zenc.feed(chunk, out)
                } else {
                    enc.feed(chunk, out)
                }
            };
            if use_stdin {
                pump_stdin(stdin, &mut step)
            } else {
                pump_file(fd.unwrap(), &mut step)
            }
        };
        match res {
            Err(0) => {
                puts(out, "basenc: read error: Input/output error\n");
                rc = 1;
            }
            Err(_) => {
                puts(out, "basenc: invalid input\n");
                rc = 1;
            }
            Ok(()) => {
                if k == Kind::Z85 {
                    if !zenc.finish(out) {
                        puts(out, "basenc: invalid input (length must be multiple of 4 characters)\n");
                        rc = 1;
                    }
                } else {
                    enc.finish(out);
                }
            }
        }
    }
    if let Some(f) = fd {
        fs::close(f);
    }
    rc
}

/* Streaming bit encoder used across read chunks. */
struct BitEncoder {
    kind: Kind,
    wrap: usize,
    col: usize,
    wrote: bool,
    emitted: usize,
    acc: u32,
    nbits: u32,
}

impl BitEncoder {
    fn new(kind: Kind, wrap: usize) -> BitEncoder {
        BitEncoder {
            kind,
            wrap,
            col: 0,
            wrote: false,
            emitted: 0,
            acc: 0,
            nbits: 0,
        }
    }

    fn push(&mut self, ch: u8, out: &mut dyn Sink) {
        out.write(&[ch]);
        self.wrote = true;
        self.emitted += 1;
        if self.wrap > 0 {
            self.col += 1;
            if self.col == self.wrap {
                out.write(b"\n");
                self.col = 0;
            }
        }
    }

    fn feed(&mut self, data: &[u8], out: &mut dyn Sink) -> Result<(), ()> {
        let (alpha, bits): (&[u8], u32) = match self.kind {
            Kind::Base64 => (ALPHA64, 6),
            Kind::Base64Url => (ALPHA64URL, 6),
            Kind::Base32 => (ALPHA32, 5),
            Kind::Base32Hex => (ALPHA32HEX, 5),
            Kind::Base16 => (ALPHA16, 4),
            Kind::Base2Msb => (b"01", 1),
            Kind::Base2Lsb => (b"01", 1),
            Kind::Z85 => return Ok(()),
        };
        if self.kind == Kind::Base2Lsb {
            for &b in data {
                let mut k = 0u32;
                while k < 8 {
                    self.push(if ((b >> k) & 1) != 0 { b'1' } else { b'0' }, out);
                    k += 1;
                }
            }
            return Ok(());
        }
        let mask: u32 = (1u32 << bits) - 1;
        for &b in data {
            self.acc = (self.acc << 8) | b as u32;
            self.nbits += 8;
            while self.nbits >= bits {
                let shift = self.nbits - bits;
                let idx = ((self.acc >> shift) & mask) as usize;
                self.push(alpha[idx], out);
                self.nbits -= bits;
                self.acc &= if self.nbits == 0 { 0 } else { (1u32 << self.nbits) - 1 };
            }
        }
        Ok(())
    }

    fn finish(&mut self, out: &mut dyn Sink) {
        let (alpha, bits, block): (&[u8], u32, usize) = match self.kind {
            Kind::Base64 => (ALPHA64, 6, 4),
            Kind::Base64Url => (ALPHA64URL, 6, 4),
            Kind::Base32 => (ALPHA32, 5, 8),
            Kind::Base32Hex => (ALPHA32HEX, 5, 8),
            Kind::Base16 => (ALPHA16, 4, 2),
            Kind::Base2Msb | Kind::Base2Lsb => (b"01", 1, 8),
            Kind::Z85 => return,
        };
        if self.nbits > 0 {
            let mask: u32 = (1u32 << bits) - 1;
            let idx = ((self.acc << (bits - self.nbits)) & mask) as usize;
            self.push(alpha[idx], out);
            self.nbits = 0;
        }
        if block > 1 {
            let pad = (block - (self.emitted % block)) % block;
            let mut k = 0usize;
            while k < pad {
                self.push(b'=', out);
                k += 1;
            }
        }
        if self.wrap > 0 && self.wrote && self.col != 0 {
            out.write(b"\n");
            self.col = 0;
        }
    }
}

struct Z85Encoder {
    wrap: usize,
    col: usize,
    wrote: bool,
    pend: [u8; 4],
    pn: usize,
    buf: [u8; 1024],
    blen: usize,
}

impl Z85Encoder {
    fn new(wrap: usize) -> Z85Encoder {
        Z85Encoder {
            wrap,
            col: 0,
            wrote: false,
            pend: [0u8; 4],
            pn: 0,
            buf: [0u8; 1024],
            blen: 0,
        }
    }

    fn flush(&mut self, out: &mut dyn Sink) {
        if self.blen > 0 {
            out.write(&self.buf[..self.blen]);
            self.blen = 0;
        }
    }

    fn push(&mut self, ch: u8, out: &mut dyn Sink) {
        if self.blen == self.buf.len() {
            self.flush(out);
        }
        self.buf[self.blen] = ch;
        self.blen += 1;
        self.wrote = true;
        if self.wrap > 0 {
            self.col += 1;
            if self.col == self.wrap {
                if self.blen == self.buf.len() {
                    self.flush(out);
                }
                self.buf[self.blen] = b'\n';
                self.blen += 1;
                self.col = 0;
            }
        }
    }

    fn feed(&mut self, data: &[u8], out: &mut dyn Sink) -> Result<(), ()> {
        for &b in data {
            self.pend[self.pn] = b;
            self.pn += 1;
            if self.pn == 4 {
                let v = ((self.pend[0] as u32) << 24)
                    | ((self.pend[1] as u32) << 16)
                    | ((self.pend[2] as u32) << 8)
                    | self.pend[3] as u32;
                let divs: [u32; 5] = [52200625, 614125, 7225, 85, 1];
                let mut k = 0usize;
                while k < 5 {
                    let d = (v / divs[k]) % 85;
                    let ch = ALPHAZ85[d as usize];
                    self.push(ch, out);
                    k += 1;
                }
                self.pn = 0;
            }
        }
        Ok(())
    }

    fn finish(&mut self, out: &mut dyn Sink) -> bool {
        if self.pn != 0 {
            return false;
        }
        if self.wrap > 0 && self.wrote && self.col != 0 {
            if self.blen == self.buf.len() {
                self.flush(out);
            }
            self.buf[self.blen] = b'\n';
            self.blen += 1;
            self.col = 0;
        }
        self.flush(out);
        true
    }
}
