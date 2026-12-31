//! `md5sum`: print or check MD5 (128-bit) message digests.
//!
//! nsh could not verify downloaded or copied files at all: `md5sum FILE`
//! failed with "command not found" and there was no MD5 implementation in the
//! shell crate. Input is hashed in 4 KiB chunks (`fs::IO_MAX`), so files much
//! larger than any fixed shell buffer work without a heap.
//!
//! Supported forms:
//!   md5sum [FILE]...              classic "<hex>  <name>" (GNU default)
//!   md5sum -b FILE                binary marker: "<hex> *<name>"
//!   md5sum --tag FILE             "MD5 (<name>) = <hex>"
//!   md5sum -z FILE                NUL-terminated lines, no name escaping
//!   md5sum -c [--quiet] [--status] [--warn] [--strict]
//!             [--ignore-missing] [LIST]...
//!                                 verify checksum lines from LIST or stdin
//!
//! Like GNU, names containing a backslash or newline are escaped with a
//! leading backslash on the line and `\\` / `\n` in the name (disabled by
//! -z), and checking accepts both GNU classic lines ("hex  name" / "hex
//! *name") and BSD tag lines ("MD5 (name) = hex"), relative or absolute
//! names.

use super::csplit::{abs_raw_path, errno_text, lexical_path_error, PATH_TARGET_NO_CREATE};
use super::cut::put_filename;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{SVC_EACCES, SVC_EIO, SVC_EISDIR, SVC_ENOENT};

const MD5SUM_HELP: &str = r#"Usage: md5sum [OPTION]... [FILE]...
Print or check MD5 (128-bit) checksums.

With no FILE, or when FILE is -, read standard input.

  -b, --binary         read in binary mode
  -c, --check          read MD5 sums from the FILEs and check them
      --tag            create a BSD-style checksum
  -t, --text           read in text mode (default)
  -z, --zero           end each output line with NUL, not newline,
                       and disable file name escaping

The following five options are useful only when verifying checksums:
      --ignore-missing  don't fail or report status for missing files
      --quiet          don't print OK for each successfully verified file
      --status         don't output anything, status code shows success
      --strict         exit non-zero for improperly formatted checksum lines
  -w, --warn           warn about improperly formatted checksum lines

      --help     display this help and exit
      --version  output version information and exit

The sums are computed as described in RFC 1321.  When checking, the input
should be a former output of this program.  The default mode is to print a
line with checksum, a space, a character indicating input mode ('*' for binary,
' ' for text or where binary is insignificant), and name for each FILE.

Note: There is no difference between binary mode and text mode on GNU systems.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/md5sum>
or available locally via: info '(coreutils) md5sum invocation'
"#;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn put_usize(out: &mut dyn Sink, mut n: usize) {
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    if n == 0 {
        puts(out, "0");
        return;
    }
    while n > 0 {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    out.write(&buf[i..]);
}

/* ---- MD5 (RFC 1321) ------------------------------------------------ */

const MD5_K: [u32; 64] = [
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
];

const MD5_S: [u32; 64] = [
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
];

#[derive(Clone)]
pub(super) struct Md5 {
    h: [u32; 4],
    buf: [u8; 64],
    len: usize,
    total: u64,
}

impl Md5 {
    pub(super) fn new() -> Md5 {
        Md5 {
            h: [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476],
            buf: [0u8; 64],
            len: 0,
            total: 0,
        }
    }

