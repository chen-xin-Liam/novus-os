//! `xxd`: make a hex dump or C include file from a byte stream.
//!
//! Matches the commonly used `xxd 2021-10-22` option set: normal 16-bit
//! grouped hex dumps, `-b` binary digits, `-e` little-endian word groups,
//! `-i` C include output, `-ps` plain hex, `-c`/`-g`/`-l`/`-s`/`-o`, `-u`,
//! `-d`, `-a` autoskip (for hex/bit/endian dumps), stdin/outfile support and
//! xxd's exit codes (1 usage, 2 input, 3 output, 4 seek, 5 reverse seek).
//! `-r` reverses (or patches, when writing to a file) a hex dump back into
//! binary, including `-r -p` plain hex and `-r -s off`; `-E` swaps the ASCII
//! column for xxd's EBCDIC-to-ASCII table.  All buffers are fixed static
//! storage (no heap).

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;

const XXD_HELP: &str = r#"Usage:
       xxd [options] [infile [outfile]]
    or
       xxd -r [-s [-]offset] [-c cols] [-ps] [infile [outfile]]
Options:
    -a          toggle autoskip: A single '*' replaces nul-lines. Default off.
    -b          binary digit dump (incompatible with -ps,-i,-r). Default hex.
    -C          capitalize variable names in C include file style (-i).
    -c cols     format <cols> octets per line. Default 16 (-i: 12, -ps: 30).
    -E          show characters in EBCDIC. Default ASCII.
    -e          little-endian dump (incompatible with -ps,-i,-r).
    -g bytes    number of octets per group in normal output. Default 2 (-e: 4).
    -h          print this summary.
    -i          output in C include file style.
    -l len      stop after <len> octets.
    -o off      add <off> to the displayed file position.
    -ps         output in postscript plain hexdump style.
    -r          reverse operation: convert (or patch) hexdump into binary.
    -r -s off   revert with <off> added to file positions found in hexdump.
    -d          show offset in decimal instead of hex.
    -s [+][-]seek  start at <seek> bytes abs. (or +: rel.) infile offset.
    -u          use upper case hex letters.
    -v          show version: "xxd (Novus OS nsh) 1.0".
"#;

const VERSION: &str = "xxd (Novus OS nsh) 1.0\n";

const MAX_LINE: usize = 256;
const BUF_CAP: usize = 4096;
const VAR_CAP: usize = PATH_MAX + 8;

#[derive(Clone, Copy, PartialEq)]
enum Mode {
    Normal,
    Bits,
    Endian,
    Include,
    Plain,
}

struct Opts {
    mode: Mode,
    cols: usize,
    cols_set: bool,
    grp: usize,
    grp_set: bool,
    autoskip: bool,
    dec: bool,
    upper: bool,
    cap_var: bool,
    offset: i64,
    seek: i64,
    limit: Option<u64>,
    ebcdic: bool,
    revert: bool,
    infile: usize,
    outfile: usize,
    has_in: bool,
    has_out: bool,
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn diag_file(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "xxd: ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn usage(out: &mut dyn Sink) -> i32 {
    puts(out, XXD_HELP);
    1
}

fn seek_error(out: &mut dyn Sink) -> i32 {
    puts(out, "xxd: Sorry, cannot seek.\n");
    4
}

fn is_space(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\n' || b == b'\r' || b == 0x0b || b == 0x0c
}

/// xxd parses numeric options like strtol(base 0): leading whitespace and a
/// sign are accepted, `0x` is hexadecimal, a leading `0` is octal, trailing
/// characters are ignored, and an unparseable string becomes 0.
fn parse_num(arg: &[u8]) -> i64 {
    let mut p = 0usize;
    while p < arg.len() && is_space(arg[p]) {
        p += 1;
    }
    let mut neg = false;
    if p < arg.len() && (arg[p] == b'+' || arg[p] == b'-') {
        neg = arg[p] == b'-';
        p += 1;
    }
    let mut base: u64 = 10;
    if p < arg.len() && arg[p] == b'0' {
        if p + 1 < arg.len() && (arg[p + 1] == b'x' || arg[p + 1] == b'X') {
            if p + 2 < arg.len() && arg[p + 2].is_ascii_hexdigit() {
                base = 16;
                p += 2;
            } else {
                return 0;
            }
        } else {
            base = 8;
        }
    }
    let mut val: u64 = 0;
    let mut overflow = false;
    while p < arg.len() {
        let c = arg[p];
        let d = match c {
            b'0'..=b'9' => (c - b'0') as u64,
            b'a'..=b'f' => (c - b'a' + 10) as u64,
            b'A'..=b'F' => (c - b'A' + 10) as u64,
            _ => break,
        };
        if d >= base {
            break;
        }
        if !overflow {
            match val.checked_mul(base).and_then(|v| v.checked_add(d)) {
                Some(v) if v <= i64::MAX as u64 + 1 => val = v,
                _ => {
                    overflow = true;
                    val = if neg { i64::MAX as u64 + 1 } else { i64::MAX as u64 };
                }
            }
        }
        p += 1;
    }
    if neg {
        if overflow || val >= i64::MAX as u64 + 1 {
            i64::MIN
        } else {
            -(val as i64)
        }
    } else if overflow || val > i64::MAX as u64 {
        i64::MAX
    } else {
        val as i64
    }
}

struct ByteIn {
    fd: u64,
    is_stdin: bool,
    buf: [u8; BUF_CAP],
    pos: usize,
    len: usize,
    eof: bool,
    err: bool,
}

impl ByteIn {
    fn stdin() -> ByteIn {
        ByteIn { fd: 0, is_stdin: true, buf: [0; BUF_CAP], pos: 0, len: 0, eof: false, err: false }
    }