    fn compress(&mut self, block: &[u8; 64]) {
        let mut m = [0u32; 16];
        let mut i = 0usize;
        while i < 16 {
            let o = i * 4;
            m[i] = (block[o] as u32)
                | ((block[o + 1] as u32) << 8)
                | ((block[o + 2] as u32) << 16)
                | ((block[o + 3] as u32) << 24);
            i += 1;
        }
        let (mut a, mut b, mut c, mut d) = (self.h[0], self.h[1], self.h[2], self.h[3]);
        let mut i = 0usize;
        while i < 64 {
            let (f, g) = if i < 16 {
                ((b & c) | (!b & d), i)
            } else if i < 32 {
                ((d & b) | (!d & c), (5 * i + 1) % 16)
            } else if i < 48 {
                (b ^ c ^ d, (3 * i + 5) % 16)
            } else {
                (c ^ (b | !d), (7 * i) % 16)
            };
            let sum = a
                .wrapping_add(f)
                .wrapping_add(MD5_K[i])
                .wrapping_add(m[g]);
            let next = b.wrapping_add(sum.rotate_left(MD5_S[i]));
            a = d;
            d = c;
            c = b;
            b = next;
            i += 1;
        }
        self.h[0] = self.h[0].wrapping_add(a);
        self.h[1] = self.h[1].wrapping_add(b);
        self.h[2] = self.h[2].wrapping_add(c);
        self.h[3] = self.h[3].wrapping_add(d);
    }

    pub(super) fn update(&mut self, data: &[u8]) {
        self.total = self.total.wrapping_add(data.len() as u64);
        let mut off = 0usize;
        if self.len != 0 {
            let take = (64 - self.len).min(data.len());
            self.buf[self.len..self.len + take].copy_from_slice(&data[..take]);
            self.len += take;
            off += take;
            if self.len == 64 {
                let block = self.buf;
                self.compress(&block);
                self.len = 0;
            }
        }
        while off + 64 <= data.len() {
            let mut block = [0u8; 64];
            block.copy_from_slice(&data[off..off + 64]);
            self.compress(&block);
            off += 64;
        }
        if off < data.len() {
            let rem = data.len() - off;
            self.buf[..rem].copy_from_slice(&data[off..]);
            self.len = rem;
        }
    }

    pub(super) fn finish(mut self) -> [u8; 16] {
        let bits = self.total.wrapping_mul(8);
        let mut pad = [0u8; 120];
        pad[0] = 0x80;
        let padlen = if self.len < 56 { 56 - self.len } else { 120 - self.len };
        self.update(&pad[..padlen]);
        let lb = bits.to_le_bytes();
        self.update(&lb);
        let mut out = [0u8; 16];
        let mut i = 0usize;
        while i < 4 {
            let b = self.h[i].to_le_bytes();
            out[i * 4..i * 4 + 4].copy_from_slice(&b);
            i += 1;
        }
        out
    }
}

fn hex_val(c: u8) -> i8 {
    match c {
        b'0'..=b'9' => (c - b'0') as i8,
        b'a'..=b'f' => (c - b'a' + 10) as i8,
        b'A'..=b'F' => (c - b'A' + 10) as i8,
        _ => -1,
    }
}

fn print_hex(out: &mut dyn Sink, dig: &[u8; 16]) {
    const H: &[u8; 16] = b"0123456789abcdef";
    let mut buf = [0u8; 32];
    let mut i = 0usize;
    while i < 16 {
        buf[i * 2] = H[(dig[i] >> 4) as usize];
        buf[i * 2 + 1] = H[(dig[i] & 15) as usize];
        i += 1;
    }
    out.write(&buf);
}

fn parse_hex32(s: &[u8]) -> Option<[u8; 16]> {
    if s.len() != 32 {
        return None;
    }
    let mut out = [0u8; 16];
    let mut i = 0usize;
    while i < 16 {
        let hi = hex_val(s[i * 2]);
        let lo = hex_val(s[i * 2 + 1]);
        if hi < 0 || lo < 0 {
            return None;
        }
        out[i] = ((hi as u8) << 4) | (lo as u8);
        i += 1;
    }
    Some(out)
}

/* ---- file/stdin hashing -------------------------------------------- */

/// Resolve NAME the way GNU md5sum's fopen does: no tilde expansion and no
/// path normalisation, with lexical ENOTDIR/ENOENT/ENAMETOOLONG checks so
/// `file/` and `file/.` report `Not a directory` while missing files keep
/// their raw spelling in diagnostics.
fn path_abs(shell: &Shell, name: &[u8], abs: &mut [u8; PATH_MAX]) -> Result<usize, i64> {
    let n = abs_raw_path(shell, name, abs)?;
    let e = lexical_path_error(&abs[..n], PATH_TARGET_NO_CREATE);
    if e != 0 {
        return Err(e);
    }
    Ok(n)
}

fn diag(out: &mut dyn Sink, name: &[u8], code: i64) {
    puts(out, "md5sum: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, errno_text(code));
    puts(out, "\n");
}

fn hash_stdin(stdin: &mut Stdin) -> [u8; 16] {
    let mut h = Md5::new();
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    h.finish()
}

fn hash_named(
    shell: &mut Shell,
    name: &[u8],
    stdin: &mut Stdin,
    allow_stdin: bool,
) -> Result<[u8; 16], i64> {
    if allow_stdin && name == b"-" {
        return Ok(hash_stdin(stdin));
    }
    let mut abs = [0u8; PATH_MAX];
    let n = path_abs(shell, name, &mut abs)?;
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => return Err(SVC_EISDIR),
        None => return Err(SVC_ENOENT),
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => return Err(SVC_EACCES),
    };
    let mut h = Md5::new();
    let mut buf = [0u8; fs::IO_MAX];
    let mut err = None;
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            err = Some(SVC_EIO);
            break;
        }
        if r == 0 {
            break;
        }
        h.update(&buf[..r as usize]);
    }
    fs::close(fd);
    match err {
        Some(e) => Err(e),
        None => Ok(h.finish()),
    }
}

fn needs_escape(name: &[u8]) -> bool {
    let mut i = 0usize;
    while i < name.len() {
        if name[i] == b'\\' || name[i] == b'\n' {
            return true;
        }
        i += 1;
    }
    false
}

/// Write a file name as GNU coreutils does: a backslash becomes `\\` and a
/// newline becomes `\n`. The caller emits the leading line backslash.
fn emit_escaped(out: &mut dyn Sink, name: &[u8]) {
    let mut i = 0usize;
    while i < name.len() {
        let b = name[i];
        if b == b'\\' {
            puts(out, "\\\\");
        } else if b == b'\n' {
            puts(out, "\\n");
        } else {
            out.write(&[b]);
        }
        i += 1;
    }
}

fn emit_digest(
    out: &mut dyn Sink,
    dig: &[u8; 16],
    name: &[u8],
    binary: bool,
    tag: bool,
    zero: bool,
) {
    let esc = !zero && needs_escape(name);
    if esc {
        out.write(b"\\");
    }
    if tag {
        puts(out, "MD5 (");
        if esc {
            emit_escaped(out, name);
        } else {
            putb(out, name);
        }
        puts(out, ") = ");
        print_hex(out, dig);
    } else {
        print_hex(out, dig);
        if binary {
            puts(out, " *");
        } else {
            puts(out, "  ");
        }
        if esc {
            emit_escaped(out, name);
        } else {
            putb(out, name);
        }
    }
    out.write(&[if zero { 0 } else { b'\n' }]);
}

/* ---- option parsing ------------------------------------------------ */

#[derive(Clone, Copy)]
struct Opts {
    /// -1 default, 0 for -t/--text, 1 for -b/--binary or --tag (GNU keeps
    /// the same tri-state so option validation can tell "unspecified" from
    /// an explicit text/binary mode).
    binary: i8,
    tag: bool,
    zero: bool,
    check: bool,
    /// GNU's last-one-wins verification mode: --status sets status_only,
    /// -w/--warn sets warn, --quiet sets quiet, each clearing the others.
    status_only: bool,
    quiet: bool,
    warn: bool,
    strict: bool,
    ignore_missing: bool,
}