    fn file(fd: u64) -> ByteIn {
        ByteIn { fd, is_stdin: false, buf: [0; BUF_CAP], pos: 0, len: 0, eof: false, err: false }
    }

    fn next_byte(&mut self, stdin: &mut Stdin) -> i32 {
        if self.pos >= self.len {
            if self.eof || self.err {
                return -1;
            }
            let n = if self.is_stdin {
                stdin.read(&mut self.buf)
            } else {
                let r = fs::read(self.fd, &mut self.buf);
                if r < 0 {
                    self.err = true;
                    0
                } else {
                    r as usize
                }
            };
            self.pos = 0;
            self.len = n;
            if n == 0 {
                self.eof = true;
                return -1;
            }
        }
        let b = self.buf[self.pos];
        self.pos += 1;
        b as i32
    }

    fn read_line(&mut self, dst: &mut [u8], max: usize, stdin: &mut Stdin) -> usize {
        let mut got = 0usize;
        while got < max {
            if self.pos >= self.len {
                if self.eof || self.err {
                    break;
                }
                let n = if self.is_stdin {
                    stdin.read(&mut self.buf)
                } else {
                    let r = fs::read(self.fd, &mut self.buf);
                    if r < 0 {
                        self.err = true;
                        0
                    } else {
                        r as usize
                    }
                };
                self.pos = 0;
                self.len = n;
                if n == 0 {
                    self.eof = true;
                    break;
                }
            }
            let take = (self.len - self.pos).min(max - got);
            dst[got..got + take].copy_from_slice(&self.buf[self.pos..self.pos + take]);
            self.pos += take;
            got += take;
        }
        got
    }
}

fn hex_val(b: u8) -> i32 {
    if b >= b'0' && b <= b'9' {
        (b - b'0') as i32
    } else if b >= b'a' && b <= b'f' {
        (b - b'a' + 10) as i32
    } else if b >= b'A' && b <= b'F' {
        (b - b'A' + 10) as i32
    } else {
        -1
    }
}

struct Output {
    fd: Option<u64>,
    failed: bool,
}

impl Output {
    fn stdout() -> Output {
        Output { fd: None, failed: false }
    }

    fn file(fd: u64) -> Output {
        Output { fd: Some(fd), failed: false }
    }

    fn write(&mut self, sink: &mut dyn Sink, b: &[u8]) {
        if let Some(fd) = self.fd {
            if !fs::write_all(fd, b) {
                self.failed = true;
            }
        } else {
            sink.write(b);
        }
    }