const OPT_IGNORE_MISSING: u8 = 1;
const OPT_QUIET: u8 = 2;
const OPT_STATUS: u8 = 3;
const OPT_STRICT: u8 = 4;
const OPT_TAG: u8 = 5;
const OPT_HELP: u8 = 6;
const OPT_VERSION: u8 = 7;

/// GNU 8.32 md5sum long_options order (getopt_long ambiguity diagnostics
/// list possibilities in this exact order).
const LONG_OPTS: [(&[u8], u8); 12] = [
    (b"binary", b'b'),
    (b"check", b'c'),
    (b"ignore-missing", OPT_IGNORE_MISSING),
    (b"quiet", OPT_QUIET),
    (b"status", OPT_STATUS),
    (b"text", b't'),
    (b"warn", b'w'),
    (b"strict", OPT_STRICT),
    (b"tag", OPT_TAG),
    (b"zero", b'z'),
    (b"help", OPT_HELP),
    (b"version", OPT_VERSION),
];

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'md5sum --help' for more information.\n");
}

fn parse_opts(cmd: &Cmd, out: &mut dyn Sink, ops: &mut [usize; MAX_ARGS]) -> Result<(Opts, usize), i32> {
    let mut o = Opts {
        binary: -1,
        tag: false,
        zero: false,
        check: false,
        status_only: false,
        quiet: false,
        warn: false,
        strict: false,
        ignore_missing: false,
    };
    let mut nops = 0usize;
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
            let body = &a[2..];
            let mut eq_at = None;
            let mut k = 0usize;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let name = match eq_at {
                Some(k) => &body[..k],
                None => body,
            };
            let mut exact: Option<usize> = None;
            let mut mcount = 0usize;
            let mut matches = [0usize; 12];
            let mut idx = 0usize;
            while idx < LONG_OPTS.len() {
                let canon = LONG_OPTS[idx].0;
                if canon.len() == name.len() && canon == name {
                    exact = Some(idx);
                    break;
                }
                if name.len() < canon.len() && &canon[..name.len()] == name {
                    matches[mcount] = idx;
                    mcount += 1;
                }
                idx += 1;
            }
            let found = if let Some(x) = exact {
                x
            } else if mcount == 0 {
                puts(out, "md5sum: unrecognized option '--");
                putb(out, body);
                puts(out, "'\n");
                try_help(out);
                return Err(1);
            } else if mcount > 1 {
                puts(out, "md5sum: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut j = 0usize;
                while j < mcount {
                    puts(out, " '--");
                    putb(out, LONG_OPTS[matches[j]].0);
                    puts(out, "'");
                    j += 1;
                }
                puts(out, "\n");
                try_help(out);
                return Err(1);
            } else {
                matches[0]
            };
            let (canon, val) = LONG_OPTS[found];
            if eq_at.is_some() {
                puts(out, "md5sum: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return Err(1);
            }
            match val {
                b'b' => o.binary = 1,
                b'c' => o.check = true,
                b't' => o.binary = 0,
                b'w' => {
                    o.status_only = false;
                    o.warn = true;
                    o.quiet = false;
                }
                b'z' => o.zero = true,
                OPT_IGNORE_MISSING => o.ignore_missing = true,
                OPT_QUIET => {
                    o.status_only = false;
                    o.warn = false;
                    o.quiet = true;
                }
                OPT_STATUS => {
                    o.status_only = true;
                    o.warn = false;
                    o.quiet = false;
                }
                OPT_STRICT => o.strict = true,
                OPT_TAG => {
                    o.tag = true;
                    o.binary = 1;
                }
                OPT_HELP => {
                    out.write(MD5SUM_HELP.as_bytes());
                    return Err(0);
                }
                OPT_VERSION => {
                    puts(out, "md5sum (Novus OS nsh) 1.0\n");
                    return Err(0);
                }
                _ => {}
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'b' => o.binary = 1,
                    b't' => o.binary = 0,
                    b'c' => o.check = true,
                    b'w' => {
                        o.status_only = false;
                        o.warn = true;
                        o.quiet = false;
                    }
                    b'z' => o.zero = true,
                    ch => {
                        puts(out, "md5sum: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        try_help(out);
                        return Err(1);
                    }
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        if nops >= MAX_ARGS {
            puts(out, "md5sum: too many operands\n");
            return Err(2);
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }
    Ok((o, nops))
}

fn option_error(out: &mut dyn Sink, msg: &str) -> i32 {
    puts(out, "md5sum: ");
    puts(out, msg);
    puts(out, "\n");
    try_help(out);
    1
}

/* ---- checksum-list verification ------------------------------------ */

struct CheckStats {
    /// True once at least one line parsed and its computed digest matched.
    matched: bool,
    mismatch: usize,
    unreadable: usize,
    malformed: usize,
    properly_formatted: bool,
}

impl CheckStats {
    fn new() -> CheckStats {
        CheckStats {
            matched: false,
            mismatch: 0,
            unreadable: 0,
            malformed: 0,
            properly_formatted: false,
        }
    }
}

struct ParsedLine<'a> {
    name: &'a [u8],
    expect: [u8; 16],
}

fn is_white(c: u8) -> bool {
    c == b' ' || c == b'\t'
}

/// GNU filename_unescape: only `\\` and `\n` are accepted after a leading
/// escaping backslash; a dangling or unknown escape makes the line
/// improperly formatted.
fn decode_name<'a>(raw: &'a [u8], escaped: bool, dec: &'a mut [u8; 2048]) -> Option<&'a [u8]> {
    if !escaped {
        return Some(raw);
    }
    let mut n = 0usize;
    let mut i = 0usize;
    while i < raw.len() {
        let b = raw[i];
        if b == b'\\' {
            if i + 1 >= raw.len() {
                return None;
            }
            i += 1;
            let outb = match raw[i] {
                b'n' => b'\n',
                b'\\' => b'\\',
                _ => return None,
            };
            if n >= dec.len() {
                return None;
            }
            dec[n] = outb;
            n += 1;
            i += 1;
        } else {
            if b == 0 || n >= dec.len() {
                return None;
            }
            dec[n] = b;
            n += 1;
            i += 1;
        }
    }
    Some(&dec[..n])
}

fn parse_check_line<'a>(
    line: &'a [u8],
    dec: &'a mut [u8; 2048],
    bsd_reversed: &mut i8,
) -> Option<ParsedLine<'a>> {
    /* GNU skips leading blanks before checking for the escaping backslash or
     * the digest (`   hash  name` is accepted). */
    let mut i = 0usize;
    while i < line.len() && is_white(line[i]) {
        i += 1;
    }
    let escaped = if i < line.len() && line[i] == b'\\' {
        i += 1;
        true
    } else {
        false
    };
    let body = &line[i..];

    /* BSD tag form: "MD5 (name) = <hex>" (the space after MD5 is optional). */
    if body.len() >= 3 && &body[..3] == b"MD5" {
        let mut j = 3usize;
        if j < body.len() && body[j] == b' ' {
            j += 1;
        }
        if j < body.len() && body[j] == b'(' {
            let name_start = j + 1;
            /* Find the last ')' so file names containing ')' still parse. */
            let mut p = body.len();
            let mut close = None;
            while p > name_start {
                p -= 1;
                if body[p] == b')' {
                    close = Some(p);
                    break;
                }
            }
            let p = close?;
            let name = decode_name(&body[name_start..p], escaped, dec)?;
            let mut q = p + 1;
            while q < body.len() && is_white(body[q]) {
                q += 1;
            }
            if q >= body.len() || body[q] != b'=' {
                return None;
            }
            q += 1;
            while q < body.len() && is_white(body[q]) {
                q += 1;
            }
            let hex = &body[q..];
            if hex.len() != 32 {
                return None;
            }
            let expect = parse_hex32(hex)?;
            return Some(ParsedLine { name, expect });
        }
        return None;
    }

    /* GNU classic form.  After the hex digest exactly one whitespace byte is
     * the separator.  A following ' ' or '*' is the text/binary indicator and
     * is consumed unless the first line established the one-space "BSD
     * reversed" layout; otherwise the name starts immediately after the first
     * whitespace (so a filename with no leading space works with just one
     * space after the digest). */
    if body.len() < 34 {
        return None;
    }
    let expect = parse_hex32(&body[..32])?;
    if !is_white(body[32]) {
        return None;
    }
    let mut q = 33usize;
    let rem = body.len() - q;
    if rem == 1 || (body[q] != b' ' && body[q] != b'*') {
        if *bsd_reversed == 0 {
            return None;
        }
        *bsd_reversed = 1;
    } else if *bsd_reversed != 1 {
        *bsd_reversed = 0;
        q += 1;
    }
    let name = decode_name(&body[q..], escaped, dec)?;
    Some(ParsedLine { name, expect })
}

/// Emit a file name on a verification result line.  GNU only escapes here
/// (and adds the leading line backslash) when the name contains a newline;
/// plain backslashes stay literal in OK/FAILED lines.
fn emit_check_name(out: &mut dyn Sink, name: &[u8]) {
    let needs = name.iter().any(|&c| c == b'\n') && true;
    if needs {
        out.write(b"\\");
        emit_escaped(out, name);
    } else {
        putb(out, name);
    }
}

fn list_line(
    line: &[u8],
    lineno: usize,
    overflow: bool,
    list_name: &[u8],
    list_uses_stdin: bool,
    o: &Opts,
    bsd_reversed: &mut i8,
    shell: &mut Shell,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    st: &mut CheckStats,
) {
    /* Comment lines start with '#' in column one and are ignored entirely. */
    if line.first() == Some(&b'#') {
        return;
    }
    let mut dec = [0u8; 2048];
    let parsed = if overflow {
        None
    } else {
        parse_check_line(line, &mut dec, bsd_reversed)
    };
    let parsed = match parsed {
        Some(p) if list_uses_stdin && p.name == b"-" => None,
        other => other,
    };
    let p = match parsed {
        Some(p) => p,
        None => {
            st.malformed += 1;
            if o.warn {
                puts(out, "md5sum: ");
                put_filename(out, list_name);
                puts(out, ": ");
                put_usize(out, lineno);
                puts(out, ": improperly formatted MD5 checksum line\n");
            }
            return;
        }
    };
    st.properly_formatted = true;
    match hash_named(shell, p.name, stdin, !list_uses_stdin) {
        Err(e) if e == SVC_ENOENT && o.ignore_missing => {}
        Err(e) => {
            st.unreadable += 1;
            /* Even --status still reports why a listed file could not be
             * opened; it only suppresses the verification summary lines. */
            diag(out, p.name, e);
            if !o.status_only {
                emit_check_name(out, p.name);
                puts(out, ": FAILED open or read\n");
            }
        }
        Ok(actual) => {
            if actual == p.expect {
                st.matched = true;
                if !o.status_only && !o.quiet {
                    emit_check_name(out, p.name);
                    puts(out, ": OK\n");
                }
            } else {
                st.mismatch += 1;
                if !o.status_only {
                    emit_check_name(out, p.name);
                    puts(out, ": FAILED\n");
                }
            }
        }
    }
}

struct LineBuf {
    buf: [u8; 2048],
    len: usize,
    overflow: bool,
    lineno: usize,
}

impl LineBuf {
    fn new() -> LineBuf {
        LineBuf { buf: [0u8; 2048], len: 0, overflow: false, lineno: 0 }
    }

    fn emit(&mut self, list_name: &[u8], list_uses_stdin: bool, o: &Opts, bsd_reversed: &mut i8,
            shell: &mut Shell, stdin: &mut Stdin, out: &mut dyn Sink, st: &mut CheckStats) {
        self.lineno += 1;
        let n = self.len;
        let line = &self.buf[..n];
        list_line(line, self.lineno, self.overflow, list_name, list_uses_stdin, o,
                  bsd_reversed, shell, stdin, out, st);
        self.len = 0;
        self.overflow = false;
    }

    fn feed(&mut self, chunk: &[u8], list_name: &[u8], list_uses_stdin: bool, o: &Opts,
            bsd_reversed: &mut i8, shell: &mut Shell, stdin: &mut Stdin,
            out: &mut dyn Sink, st: &mut CheckStats) {
        let mut i = 0usize;
        while i < chunk.len() {
            let b = chunk[i];
            if b == b'\n' {
                self.emit(list_name, list_uses_stdin, o, bsd_reversed, shell, stdin, out, st);
            } else if self.len < self.buf.len() {
                self.buf[self.len] = b;
                self.len += 1;
            } else {
                self.overflow = true;
            }
            i += 1;
        }
    }

    fn finish(&mut self, list_name: &[u8], list_uses_stdin: bool, o: &Opts, bsd_reversed: &mut i8,
              shell: &mut Shell, stdin: &mut Stdin, out: &mut dyn Sink, st: &mut CheckStats) {
        if self.len != 0 || self.overflow {
            self.emit(list_name, list_uses_stdin, o, bsd_reversed, shell, stdin, out, st);
        }
    }
}

fn check_finish(
    list_name: &[u8],
    o: &Opts,
    out: &mut dyn Sink,
    st: &CheckStats,
) -> bool {
    if !st.properly_formatted {
        /* GNU reports this even under --status/--quiet: the list itself was
         * unusable, so silence would hide why the checksum run failed. */
        puts(out, "md5sum: ");
        put_filename(out, list_name);
        puts(out, ": no properly formatted MD5 checksum lines found\n");
        return false;
    }
    if !o.status_only {
        if st.malformed > 0 {
            puts(out, "md5sum: WARNING: ");
            put_usize(out, st.malformed);
            if st.malformed == 1 {
                puts(out, " line is improperly formatted\n");
            } else {
                puts(out, " lines are improperly formatted\n");
            }
        }
        if st.unreadable > 0 {
            puts(out, "md5sum: WARNING: ");
            put_usize(out, st.unreadable);
            if st.unreadable == 1 {
                puts(out, " listed file could not be read\n");
            } else {
                puts(out, " listed files could not be read\n");
            }
        }
        if st.mismatch > 0 {
            puts(out, "md5sum: WARNING: ");
            put_usize(out, st.mismatch);
            if st.mismatch == 1 {
                puts(out, " computed checksum did NOT match\n");
            } else {
                puts(out, " computed checksums did NOT match\n");
            }
        }
        if o.ignore_missing && !st.matched {
            puts(out, "md5sum: ");
            put_filename(out, list_name);
            puts(out, ": no file was verified\n");
        }
    }
    st.matched
        && st.mismatch == 0
        && st.unreadable == 0
        && (!o.strict || st.malformed == 0)
}

fn check_list_read_error(out: &mut dyn Sink, list_name: &[u8]) {
    puts(out, "md5sum: ");
    put_filename(out, list_name);
    puts(out, ": read error\n");
}

fn check_list(
    list_name: &[u8],
    use_stdin: bool,
    bsd_reversed: &mut i8,
    shell: &mut Shell,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    o: &Opts,
) -> bool {
    let mut lb = LineBuf::new();
    let mut st = CheckStats::new();
    if use_stdin {
        let dname: &[u8] = b"standard input";
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let n = stdin.read(&mut buf);
            if n == 0 {
                break;
            }
            lb.feed(&buf[..n], dname, true, o, bsd_reversed, shell, stdin, out, &mut st);
        }
        lb.finish(dname, true, o, bsd_reversed, shell, stdin, out, &mut st);
        return check_finish(dname, o, out, &st);
    }
    let mut abs = [0u8; PATH_MAX];
    let n = match path_abs(shell, list_name, &mut abs) {
        Ok(n) => n,
        Err(e) => {
            diag(out, list_name, e);
            return false;
        }
    };
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(s) if s.mode == fs::MODE_DIR => {
            /* GNU opens the directory and reports ferror as a bare
             * "<name>: read error" without a strerror suffix. */
            check_list_read_error(out, list_name);
            return false;
        }
        None => {
            diag(out, list_name, SVC_ENOENT);
            return false;
        }
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            diag(out, list_name, SVC_EACCES);
            return false;
        }
    };
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            fs::close(fd);
            check_list_read_error(out, list_name);
            return false;
        }
        if r == 0 {
            break;
        }
        lb.feed(&buf[..r as usize], list_name, false, o, bsd_reversed, shell, stdin, out, &mut st);
    }
    fs::close(fd);
    lb.finish(list_name, false, o, bsd_reversed, shell, stdin, out, &mut st);
    check_finish(list_name, o, out, &st)
}

pub(super) fn cmd_md5sum(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut ops = [0usize; MAX_ARGS];
    let (o, nops) = match parse_opts(cmd, out, &mut ops) {
        Ok(v) => v,
        Err(rc) => return rc,
    };

    /* GNU coreutils 8.32 validation order after option parsing. */
    if o.tag && o.binary == 0 {
        return option_error(out, "--tag does not support --text mode");
    }
    if o.zero && o.check {
        return option_error(out, "the --zero option is not supported when verifying checksums");
    }
    if o.tag && o.check {
        return option_error(out, "the --tag option is meaningless when verifying checksums");
    }
    if o.binary >= 0 && o.check {
        return option_error(out, "the --binary and --text options are meaningless when verifying checksums");
    }
    if o.ignore_missing && !o.check {
        return option_error(out, "the --ignore-missing option is meaningful only when verifying checksums");
    }
    if o.status_only && !o.check {
        return option_error(out, "the --status option is meaningful only when verifying checksums");
    }
    if o.warn && !o.check {
        return option_error(out, "the --warn option is meaningful only when verifying checksums");
    }
    if o.quiet && !o.check {
        return option_error(out, "the --quiet option is meaningful only when verifying checksums");
    }
    if o.strict && !o.check {
        return option_error(out, "the --strict option is meaningful only when verifying checksums");
    }

    if !o.check {
        let mut rc = 0i32;
        if nops == 0 {
            let dig = hash_stdin(stdin);
            emit_digest(out, &dig, b"-", o.binary == 1, o.tag, o.zero);
            return 0;
        }
        let mut k = 0usize;
        while k < nops {
            let name = cmd.argv[ops[k]];
            match hash_named(shell, name, stdin, true) {
                Ok(dig) => emit_digest(out, &dig, name, o.binary == 1, o.tag, o.zero),
                Err(e) => {
                    diag(out, name, e);
                    rc = 1;
                }
            }
            k += 1;
        }
        return rc;
    }

    let mut list_err = false;
    let mut bsd_reversed: i8 = -1;
    if nops == 0 {
        if !check_list(b"-", true, &mut bsd_reversed, shell, stdin, out, &o) {
            list_err = true;
        }
    } else {
        let mut k = 0usize;
        while k < nops {
            let name = cmd.argv[ops[k]];
            let use_stdin = name == b"-";
            if !check_list(name, use_stdin, &mut bsd_reversed, shell, stdin, out, &o) {
                list_err = true;
            }
            k += 1;
        }
    }
    if list_err { 1 } else { 0 }
}