    fn close(&mut self) {
        if let Some(fd) = self.fd {
            fs::close(fd);
            self.fd = None;
        }
    }
}

fn write_u64_dec(out: &mut Output, sink: &mut dyn Sink, mut v: u64) {
    let mut buf = [0u8; 24];
    let mut i = buf.len();
    loop {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    out.write(sink, &buf[i..]);
}

fn write_offset(out: &mut Output, sink: &mut dyn Sink, disp: i64, dec: bool) {
    if dec {
        if disp < 0 {
            out.write(sink, b"-");
            let mag = (disp as u64).wrapping_neg();
            let mut buf = [0u8; 24];
            let mut i = buf.len();
            let mut n = mag;
            loop {
                i -= 1;
                buf[i] = b'0' + (n % 10) as u8;
                n /= 10;
                if n == 0 {
                    break;
                }
            }
            let len = buf.len() - i;
            let mut pad = 7usize;
            while pad > len {
                out.write(sink, b"0");
                pad -= 1;
            }
            out.write(sink, &buf[i..]);
        } else {
            let mut buf = [0u8; 24];
            let mut i = buf.len();
            let mut n = disp as u64;
            loop {
                i -= 1;
                buf[i] = b'0' + (n % 10) as u8;
                n /= 10;
                if n == 0 {
                    break;
                }
            }
            let len = buf.len() - i;
            let mut pad = 8usize;
            while pad > len {
                out.write(sink, b"0");
                pad -= 1;
            }
            out.write(sink, &buf[i..]);
        }
    } else {
        let u = disp as u64;
        let digits = b"0123456789abcdef";
        let mut buf = [0u8; 24];
        let mut i = buf.len();
        let mut n = u;
        loop {
            i -= 1;
            buf[i] = digits[(n & 0xf) as usize];
            n >>= 4;
            if n == 0 {
                break;
            }
        }
        let len = buf.len() - i;
        let mut pad = 8usize;
        while pad > len {
            out.write(sink, b"0");
            pad -= 1;
        }
        out.write(sink, &buf[i..]);
    }
    out.write(sink, b": ");
}

fn hex_char(v: u8, upper: bool) -> u8 {
    let c = if v < 10 { b'0' + v } else { b'a' + (v - 10) };
    if upper && c >= b'a' {
        c - 32
    } else {
        c
    }
}

fn write_hex_byte(out: &mut Output, sink: &mut dyn Sink, b: u8, upper: bool) {
    out.write(sink, &[hex_char(b >> 4, upper), hex_char(b & 0xf, upper)]);
}

fn write_bits_byte(out: &mut Output, sink: &mut dyn Sink, b: u8) {
    let mut s = [0u8; 8];
    let mut k = 0usize;
    while k < 8 {
        s[k] = b'0' + ((b >> (7 - k)) & 1);
        k += 1;
    }
    out.write(sink, &s);
}

fn write_spaces(out: &mut Output, sink: &mut dyn Sink, mut n: usize) {
    let spaces = [b' '; 64];
    while n > 0 {
        let k = n.min(spaces.len());
        out.write(sink, &spaces[..k]);
        n -= k;
    }
}

fn sep_count(n: usize, g: usize) -> usize {
    if g == 0 || n == 0 {
        0
    } else {
        (n - 1) / g
    }
}

/// xxd's EBCDIC-to-ASCII table (from a proposed BTL standard, 1979-04-16),
/// covering EBCDIC codes 64..255.  Codes below 64 display as '.'.
const ETOA64: [u8; 192] = [
    0x20, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
    0xa7, 0xa8, 0xd5, 0x2e, 0x3c, 0x28, 0x2b, 0x7c,
    0x26, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
    0xb0, 0xb1, 0x21, 0x24, 0x2a, 0x29, 0x3b, 0x7e,
    0x2d, 0x2f, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xcb, 0x2c, 0x25, 0x5f, 0x3e, 0x3f,
    0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf, 0xc0, 0xc1,
    0xc2, 0x60, 0x3a, 0x23, 0x40, 0x27, 0x3d, 0x22,
    0xc3, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67,
    0x68, 0x69, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9,
    0xca, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70,
    0x71, 0x72, 0x5e, 0xcc, 0xcd, 0xce, 0xcf, 0xd0,
    0xd1, 0xe5, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78,
    0x79, 0x7a, 0xd2, 0xd3, 0xd4, 0x5b, 0xd6, 0xd7,
    0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf,
    0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0x5d, 0xe6, 0xe7,
    0x7b, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
    0x48, 0x49, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed,
    0x7d, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50,
    0x51, 0x52, 0xee, 0xef, 0xf0, 0xf1, 0xf2, 0xf3,
    0x5c, 0x9f, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
    0x38, 0x39, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff,
];

fn write_ascii(out: &mut Output, sink: &mut dyn Sink, line: &[u8], ebcdic: bool) {
    for &b in line {
        let e = if ebcdic {
            if b < 64 { b'.' } else { ETOA64[(b - 64) as usize] }
        } else {
            b
        };
        let c = if e > 31 && e < 127 { e } else { b'.' };
        out.write(sink, &[c]);
    }
}

fn render_line(
    out: &mut Output,
    sink: &mut dyn Sink,
    opts: &Opts,
    line: &[u8],
    pos: i64,
) {
    let n = line.len();
    if n == 0 {
        return;
    }
    write_offset(out, sink, pos.wrapping_add(opts.offset), opts.dec);
    match opts.mode {
        Mode::Normal => {
            let mut used = 0usize;
            let mut j = 0usize;
            while j < n {
                write_hex_byte(out, sink, line[j], opts.upper);
                used += 2;
                if j + 1 < n && opts.grp > 0 && (j + 1) % opts.grp == 0 {
                    out.write(sink, b" ");
                    used += 1;
                }
                j += 1;
            }
            let width = opts.cols * 2 + sep_count(opts.cols, opts.grp);
            write_spaces(out, sink, width.saturating_sub(used) + 2);
        }
        Mode::Bits => {
            let mut used = 0usize;
            let mut j = 0usize;
            while j < n {
                write_bits_byte(out, sink, line[j]);
                used += 8;
                if j + 1 < n && opts.grp > 0 && (j + 1) % opts.grp == 0 {
                    out.write(sink, b" ");
                    used += 1;
                }
                j += 1;
            }
            let width = opts.cols * 8 + sep_count(opts.cols, opts.grp);
            write_spaces(out, sink, width.saturating_sub(used) + 2);
        }
        Mode::Endian => {
            let g = if opts.grp == 0 { 1 } else { opts.grp };
            let gpl = (opts.cols + g - 1) / g;
            let width = gpl * (2 * g) + gpl.saturating_sub(1);
            let ngroups = (n + g - 1) / g;
            let mut used = 0usize;
            let mut gi = 0usize;
            while gi < ngroups {
                if gi > 0 {
                    out.write(sink, b" ");
                    used += 1;
                }
                let start = gi * g;
                let k = (n - start).min(g);
                if k < g {
                    write_spaces(out, sink, (g - k) * 2);
                    used += (g - k) * 2;
                }
                let mut idx = start + k;
                while idx > start {
                    idx -= 1;
                    write_hex_byte(out, sink, line[idx], opts.upper);
                    used += 2;
                }
                gi += 1;
            }
            write_spaces(out, sink, width.saturating_sub(used) + 2);
        }
        _ => {}
    }
    write_ascii(out, sink, line, opts.ebcdic);
    out.write(sink, b"\n");
}

fn build_var(name: &[u8], cap: bool, buf: &mut [u8; VAR_CAP]) -> usize {
    let mut tmp = [0u8; VAR_CAP];
    let mut l = 0usize;
    for &c in name {
        if l + 4 >= VAR_CAP {
            break;
        }
        tmp[l] = if c.is_ascii_alphanumeric() || c == b'_' { c } else { b'_' };
        l += 1;
    }
    let mut n = 0usize;
    if l > 0 && tmp[0].is_ascii_digit() {
        buf[0] = b'_';
        buf[1] = b'_';
        n = 2;
    }
    let mut k = 0usize;
    while k < l {
        let mut c = tmp[k];
        if cap && c.is_ascii_lowercase() {
            c -= 32;
        }
        if n < VAR_CAP {
            buf[n] = c;
            n += 1;
        }
        k += 1;
    }
    if n == 0 {
        buf[0] = b'_';
        n = 1;
    }
    n
}

fn write_var_name(
    out: &mut Output,
    sink: &mut dyn Sink,
    base: &[u8; VAR_CAP],
    bn: usize,
    suffix: &[u8],
) {
    out.write(sink, &base[..bn]);
    out.write(sink, suffix);
}

fn open_input(
    shell: &Shell,
    name: &[u8],
    out: &mut dyn Sink,
) -> Result<(u64, bool), i32> {
    if name == b"-" {
        return Ok((0, true));
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag_file(out, name, "No such file or directory");
        return Err(2);
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            if fs::stat_code(ap) == fs::ERR_DENIED {
                diag_file(out, name, "Permission denied");
            } else {
                diag_file(out, name, "No such file or directory");
            }
            Err(2)
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            puts(out, "xxd: Is a directory\n");
            Err(2)
        }
        Some(_) => match fs::open(ap, false) {
            Some(fd) => Ok((fd, false)),
            None => {
                diag_file(out, name, "Permission denied");
                Err(2)
            }
        },
    }
}

fn open_output(
    shell: &Shell,
    name: &[u8],
    out: &mut dyn Sink,
    trunc: bool,
) -> Result<Output, i32> {
    if name == b"-" {
        return Ok(Output::stdout());
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag_file(out, name, "No such file or directory");
        return Err(3);
    }
    let ap = to_str(&abs[..n]);
    if let Some(st) = fs::stat(ap) {
        if st.mode == fs::MODE_DIR {
            diag_file(out, name, "Is a directory");
            return Err(3);
        }
    }
    let flags = if trunc {
        fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC
    } else {
        fs::O_WRONLY | fs::O_CREAT
    };
    match fs::openat(fs::AT_FDCWD, ap, flags) {
        Ok(fd) => Ok(Output::file(fd)),
        Err(code) => {
            if code == fs::ERR_DENIED || fs::stat_code(ap) == fs::ERR_DENIED {
                diag_file(out, name, "Permission denied");
            } else if fs::stat(ap).is_some() {
                diag_file(out, name, "Permission denied");
            } else {
                diag_file(out, name, "No such file or directory");
            }
            Err(3)
        }
    }
}

fn do_seek(
    fd: u64,
    is_stdin: bool,
    seek: i64,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> Result<i64, i32> {
    if seek == 0 {
        return Ok(0);
    }
    if is_stdin {
        if seek < 0 {
            return Err(seek_error(out));
        }
        let mut left = seek as u64;
        let mut tmp = [0u8; 1024];
        while left > 0 {
            let want = (left as usize).min(tmp.len());
            let n = stdin.read(&mut tmp[..want]);
            if n == 0 {
                return Err(seek_error(out));
            }
            left -= n as u64;
        }
        return Ok(seek);
    }
    let r = if seek < 0 {
        fs::lseek(fd, seek, fs::SEEK_END)
    } else {
        fs::lseek(fd, seek, fs::SEEK_SET)
    };
    if r < 0 {
        Err(seek_error(out))
    } else {
        Ok(r)
    }
}

fn run_plain(
    inp: &mut ByteIn,
    out: &mut Output,
    sink: &mut dyn Sink,
    opts: &Opts,
    limit: Option<u64>,
    stdin: &mut Stdin,
) {
    let mut rem = limit.unwrap_or(u64::MAX);
    let mut line = [0u8; MAX_LINE];
    while rem > 0 {
        let max = (opts.cols as u64).min(rem) as usize;
        let n = inp.read_line(&mut line, max, stdin);
        if n == 0 {
            break;
        }
        let mut j = 0usize;
        while j < n {
            write_hex_byte(out, sink, line[j], opts.upper);
            j += 1;
        }
        out.write(sink, b"\n");
        rem -= n as u64;
    }
}

fn run_include(
    inp: &mut ByteIn,
    out: &mut Output,
    sink: &mut dyn Sink,
    opts: &Opts,
    limit: Option<u64>,
    stdin: &mut Stdin,
    var_name: &[u8],
    is_stdin: bool,
) {
    let mut base = [0u8; VAR_CAP];
    let mut lenvar = [0u8; VAR_CAP];
    let mut ln = 0usize;
    if !is_stdin {
        let bn = build_var(var_name, opts.cap_var, &mut base);
        lenvar[..bn].copy_from_slice(&base[..bn]);
        ln = bn;
        let suffix: &[u8] = if opts.cap_var { b"_LEN" } else { b"_len" };
        let mut si = 0usize;
        while si < suffix.len() && ln < VAR_CAP {
            lenvar[ln] = suffix[si];
            ln += 1;
            si += 1;
        }
        out.write(sink, b"unsigned char ");
        out.write(sink, &base[..bn]);
        out.write(sink, b"[] = {\n");
    }
    let mut rem = limit.unwrap_or(u64::MAX);
    let mut line = [0u8; MAX_LINE];
    let mut count: u64 = 0;
    while rem > 0 {
        let max = (opts.cols as u64).min(rem) as usize;
        let n = inp.read_line(&mut line, max, stdin);
        if n == 0 {
            break;
        }
        let mut j = 0usize;
        while j < n {
            if count == 0 {
                out.write(sink, b"  ");
            } else if count % (opts.cols as u64) == 0 {
                out.write(sink, b",\n  ");
            } else {
                out.write(sink, b", ");
            }
            out.write(sink, if opts.upper { b"0X" } else { b"0x" });
            write_hex_byte(out, sink, line[j], opts.upper);
            count += 1;
            j += 1;
        }
        rem -= n as u64;
    }
    if count > 0 {
        out.write(sink, b"\n");
    }
    if !is_stdin {
        out.write(sink, b"};\nunsigned int ");
        out.write(sink, &lenvar[..ln]);
        out.write(sink, b" = ");
        write_u64_dec(out, sink, count);
        out.write(sink, b";\n");
    }
}

fn run_hex(
    inp: &mut ByteIn,
    out: &mut Output,
    sink: &mut dyn Sink,
    opts: &Opts,
    base: i64,
    limit: Option<u64>,
    stdin: &mut Stdin,
) {
    let mut rem = limit.unwrap_or(u64::MAX);
    let mut pos = base;
    let mut buf = [0u8; MAX_LINE];
    let auto = opts.autoskip;
    let mut run = 0usize;
    let mut l1 = [0u8; MAX_LINE];
    let mut l2 = [0u8; MAX_LINE];
    let mut l3 = [0u8; MAX_LINE];
    let mut p1 = 0i64;
    let mut p2 = 0i64;
    let mut p3 = 0i64;
    let mut skipping = false;
    let mut last_zero = [0u8; MAX_LINE];
    let mut last_n = 0usize;
    let mut last_pos = 0i64;

    while rem > 0 {
        let max = (opts.cols as u64).min(rem) as usize;
        let n = inp.read_line(&mut buf, max, stdin);
        if n == 0 {
            break;
        }
        let line_pos = pos;
        pos = pos.wrapping_add(n as i64);
        rem -= n as u64;
        if !auto {
            render_line(out, sink, opts, &buf[..n], line_pos);
            continue;
        }
        let full_zero = n == opts.cols && buf[..n].iter().all(|&b| b == 0);
        if skipping {
            if full_zero {
                last_zero[..n].copy_from_slice(&buf[..n]);
                last_n = n;
                last_pos = line_pos;
            } else {
                render_line(out, sink, opts, &buf[..n], line_pos);
                skipping = false;
                last_n = 0;
            }
            continue;
        }
        if full_zero {
            if run == 3 {
                render_line(out, sink, opts, &l1[..opts.cols], p1);
                out.write(sink, b"*\n");
                run = 0;
                skipping = true;
                last_zero[..n].copy_from_slice(&buf[..n]);
                last_n = n;
                last_pos = line_pos;
            } else if run == 0 {
                l1[..n].copy_from_slice(&buf[..n]);
                p1 = line_pos;
                run = 1;
            } else if run == 1 {
                l2[..n].copy_from_slice(&buf[..n]);
                p2 = line_pos;
                run = 2;
            } else {
                l3[..n].copy_from_slice(&buf[..n]);
                p3 = line_pos;
                run = 3;
            }
            continue;
        }
        if run == 3 {
            render_line(out, sink, opts, &l1[..opts.cols], p1);
            out.write(sink, b"*\n");
            render_line(out, sink, opts, &buf[..n], line_pos);
            run = 0;
        } else {
            if run >= 1 {
                render_line(out, sink, opts, &l1[..opts.cols], p1);
            }
            if run >= 2 {
                render_line(out, sink, opts, &l2[..opts.cols], p2);
            }
            render_line(out, sink, opts, &buf[..n], line_pos);
            run = 0;
        }
    }
    if auto {
        if skipping {
            if last_n > 0 {
                render_line(out, sink, opts, &last_zero[..last_n], last_pos);
            }
        } else if run == 3 {
            render_line(out, sink, opts, &l1[..opts.cols], p1);
            render_line(out, sink, opts, &l2[..opts.cols], p2);
            render_line(out, sink, opts, &l3[..opts.cols], p3);
        } else {
            if run >= 1 {
                render_line(out, sink, opts, &l1[..opts.cols], p1);
            }
            if run >= 2 {
                render_line(out, sink, opts, &l2[..opts.cols], p2);
            }
        }
    }
}

/// xxd's `huntype()`: turn a hex dump back into bytes.  Normal dumps carry an
/// address column, `-p` plain dumps are a bare hex stream, garbage is skipped
/// line by line, and the output may seek forward (or patch backwards when it
/// is a regular file) following the offsets found in the dump.
fn run_reverse(
    inp: &mut ByteIn,
    out: &mut Output,
    sink: &mut dyn Sink,
    stdin: &mut Stdin,
    cols: usize,
    plain: bool,
    base_off: i64,
) -> i32 {
    let mut ign_garb = true;
    let mut n1: i32 = -1;
    let mut n2: i32 = 0;
    let mut n3: i32;
    let mut p: i64 = cols as i64;
    let mut have_off: i64 = 0;
    let mut want_off: i64 = 0;
    loop {
        let mut c = inp.next_byte(stdin);
        if c == -1 {
            break;
        }
        let ch = c as u8;
        if ch == b'\r' {
            continue;
        }
        if plain && (ch == b' ' || ch == b'\n' || ch == b'\t') {
            continue;
        }
        n3 = n2;
        n2 = n1;
        n1 = hex_val(ch);
        if n1 == -1 && ign_garb {
            continue;
        }
        ign_garb = false;
        if !plain && p >= cols as i64 {
            if n1 < 0 {
                p = 0;
                continue;
            }
            want_off = (want_off.wrapping_shl(4)) | (n1 as i64);
            continue;
        }
        let target = base_off.wrapping_add(want_off);
        if target != have_off {
            let mut moved = false;
            if let Some(fd) = out.fd {
                let r = fs::lseek(fd, target, fs::SEEK_SET);
                if r >= 0 {
                    have_off = target;
                    moved = true;
                }
            }
            if !moved {
                if target < have_off {
                    puts(sink, "xxd: Sorry, cannot seek backwards.\n");
                    return 5;
                }
                let zeros = [0u8; 256];
                let mut z = have_off;
                while z < target {
                    let k = ((target - z) as usize).min(zeros.len());
                    out.write(sink, &zeros[..k]);
                    if out.failed {
                        return 3;
                    }
                    z += k as i64;
                }
                have_off = target;
            }
        }
        if n2 >= 0 && n1 >= 0 {
            out.write(sink, &[((n2 << 4) | n1) as u8]);
            if out.failed {
                return 3;
            }
            have_off = have_off.wrapping_add(1);
            want_off = want_off.wrapping_add(1);
            n1 = -1;
            if !plain {
                p += 1;
                if p >= cols as i64 {
                    while c != b'\n' as i32 && c != -1 {
                        c = inp.next_byte(stdin);
                    }
                }
            }
        } else if n1 < 0 && n2 < 0 && n3 < 0 {
            while c != b'\n' as i32 && c != -1 {
                c = inp.next_byte(stdin);
            }
        }
        if c == b'\n' as i32 {
            if !plain {
                want_off = 0;
            }
            p = cols as i64;
            ign_garb = true;
        }
    }
    if out.failed {
        3
    } else {
        0
    }
}

fn default_cols(mode: Mode) -> usize {
    match mode {
        Mode::Normal => 16,
        Mode::Bits => 6,
        Mode::Endian => 16,
        Mode::Include => 12,
        Mode::Plain => 30,
    }
}

fn default_grp(mode: Mode) -> usize {
    match mode {
        Mode::Normal => 2,
        Mode::Bits => 1,
        Mode::Endian => 4,
        _ => 0,
    }
}

pub(super) fn cmd_xxd(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut opts = Opts {
        mode: Mode::Normal,
        cols: 0,
        cols_set: false,
        grp: 0,
        grp_set: false,
        autoskip: false,
        dec: false,
        upper: false,
        cap_var: false,
        offset: 0,
        seek: 0,
        limit: None,
        ebcdic: false,
        revert: false,
        infile: 0,
        outfile: 0,
        has_in: false,
        has_out: false,
    };
    let mut i = 1usize;
    let mut first_op = 0usize;
    let mut stop = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if a == b"--" {
            i += 1;
            first_op = i;
            stop = true;
            break;
        }
        if a.len() < 2 || a[0] != b'-' {
            first_op = i;
            stop = true;
            break;
        }
        let ch = a[1];
        let mut val: &[u8] = b"";
        match ch {
            b'a' | b'b' | b'C' | b'd' | b'e' | b'h' | b'i' | b'p' | b'u' | b'v' | b'E' | b'r' => {
                // Flags take no argument; xxd ignores any trailing characters.
            }
            b'c' | b'g' | b'l' | b'o' | b's' => {
                if a.len() > 2 {
                    val = &a[2..];
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    return usage(out);
                }
            }
            _ => return usage(out),
        }
        match ch {
            b'a' => opts.autoskip = !opts.autoskip,
            b'b' => opts.mode = Mode::Bits,
            b'C' => opts.cap_var = true,
            b'c' => {
                let v = parse_num(val);
                if v < 0 || v > 256 {
                    puts(out, "xxd: invalid number of columns (max. 256).\n");
                    return 1;
                }
                if v > 0 {
                    opts.cols = v as usize;
                    opts.cols_set = true;
                }
            }
            b'd' => opts.dec = true,
            b'e' => opts.mode = Mode::Endian,
            b'E' => opts.ebcdic = true,
            b'g' => {
                let v = parse_num(val);
                if v < 0 {
                    opts.grp_set = false;
                } else {
                    opts.grp = v as usize;
                    opts.grp_set = true;
                }
            }
            b'h' => return usage(out),
            b'i' => opts.mode = Mode::Include,
            b'l' => {
                let v = parse_num(val);
                if v < 0 {
                    opts.limit = None;
                } else {
                    opts.limit = Some(v as u64);
                }
            }
            b'o' => opts.offset = parse_num(val),
            b'p' => opts.mode = Mode::Plain,
            b'r' => opts.revert = true,
            b's' => opts.seek = parse_num(val),
            b'u' => opts.upper = true,
            b'v' => {
                puts(out, VERSION);
                return 0;
            }
            _ => return usage(out),
        }
        i += 1;
    }
    if !stop {
        first_op = i;
    }
    let nops = cmd.argc.saturating_sub(first_op);
    if nops > 2 {
        return usage(out);
    }
    if nops >= 1 {
        opts.infile = first_op;
        opts.has_in = true;
    }
    if nops >= 2 {
        opts.outfile = first_op + 1;
        opts.has_out = true;
    }
    if opts.mode == Mode::Endian
        && opts.grp_set
        && opts.grp > 0
        && (opts.grp & (opts.grp - 1)) != 0
    {
        puts(out, "xxd: number of octets per group must be a power of 2 with -e.\n");
        return 1;
    }
    let cols = if opts.cols_set { opts.cols } else { default_cols(opts.mode) };
    opts.cols = cols;
    let g = if opts.grp_set { opts.grp } else { default_grp(opts.mode) };
    opts.grp = if opts.mode == Mode::Endian {
        let base = if g == 0 { cols } else { g };
        base.min(cols)
    } else {
        g
    };

    let in_name: &[u8] = if opts.has_in { cmd.argv[opts.infile] } else { b"-" };
    let out_name: &[u8] = if opts.has_out { cmd.argv[opts.outfile] } else { b"-" };

    let (in_fd, in_stdin) = match open_input(shell, in_name, out) {
        Ok(v) => v,
        Err(rc) => return rc,
    };
    let mut output = match open_output(shell, out_name, out, !opts.revert) {
        Ok(o) => o,
        Err(rc) => {
            if !in_stdin {
                fs::close(in_fd);
            }
            return rc;
        }
    };
    if opts.revert {
        if opts.mode != Mode::Normal && opts.mode != Mode::Plain {
            output.close();
            if !in_stdin {
                fs::close(in_fd);
            }
            puts(out, "xxd: Sorry, cannot revert this type of hexdump\n");
            return 255;
        }
        let mut inp = if in_stdin { ByteIn::stdin() } else { ByteIn::file(in_fd) };
        let rc = run_reverse(
            &mut inp,
            &mut output,
            out,
            stdin,
            cols,
            opts.mode == Mode::Plain,
            opts.seek,
        );
        let failed = output.failed;
        output.close();
        if !in_stdin {
            fs::close(in_fd);
        }
        if inp.err {
            puts(out, "xxd: Input/output error\n");
            return 2;
        }
        if failed {
            return 3;
        }
        return rc;
    }
    let base = match do_seek(in_fd, in_stdin, opts.seek, stdin, out) {
        Ok(b) => b,
        Err(rc) => {
            if !in_stdin {
                fs::close(in_fd);
            }
            output.close();
            return rc;
        }
    };
    let mut inp = if in_stdin { ByteIn::stdin() } else { ByteIn::file(in_fd) };
    match opts.mode {
        Mode::Plain => run_plain(&mut inp, &mut output, out, &opts, opts.limit, stdin),
        Mode::Include => run_include(
            &mut inp,
            &mut output,
            out,
            &opts,
            opts.limit,
            stdin,
            in_name,
            in_stdin,
        ),
        _ => run_hex(&mut inp, &mut output, out, &opts, base, opts.limit, stdin),
    }
    let failed = output.failed;
    output.close();
    if !in_stdin {
        fs::close(in_fd);
    }
    if inp.err {
        puts(out, "xxd: Input/output error\n");
        return 2;
    }
    if failed {
        return 3;
    }
    0
}