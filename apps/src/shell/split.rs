//! `split`: split a file into fixed-size pieces.
//!
//! Implements `-l/--lines`, `-b/--bytes`, `-C/--line-bytes`, `-a/--suffix-length`,
//! `-d`/`--numeric-suffixes[=FROM]`, `-x`/`--hex-suffixes[=FROM]`,
//! `--additional-suffix`, `-t/--separator` (single byte or `\0`),
//! `--verbose`, `-u`/`-e` compatibility flags, legacy `-NUM` line counts,
//! and `--help/--version`.

use super::cut::{put_filename, put_filename_always, quote_to};
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{
    SVC_EACCES, SVC_EINVAL, SVC_EIO, SVC_EISDIR, SVC_ENAMETOOLONG, SVC_ENOENT, SVC_ENOSPC,
    SVC_ENOTDIR, SVC_EOVERFLOW, SVC_EROFS,
};
use core::sync::atomic::{AtomicU32, Ordering};

static FILTER_SCRATCH_SEQ: AtomicU32 = AtomicU32::new(1);

const SPLIT_HELP: &str = r#"Usage: split [OPTION]... [FILE [PREFIX]]
Output pieces of FILE to PREFIXaa, PREFIXab, ...;
default size is 1000 lines, and default PREFIX is 'x'.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -a, --suffix-length=N   generate suffixes of length N (default 2)
      --additional-suffix=SUFFIX  append an additional SUFFIX to file names
  -b, --bytes=SIZE        put SIZE bytes per output file
  -C, --line-bytes=SIZE   put at most SIZE bytes of records per output file
  -d                      use numeric suffixes starting at 0, not alphabetic
      --numeric-suffixes[=FROM]  same as -d, but allow setting the start value
  -x                      use hex suffixes starting at 0, not alphabetic
      --hex-suffixes[=FROM]  same as -x, but allow setting the start value
  -e, --elide-empty-files  do not generate empty output files with '-n'
      --filter=COMMAND    write to shell COMMAND; file name is $FILE
  -l, --lines=NUMBER      put NUMBER lines/records per output file
  -n, --number=CHUNKS     generate CHUNKS output files; see explanation below
  -t, --separator=SEP     use SEP instead of newline as the record separator;
                            '\0' (zero) specifies the NUL character
  -u, --unbuffered        immediately copy input to output with '-n r/...'
      --verbose           print a diagnostic just before each
                            output file is opened
      --help     display this help and exit
      --version  output version information and exit

The SIZE argument is an integer and optional unit (example: 10K is 10*1024).
Units are K,M,G,T,P,E,Z,Y (powers of 1024) or KB,MB,... (powers of 1000).
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

CHUNKS may be:
  N       split into N files based on size of input
  K/N     output Kth of N to stdout
  l/N     split into N files without splitting lines/records
  l/K/N   output Kth of N to stdout without splitting lines/records
  r/N     like 'l' but use round robin distribution
  r/K/N   likewise but only output Kth of N to stdout

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/split>
or available locally via: info '(coreutils) split invocation'
"#;

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }
fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }

fn put_i32(out: &mut dyn Sink, v: i32) {
    if v == 0 { out.write(b"0"); return; }
    let neg = v < 0;
    let mut u = if neg { (v as i64).unsigned_abs() } else { v as u64 };
    let mut buf = [0u8; 24];
    let mut n = 0usize;
    while u > 0 {
        buf[n] = b'0' + (u % 10) as u8;
        n += 1;
        u /= 10;
    }
    if neg { out.write(b"-"); }
    while n > 0 {
        n -= 1;
        out.write(&buf[n..n + 1]);
    }
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'split --help' for more information.\n");
}

#[derive(Clone, Copy, PartialEq)]
enum NumStat { Ok(u64), Overflow, Invalid }

fn c_isspace(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r')
}

/// Parse an unsigned integer the way GNU xstrtoumax does for split's
/// count/suffix options: leading C whitespace, an optional '+', then at
/// least one digit and no trailing bytes.
fn parse_uint_ws(s: &[u8]) -> NumStat {
    let mut i = 0usize;
    while i < s.len() && c_isspace(s[i]) { i += 1; }
    if i < s.len() && s[i] == b'+' { i += 1; }
    if i >= s.len() { return NumStat::Invalid; }
    let mut v = 0u64;
    let mut overflow = false;
    while i < s.len() {
        let b = s[i];
        if b < b'0' || b > b'9' { return NumStat::Invalid; }
        if !overflow {
            match v.checked_mul(10).and_then(|x| x.checked_add((b - b'0') as u64)) {
                Some(nv) => v = nv,
                None => overflow = true,
            }
        }
        i += 1;
    }
    if overflow { NumStat::Overflow } else { NumStat::Ok(v) }
}

fn number_spec_bad(out: &mut dyn Sink, what: &str, val: &[u8], overflow: bool, range: bool) {
    puts(out, "split: "); puts(out, what); puts(out, ": ");
    quote_to(out, val);
    if overflow { puts(out, ": Value too large for defined data type"); }
    else if range { puts(out, ": Numerical result out of range"); }
    puts(out, "\n");
}

fn bad_num(out: &mut dyn Sink, what: &str, val: &[u8], overflow: bool) {
    number_spec_bad(out, what, val, overflow, false);
}

fn parse_number_spec<'a>(val: &'a [u8], out: &mut dyn Sink) -> Option<NumberSpec<'a>> {
    let mut lead = 0usize;
    while lead < val.len() && c_isspace(val[lead]) { lead += 1; }
    let trimmed = &val[lead..];
    let (kind, rest): (NKind, &[u8]) =
        if trimmed.len() >= 2 && trimmed[0] == b'l' && trimmed[1] == b'/' { (NKind::Lines, &trimmed[2..]) }
        else if trimmed.len() >= 2 && trimmed[0] == b'r' && trimmed[1] == b'/' { (NKind::RoundRobin, &trimmed[2..]) }
        else { (NKind::Bytes, trimmed) };
    let mut slash: Option<usize> = None;
    let mut q = 0usize;
    while q < rest.len() { if rest[q] == b'/' { slash = Some(q); break; } q += 1; }
    let (kbytes, nbytes): (&[u8], &[u8]) = match slash {
        Some(q) => (&rest[..q], &rest[q + 1..]),
        None => (b"", rest),
    };
    let n = match parse_uint_ws(nbytes) {
        NumStat::Ok(0) => { number_spec_bad(out, "invalid number of chunks", nbytes, false, true); return None; }
        NumStat::Ok(v) => v,
        NumStat::Overflow => { number_spec_bad(out, "invalid number of chunks", nbytes, true, false); return None; }
        NumStat::Invalid => { number_spec_bad(out, "invalid number of chunks", nbytes, false, false); return None; }
    };
    let kth = if slash.is_some() && !kbytes.is_empty() {
        let k = match parse_uint_ws(kbytes) {
            NumStat::Ok(v) => v,
            NumStat::Overflow => { number_spec_bad(out, "invalid chunk number", kbytes, true, false); return None; }
            NumStat::Invalid => { number_spec_bad(out, "invalid chunk number", kbytes, false, false); return None; }
        };
        if k == 0 || k > n {
            number_spec_bad(out, "invalid chunk number", kbytes, false, true);
            return None;
        }
        Some(k)
    } else {
        None
    };
    Some(NumberSpec { kind, chunks: n, kth, raw_n: nbytes })
}

/// Parse a byte size with GNU split's suffix rules and an upper bound.
/// Zero is returned as Ok(0) (even with a huge but syntactically valid
/// suffix) so callers can emit the dedicated "out of range" diagnostic.
fn parse_size_ws(s: &[u8], max: u64) -> NumStat {
    let mut i = 0usize;
    while i < s.len() && c_isspace(s[i]) { i += 1; }
    if i < s.len() && s[i] == b'+' { i += 1; }
    let dstart = i;
    let mut digit_overflow = false;
    let mut v: u128 = 0;
    while i < s.len() && s[i] >= b'0' && s[i] <= b'9' {
        if !digit_overflow {
            v = v * 10 + (s[i] - b'0') as u128;
            if v > u64::MAX as u128 { digit_overflow = true; }
        }
        i += 1;
    }
    if i == dstart { return NumStat::Invalid; }
    let rest = &s[i..];
    let (base, power): (u128, u32) = if rest.is_empty() {
        (1, 0)
    } else {
        let p = match rest[0] {
            b'K' | b'k' => 1u32, b'M' | b'm' => 2, b'G' | b'g' => 3,
            b'T' | b't' => 4, b'P' | b'p' => 5, b'E' | b'e' => 6,
            b'Z' | b'z' => 7, b'Y' | b'y' => 8,
            _ => return NumStat::Invalid,
        };
        if rest.len() == 1 { (1024u128, p) }
        else if rest.len() == 2 && rest[1] == b'B' { (1000u128, p) }
        else if rest.len() == 3 && rest[1] == b'i' && rest[2] == b'B' { (1024u128, p) }
        else { return NumStat::Invalid; }
    };
    if digit_overflow { return NumStat::Overflow; }
    if v == 0 { return NumStat::Ok(0); }
    let mut mult: u128 = 1;
    let mut p = power;
    while p > 0 { mult *= base; p -= 1; }
    match v.checked_mul(mult) {
        Some(product) if product <= max as u128 => NumStat::Ok(product as u64),
        _ => NumStat::Overflow,
    }
}

fn parse_u64(s: &[u8]) -> Option<u64> {
    match parse_uint_ws(s) { NumStat::Ok(v) => Some(v), _ => None }
}

fn parse_hex_u64(s: &[u8]) -> Option<u64> {
    if s.is_empty() { return None; }
    let mut v = 0u64;
    for &b in s {
        let d = match b {
            b'0'..=b'9' => b - b'0',
            b'a'..=b'f' => b - b'a' + 10,
            _ => return None,
        };
        v = v.checked_mul(16)?;
        v = v.checked_add(d as u64)?;
    }
    Some(v)
}

fn type_is_hex(name: &[u8]) -> bool { name == b"hex-suffixes" }

/// Strict numeric suffix start value: decimal digits only, or lowercase
/// hexadecimal digits only. Overflow is saturated to u64::MAX, matching
/// GNU's strtoumax (which ignores ERANGE here) so the later suffix-width
/// check reports "start value is too large".
fn parse_suffix_start(val: &[u8], hex: bool) -> Option<(u64, usize)> {
    if val.is_empty() { return Some((0, 0)); }
    let base: u128 = if hex { 16 } else { 10 };
    let mut v: u128 = 0;
    let mut sig = 0usize;
    let mut overflow = false;
    for &b in val {
        let d = if hex {
            match b {
                b'0'..=b'9' => b - b'0',
                b'a'..=b'f' => b - b'a' + 10,
                _ => return None,
            }
        } else {
            if b < b'0' || b > b'9' { return None; }
            b - b'0'
        };
        if sig == 0 && d == 0 { continue; }
        sig += 1;
        if !overflow {
            v = v * base + d as u128;
            if v > u64::MAX as u128 { overflow = true; }
        }
    }
    if overflow { Some((u64::MAX, sig)) } else { Some((v as u64, 0)) }
}

#[derive(Clone, Copy, PartialEq)]
enum NKind { Bytes, Lines, RoundRobin }

#[derive(Clone, Copy, PartialEq)]
struct NumberSpec<'a> { kind: NKind, chunks: u64, kth: Option<u64>, raw_n: &'a [u8] }

#[derive(Clone, Copy, PartialEq)]
enum Mode<'a> { Lines(u64), Bytes(u64), LineBytes(u64), Number(NumberSpec<'a>) }

fn set_mode<'a>(m: Mode<'a>, mode: &mut Option<Mode<'a>>, out: &mut dyn Sink) -> bool {
    if mode.is_some() {
        puts(out, "split: cannot split in more than one way\n");
        try_help(out);
        false
    } else {
        *mode = Some(m);
        true
    }
}

// ---- Path classification matching GNU coreutils open/stat semantics ----
const PATH_TARGET_CREATE: u8 = 0;
const PATH_TARGET_NO_CREATE: u8 = 1;

fn errno_text(code: i64) -> &'static str {
    match code {
        SVC_ENOENT => "No such file or directory",
        SVC_EISDIR => "Is a directory",
        SVC_ENOTDIR => "Not a directory",
        SVC_EACCES => "Permission denied",
        SVC_ENAMETOOLONG => "File name too long",
        SVC_ENOSPC => "No space left on device",
        SVC_EROFS => "Read-only file system",
        SVC_EOVERFLOW => "Value too large for defined data type",
        SVC_EIO => "Input/output error",
        SVC_EINVAL => "Invalid argument",
        _ => "Invalid argument",
    }
}

fn abs_raw_path(shell: &Shell, input: &[u8], out: &mut [u8; PATH_MAX]) -> Result<usize, i64> {
    if input.is_empty() { return Err(SVC_ENOENT); }
    if input[0] == b'/' {
        if input.len() >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
        out[..input.len()].copy_from_slice(input);
        return Ok(input.len());
    }
    let cwd = &shell.cwd[..shell.cwd_len];
    if cwd.is_empty() || cwd.len() >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
    let mut n = cwd.len();
    out[..n].copy_from_slice(cwd);
    if out[n - 1] != b'/' {
        if n + 1 >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
        out[n] = b'/';
        n += 1;
    }
    if n + input.len() >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
    out[n..n + input.len()].copy_from_slice(input);
    n += input.len();
    Ok(n)
}

fn append_component(cur: &mut [u8; PATH_MAX], cur_len: &mut usize, comp: &[u8]) -> bool {
    let mut n = *cur_len;
    if n > 1 {
        if cur[n - 1] != b'/' {
            if n + 1 >= PATH_MAX { return false; }
            cur[n] = b'/';
            n += 1;
        }
    }
    if n + comp.len() >= PATH_MAX { return false; }
    cur[n..n + comp.len()].copy_from_slice(comp);
    *cur_len = n + comp.len();
    true
}

fn lexical_path_error(path: &[u8], mode: u8) -> i64 {
    let trailing = path.last() == Some(&b'/');
    let mut starts = [0usize; 128];
    let mut lens = [0usize; 128];
    let mut ncomp = 0usize;
    let mut i = 0usize;
    while i < path.len() {
        while i < path.len() && path[i] == b'/' { i += 1; }
        if i >= path.len() { break; }
        let st = i;
        while i < path.len() && path[i] != b'/' { i += 1; }
        if ncomp >= starts.len() { return SVC_ENAMETOOLONG; }
        starts[ncomp] = st;
        lens[ncomp] = i - st;
        ncomp += 1;
    }
    if ncomp == 0 { return 0; }
    let mut cur = [0u8; PATH_MAX];
    cur[0] = b'/';
    let mut cur_len = 1usize;
    let mut idx = 0usize;
    while idx < ncomp {
        let comp = &path[starts[idx]..starts[idx] + lens[idx]];
        let is_last = idx + 1 == ncomp;
        if comp == b"." {
            if is_last { return 0; }
            idx += 1;
            continue;
        }
        if comp == b".." {
            if is_last { return 0; }
            if cur_len > 1 {
                let mut j = cur_len;
                while j > 0 && cur[j - 1] != b'/' { j -= 1; }
                if j > 1 { cur_len = j - 1; } else { cur_len = 1; cur[0] = b'/'; }
            }
            idx += 1;
            continue;
        }
        let mut cand = cur;
        let mut cand_len = cur_len;
        if !append_component(&mut cand, &mut cand_len, comp) {
            return SVC_ENAMETOOLONG;
        }
        let ap = to_str(&cand[..cand_len]);
        let st = fs::stat(ap);
        if !is_last {
            match st {
                None => return SVC_ENOENT,
                Some(s) if s.mode != fs::MODE_DIR => return SVC_ENOTDIR,
                Some(_) => {
                    cur = cand;
                    cur_len = cand_len;
                }
            }
            idx += 1;
            continue;
        }
        match st {
            Some(s) if s.mode == fs::MODE_DIR => return 0,
            Some(_) => {
                if trailing {
                    return if mode == PATH_TARGET_CREATE { SVC_EISDIR } else { SVC_ENOTDIR };
                }
                return 0;
            }
            None => {
                if trailing {
                    return if mode == PATH_TARGET_CREATE { SVC_EISDIR } else { SVC_ENOENT };
                }
                return 0;
            }
        }
    }
    0
}

fn cannot_open_read(out: &mut dyn Sink, name: &[u8], reason: &str) {
    puts(out, "split: cannot open ");
    put_filename_always(out, name);
    puts(out, " for reading: ");
    puts(out, reason);
    puts(out, "\n");
}

fn output_open_err(out: &mut dyn Sink, name: &[u8], reason: &str) {
    puts(out, "split: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, reason);
    puts(out, "\n");
}

#[derive(Clone, Copy, PartialEq)]
enum SufKind { Alpha, Numeric, Hex }

struct BufSink { buf: [u8; 2048], len: usize }
impl BufSink {
    fn new() -> Self { BufSink { buf: [0u8; 2048], len: 0 } }
    fn bytes(&self) -> &[u8] { &self.buf[..self.len] }
}
impl Sink for BufSink {
    fn write(&mut self, data: &[u8]) {
        let n = core::cmp::min(data.len(), self.buf.len() - self.len);
        self.buf[self.len..self.len + n].copy_from_slice(&data[..n]);
        self.len += n;
    }
}

struct OutSet<'a> {
    prefix: &'a [u8],
    additional: &'a [u8],
    width: usize,
    kind: SufKind,
    index: u64,
    fd: Option<u64>,
    verbose: bool,
    rdwr: bool,
    filter: Option<&'a [u8]>,
    name_buf: [u8; PATH_MAX],
    name_len: usize,
    scratch_buf: [u8; 32],
    scratch_len: usize,
    verbose_log: Option<u64>,
    verbose_path: [u8; 32],
    verbose_plen: usize,
    fail_rc: i32,
}

impl<'a> OutSet<'a> {
    fn alloc_scratch(&mut self) {
        let seq = FILTER_SCRATCH_SEQ.fetch_add(1, Ordering::Relaxed) as u64;
        let mut d = [0u8; 10];
        let mut dn = 0usize;
        let mut v = seq;
        while v > 0 { d[dn] = b'0' + (v % 10) as u8; dn += 1; v /= 10; }
        let mut n = 0usize;
        self.scratch_buf[..5].copy_from_slice(b"/.spf");
        n += 5;
        while dn > 0 {
            dn -= 1;
            self.scratch_buf[n] = d[dn];
            n += 1;
        }
        self.scratch_len = n;
    }

    fn append_verbose(&mut self, out: &mut dyn Sink, name: &[u8]) {
        if !self.verbose { return; }
        if self.verbose_log.is_none() {
            let seq = FILTER_SCRATCH_SEQ.fetch_add(1, Ordering::Relaxed) as u64;
            let mut d = [0u8; 10];
            let mut dn = 0usize;
            let mut v = seq;
            while v > 0 { d[dn] = b'0' + (v % 10) as u8; dn += 1; v /= 10; }
            let mut n = 0usize;
            self.verbose_path[..5].copy_from_slice(b"/.spv");
            n += 5;
            while dn > 0 {
                dn -= 1;
                self.verbose_path[n] = d[dn];
                n += 1;
            }
            self.verbose_plen = n;
            let mut sp = [0u8; 32];
            sp[..n].copy_from_slice(&self.verbose_path[..n]);
            let path = to_str(&sp[..n]);
            if let Ok(fd) = fs::openat(fs::AT_FDCWD, path, fs::O_CREAT | fs::O_TRUNC | fs::O_RDWR) {
                self.verbose_log = Some(fd);
            }
        }
        if let Some(fd) = self.verbose_log {
            fs::write_all(fd, b"executing with FILE=");
            let mut qs = BufSink::new();
            put_filename(&mut qs, name);
            fs::write_all(fd, qs.bytes());
            fs::write_all(fd, b"\n");
        } else {
            puts(out, "executing with FILE=");
            put_filename(out, name);
            puts(out, "\n");
        }
    }

    fn flush_verbose_log(&mut self, out: &mut dyn Sink) {
        let Some(fd) = self.verbose_log.take() else { return; };
        let _ = fs::lseek(fd, 0, fs::SEEK_SET);
        let mut buf = [0u8; 256];
        loop {
            let n = fs::read(fd, &mut buf);
            if n <= 0 { break; }
            out.write(&buf[..n as usize]);
        }
        fs::close(fd);
        let plen = self.verbose_plen;
        let mut sp = [0u8; 32];
        sp[..plen].copy_from_slice(&self.verbose_path[..plen]);
        let _ = fs::unlink(to_str(&sp[..plen]));
    }

    fn run_one_filter(
        &mut self,
        shell: &mut Shell,
        out: &mut dyn Sink,
        cmd: &[u8],
        name: &[u8],
        spath: &[u8],
    ) -> bool {
        let path = to_str(spath);
        let rfd = match fs::open(path, false) {
            Some(f) => f,
            None => {
                puts(out, "split: cannot open temporary file for filter\n");
                if self.fail_rc == 0 { self.fail_rc = 1; }
                return false;
            }
        };
        let mut st = Stdin::from_fd(rfd);
        let rc = shell.run_filter_command(cmd, name, out, &mut st);
        fs::close(rfd);
        let _ = fs::unlink(path);
        self.append_verbose(out, name);
        if rc != 0 {
            if self.fail_rc == 0 { self.fail_rc = rc; }
            puts(out, "split: with FILE=");
            put_filename(out, name);
            puts(out, ", exit ");
            put_i32(out, rc);
            puts(out, " from command: ");
            putb(out, cmd);
            puts(out, "\n");
            return false;
        }
        true
    }

    fn close(&mut self, shell: &mut Shell, out: &mut dyn Sink) -> bool {
        let Some(fd) = self.fd.take() else { return true; };
        fs::close(fd);
        let Some(cmd) = self.filter else { return true; };
        let nlen = self.name_len;
        let slen = self.scratch_len;
        let mut name = [0u8; PATH_MAX];
        name[..nlen].copy_from_slice(&self.name_buf[..nlen]);
        let mut sp = [0u8; 32];
        sp[..slen].copy_from_slice(&self.scratch_buf[..slen]);
        self.run_one_filter(shell, out, cmd, &name[..nlen], &sp[..slen])
    }

    fn suffix_base(&self) -> u64 {
        match self.kind {
            SufKind::Alpha => 26,
            SufKind::Numeric => 10,
            SufKind::Hex => 16,
        }
    }

    /// Whether `value` fits in `width` digits in this suffix system.
    fn suffix_fits(&self, value: u64) -> bool {
        let base = self.suffix_base();
        let mut v = value;
        let mut digits = 1u64;
        while v >= base { v /= base; digits += 1; }
        digits <= self.width as u64
    }

    /// Render `value` into exactly `width` suffix bytes.
    fn fill_suffix(&self, dst: &mut [u8], value: u64) {
        let base = self.suffix_base();
        let mut v = value;
        let mut i = self.width;
        while i > 0 {
            i -= 1;
            let d = (v % base) as u8;
            dst[i] = match self.kind {
                SufKind::Alpha => b'a' + d,
                SufKind::Numeric => b'0' + d,
                SufKind::Hex => if d < 10 { b'0' + d } else { b'a' + (d - 10) },
            };
            v /= base;
        }
    }

    fn too_long_announce(&self, out: &mut dyn Sink, index: u64, announce: bool) {
        let total = self.prefix.len()
            .checked_add(self.width)
            .and_then(|x| x.checked_add(self.additional.len()));
        let mut tmp = [0u8; 512];
        let built = match total {
            Some(t) if t < tmp.len() => {
                tmp[..self.prefix.len()].copy_from_slice(self.prefix);
                self.fill_suffix(&mut tmp[self.prefix.len()..self.prefix.len() + self.width], index);
                let off = self.prefix.len() + self.width;
                tmp[off..off + self.additional.len()].copy_from_slice(self.additional);
                Some(t)
            }
            _ => None,
        };
        if announce && self.verbose {
            puts(out, "creating file ");
            if let Some(t) = built {
                put_filename_always(out, &tmp[..t]);
                puts(out, "\n");
            } else {
                puts(out, "'");
                putb(out, self.prefix);
                puts(out, "...'\n");
            }
        }
        if let Some(t) = built {
            output_open_err(out, &tmp[..t], "File name too long");
        } else {
            puts(out, "split: file name too long\n");
        }
    }

    fn open_at(
        &mut self,
        shell: &mut Shell,
        out: &mut dyn Sink,
        index: u64,
        append: bool,
        announce: bool,
    ) -> Option<u64> {
        if !self.suffix_fits(index) {
            puts(out, "split: output file suffixes exhausted\n");
            return None;
        }
        let total = self.prefix.len()
            .checked_add(self.width)
            .and_then(|x| x.checked_add(self.additional.len()));
        let total = match total {
            Some(t) if t < PATH_MAX => t,
            _ => {
                self.too_long_announce(out, index, announce);
                return None;
            }
        };
        let _ = total;
        let mut full = [0u8; PATH_MAX];
        let mut len = 0usize;
        full[len..len + self.prefix.len()].copy_from_slice(self.prefix);
        len += self.prefix.len();
        self.fill_suffix(&mut full[len..len + self.width], index);
        len += self.width;
        full[len..len + self.additional.len()].copy_from_slice(self.additional);
        len += self.additional.len();
        if self.filter.is_some() {
            if append {
                puts(out, "split: --filter cannot append to an existing chunk\n");
                return None;
            }
            self.name_buf[..len].copy_from_slice(&full[..len]);
            self.name_len = len;
            self.alloc_scratch();
            let slen = self.scratch_len;
            let mut sp = [0u8; 32];
            sp[..slen].copy_from_slice(&self.scratch_buf[..slen]);
            let spath = to_str(&sp[..slen]);
            let flags = fs::O_CREAT | fs::O_TRUNC | fs::O_RDWR;
            return match fs::openat(fs::AT_FDCWD, spath, flags) {
                Ok(fd) => Some(fd),
                Err(_) => {
                    puts(out, "split: cannot create temporary file for filter\n");
                    None
                }
            };
        }
        let mut abs = [0u8; PATH_MAX];
        let an = match abs_raw_path(shell, &full[..len], &mut abs) {
            Ok(n) => n,
            Err(code) => {
                if announce && self.verbose {
                    puts(out, "creating file ");
                    put_filename_always(out, &full[..len]);
                    puts(out, "\n");
                }
                output_open_err(out, &full[..len], errno_text(code));
                return None;
            }
        };
        let pcheck = lexical_path_error(&abs[..an], PATH_TARGET_CREATE);
        if pcheck != 0 {
            if announce && self.verbose {
                puts(out, "creating file ");
                put_filename_always(out, &full[..len]);
                puts(out, "\n");
            }
            output_open_err(out, &full[..len], errno_text(pcheck));
            return None;
        }
        let ap = to_str(&abs[..an]);
        if announce && self.verbose {
            puts(out, "creating file ");
            put_filename_always(out, &full[..len]);
            puts(out, "\n");
        }
        let mut flags = fs::O_CREAT;
        flags |= if append { fs::O_APPEND } else { fs::O_TRUNC };
        flags |= if self.rdwr { fs::O_RDWR } else { fs::O_WRONLY };
        match fs::openat(fs::AT_FDCWD, ap, flags) {
            Ok(fd) => Some(fd),
            Err(code) => {
                output_open_err(out, &full[..len], errno_text(code));
                None
            }
        }
    }

    fn open_fresh(&mut self, shell: &mut Shell, out: &mut dyn Sink) -> Option<u64> {
        match self.open_at(shell, out, self.index, false, true) {
            Some(fd) => {
                self.index += 1;
                Some(fd)
            }
            None => None,
        }
    }

    fn open_next(&mut self, shell: &mut Shell, out: &mut dyn Sink) -> bool {
        if !self.close(shell, out) { return false; }
        match self.open_fresh(shell, out) {
            Some(fd) => {
                self.fd = Some(fd);
                true
            }
            None => false,
        }
    }

    /* `-C`: the current file reached the byte limit in the middle of a
     * record. Keep the complete records ending at the last separator in the
     * current file, move the trailing partial record to a fresh file, and
     * truncate the old file back to the separator. */
    fn move_tail(
        &mut self,
        shell: &mut Shell,
        sep_end: u64,
        file_len: u64,
        out: &mut dyn Sink,
    ) -> bool {
        let old = match self.fd { Some(f) => f, None => return false };
        let mut old_name = [0u8; PATH_MAX];
        let mut old_nlen = 0usize;
        let mut old_sp = [0u8; 32];
        let mut old_slen = 0usize;
        if self.filter.is_some() {
            old_nlen = self.name_len;
            old_name[..old_nlen].copy_from_slice(&self.name_buf[..old_nlen]);
            old_slen = self.scratch_len;
            old_sp[..old_slen].copy_from_slice(&self.scratch_buf[..old_slen]);
        }
        let newfd = match self.open_fresh(shell, out) { Some(f) => f, None => return false };
        let mut ok = true;
        if fs::lseek(old, sep_end as i64, fs::SEEK_SET) != sep_end as i64 {
            ok = false;
        }
        let mut left = file_len - sep_end;
        let mut buf = [0u8; fs::IO_MAX];
        while ok && left > 0 {
            let want = core::cmp::min(left, buf.len() as u64) as usize;
            let r = fs::read(old, &mut buf[..want]);
            if r <= 0 { ok = false; break; }
            let got = core::cmp::min(r as usize, want);
            if !fs::write_all(newfd, &buf[..got]) { ok = false; break; }
            left -= got as u64;
        }
        if ok && fs::ftruncate(old, sep_end) != 0 { ok = false; }
        if !ok {
            puts(out, "split: write error\n");
            fs::close(newfd);
            fs::close(old);
            self.fd = None;
            return false;
        }
        fs::close(old);
        if let Some(cmd) = self.filter {
            if !self.run_one_filter(shell, out, cmd, &old_name[..old_nlen], &old_sp[..old_slen]) {
                fs::close(newfd);
                self.fd = None;
                return false;
            }
        }
        self.fd = Some(newfd);
        true
    }

    fn write(&mut self, shell: &mut Shell, data: &[u8], out: &mut dyn Sink) -> bool {
        if self.fd.is_none() && !self.open_next(shell, out) { return false; }
        let fd = self.fd.unwrap();
        if !fs::write_all(fd, data) {
            puts(out, "split: write error\n");
            return false;
        }
        true
    }
}

enum Src<'a> { File(u64), Stdin(&'a mut Stdin) }

impl<'a> Src<'a> {
    fn read(&mut self, buf: &mut [u8]) -> i64 {
        match self {
            Src::File(fd) => fs::read(*fd, buf),
            Src::Stdin(s) => s.read(buf) as i64,
        }
        .min(buf.len() as i64)
    }
}

/// Split by bytes, streaming through `fs::IO_MAX` blocks.
fn run_bytes(src: &mut Src, limit: u64, set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    let mut used: u64 = 0;
    loop {
        let n = src.read(&mut buf);
        if n < 0 { puts(out, "split: read error\n"); return false; }
        if n == 0 { break; }
        let mut off = 0usize;
        while off < n as usize {
            if used == limit {
                if !set.close(shell, out) { return false; }
                used = 0;
            }
            let room = (limit - used) as usize;
            let take = core::cmp::min(room, n as usize - off);
            if !set.write(shell, &buf[off..off + take], out) { return false; }
            off += take;
            used += take as u64;
        }
    }
    if !set.close(shell, out) { return false; }
    true
}

/// Split by records ending in `sep`.
fn run_lines(src: &mut Src, per_file: u64, sep: u8, set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    let mut count: u64 = 0;
    let mut wrote_any = false;
    loop {
        let n = src.read(&mut buf);
        if n < 0 { puts(out, "split: read error\n"); return false; }
        if n == 0 { break; }
        let mut start = 0usize;
        let mut i = 0usize;
        while i < n as usize {
            if buf[i] == sep {
                if !set.write(shell, &buf[start..=i], out) { return false; }
                wrote_any = true;
                start = i + 1;
                count += 1;
                if count == per_file {
                    if !set.close(shell, out) { return false; }
                    count = 0;
                }
            }
            i += 1;
        }
        if start < n as usize {
            if !set.write(shell, &buf[start..n as usize], out) { return false; }
            wrote_any = true;
        }
    }
    let _ = wrote_any;
    if !set.close(shell, out) { return false; }
    true
}

/// Split by lines, allowing at most `limit` bytes per output file. Like GNU
/// `-C`, a file prefers to end after a separator: when the limit is reached
/// (including exactly at EOF) the bytes after the last separator move to the
/// next file; a record without any separator is cut at the limit.
fn run_line_bytes(
    src: &mut Src,
    limit: u64,
    sep: u8,
    set: &mut OutSet,
    shell: &mut Shell,
    out: &mut dyn Sink,
) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    let mut file_len: u64 = 0;
    let mut sep_end: u64 = 0;
    loop {
        let n = src.read(&mut buf);
        if n < 0 { puts(out, "split: read error\n"); return false; }
        if n == 0 { break; }
        let mut off = 0usize;
        while off < n as usize {
            if file_len == limit {
                if sep_end > 0 && sep_end < limit {
                    if !set.move_tail(shell, sep_end, limit, out) { return false; }
                    file_len = limit - sep_end;
                    sep_end = 0;
                } else {
                    if !set.close(shell, out) { return false; }
                    file_len = 0;
                    sep_end = 0;
                }
            }
            let room = (limit - file_len) as usize;
            let take = core::cmp::min(room, n as usize - off);
            let slice = &buf[off..off + take];
            if !set.write(shell, slice, out) { return false; }
            let mut k = slice.len();
            while k > 0 {
                k -= 1;
                if slice[k] == sep {
                    sep_end = file_len + k as u64 + 1;
                    break;
                }
            }
            file_len += take as u64;
            off += take;
        }
    }
    /* A buffer that hit the limit exactly at EOF is still split at its last
     * separator when it also ends in a partial record (GNU `split -C`). */
    if file_len == limit && sep_end > 0 && sep_end < limit {
        if !set.move_tail(shell, sep_end, limit, out) { return false; }
    }
    if !set.close(shell, out) { return false; }
    true
}

/// Copy exactly `left` bytes from `src` to the current output file.
fn copy_exact(src: &mut Src, set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink, mut left: u64) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    while left > 0 {
        let want = core::cmp::min(left, buf.len() as u64) as usize;
        let n = src.read(&mut buf[..want]);
        if n < 0 { puts(out, "split: read error\n"); return false; }
        if n == 0 { break; }
        let got = core::cmp::min(n as usize, want);
        if !set.write(shell, &buf[..got], out) { return false; }
        left -= got as u64;
    }
    true
}

fn skip_input(src: &mut Src, mut left: u64, out: &mut dyn Sink) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    while left > 0 {
        let want = core::cmp::min(left, buf.len() as u64) as usize;
        let n = src.read(&mut buf[..want]);
        if n < 0 { puts(out, "split: read error\n"); return false; }
        if n == 0 { break; }
        let got = core::cmp::min(n as usize, want);
        left -= got as u64;
    }
    true
}

fn copy_to_out(src: &mut Src, mut left: u64, out: &mut dyn Sink) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    while left > 0 {
        let want = core::cmp::min(left, buf.len() as u64) as usize;
        let n = src.read(&mut buf[..want]);
        if n < 0 { puts(out, "split: read error\n"); return false; }
        if n == 0 { break; }
        let got = core::cmp::min(n as usize, want);
        out.write(&buf[..got]);
        left -= got as u64;
    }
    true
}

fn number_bytes_files(
    src: &mut Src, size: u64, n: u64, chunk: u64, elide: bool,
    set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink,
) -> bool {
    let mut written: u64 = 0;
    let mut c: u64 = 0;
    while c < n {
        let rem = size.saturating_sub(written);
        let take = if c + 1 == n { rem } else { core::cmp::min(chunk, rem) };
        if elide && take == 0 { c += 1; continue; }
        if !set.open_next(shell, out) { return false; }
        if !copy_exact(src, set, shell, out, take) { if !set.close(shell, out) { return false; } return false; }
        if !set.close(shell, out) { return false; }
        written = written.saturating_add(take);
        c += 1;
    }
    true
}

fn number_bytes_stdout(
    src: &mut Src, k: u64, n: u64, size: u64, chunk: u64, out: &mut dyn Sink,
) -> bool {
    let start = (k - 1).saturating_mul(chunk);
    let len = if k == n { size.saturating_sub(start) }
              else { core::cmp::min(chunk, size.saturating_sub(start)) };
    if !skip_input(src, start, out) { return false; }
    copy_to_out(src, len, out)
}

/// Close the current `-n l/N` chunk file; when `elide` is false an empty
/// chunk still produces its output file.
fn finish_line_chunk(
    set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink, elide: bool,
) -> bool {
    if set.fd.is_none() && !elide {
        if !set.open_next(shell, out) { return false; }
    }
    if !set.close(shell, out) { return false; }
    true
}

fn number_lines_files(
    src: &mut Src, size: u64, n: u64, chunk: u64, sep: u8, elide: bool,
    set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink,
) -> bool {
    let _ = size;
    let mut cur: u64 = 1;
    let mut target: u64 = chunk;
    let mut pos: u64 = 0;
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let nr = src.read(&mut buf);
        if nr < 0 { puts(out, "split: read error\n"); return false; }
        if nr == 0 { break; }
        let mut start = 0usize;
        while start < nr as usize {
            let mut e = start;
            while e < nr as usize && buf[e] != sep { e += 1; }
            let ended = e < nr as usize;
            let seg_end = if ended { e + 1 } else { e };
            let slice = &buf[start..seg_end];
            if !slice.is_empty() && !set.write(shell, slice, out) { return false; }
            pos += slice.len() as u64;
            if ended {
                while cur < n && target <= pos {
                    if !finish_line_chunk(set, shell, out, elide) { return false; }
                    cur += 1;
                    target = target.saturating_add(chunk);
                }
            }
            start = seg_end;
        }
    }
    if cur <= n {
        if !finish_line_chunk(set, shell, out, elide) { return false; }
        cur += 1;
    }
    while cur <= n {
        if !elide {
            if !set.open_next(shell, out) { return false; }
            if !set.close(shell, out) { return false; }
        }
        cur += 1;
    }
    true
}

fn number_lines_stdout(
    src: &mut Src, k: u64, n: u64, chunk: u64, sep: u8, out: &mut dyn Sink,
) -> bool {
    let mut cur: u64 = 1;
    let mut target: u64 = chunk;
    let mut pos: u64 = 0;
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let nr = src.read(&mut buf);
        if nr < 0 { puts(out, "split: read error\n"); return false; }
        if nr == 0 { break; }
        let mut start = 0usize;
        while start < nr as usize {
            let mut e = start;
            while e < nr as usize && buf[e] != sep { e += 1; }
            let ended = e < nr as usize;
            let seg_end = if ended { e + 1 } else { e };
            let slice = &buf[start..seg_end];
            if cur == k && !slice.is_empty() { out.write(slice); }
            pos += slice.len() as u64;
            if ended {
                while cur < n && target <= pos {
                    cur += 1;
                    target = target.saturating_add(chunk);
                }
            }
            start = seg_end;
        }
    }
    true
}

fn number_round_robin_files(
    src: &mut Src, n: u64, sep: u8, elide: bool, base_index: u64,
    set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink,
) -> bool {
    if !elide {
        let mut c: u64 = 0;
        while c < n {
            if !set.open_next(shell, out) { return false; }
            if !set.close(shell, out) { return false; }
            c += 1;
        }
    }
    let mut rec: u64 = 0;
    let mut cur_fd: Option<u64> = None;
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let nr = src.read(&mut buf);
        if nr < 0 {
            if let Some(fd) = cur_fd { fs::close(fd); }
            puts(out, "split: read error\n");
            return false;
        }
        if nr == 0 { break; }
        let mut start = 0usize;
        while start < nr as usize {
            let mut e = start;
            while e < nr as usize && buf[e] != sep { e += 1; }
            let ended = e < nr as usize;
            let seg_end = if ended { e + 1 } else { e };
            let slice = &buf[start..seg_end];
            let slot = rec % n;
            if cur_fd.is_none() {
                let first = rec < n;
                let append = if elide { !first } else { true };
                let idx = base_index + slot;
                match set.open_at(shell, out, idx, append, elide && first) {
                    Some(fd) => cur_fd = Some(fd),
                    None => return false,
                }
            }
            if !slice.is_empty() {
                if !fs::write_all(cur_fd.unwrap(), slice) {
                    puts(out, "split: write error\n");
                    fs::close(cur_fd.unwrap());
                    return false;
                }
            }
            if ended {
                if let Some(fd) = cur_fd.take() { fs::close(fd); }
                rec += 1;
            }
            start = seg_end;
        }
    }
    if let Some(fd) = cur_fd { fs::close(fd); }
    true
}

/// `--filter` with `-n r/N`: round-robin needs to revisit earlier slots
/// while input streams by, so spill input to one scratch and replay it once
/// per output chunk. Memory stays constant and stdin pipes are supported.
fn number_round_robin_files_filter(
    src: &mut Src, n: u64, sep: u8, elide: bool,
    set: &mut OutSet, shell: &mut Shell, out: &mut dyn Sink,
) -> bool {
    let seq = FILTER_SCRATCH_SEQ.fetch_add(1, Ordering::Relaxed) as u64;
    let mut d = [0u8; 10];
    let mut dn = 0usize;
    let mut v = seq;
    while v > 0 { d[dn] = b'0' + (v % 10) as u8; dn += 1; v /= 10; }
    let mut sp = [0u8; 32];
    sp[..5].copy_from_slice(b"/.spr");
    let mut sn = 5usize;
    while dn > 0 { dn -= 1; sp[sn] = d[dn]; sn += 1; }
    let spath = to_str(&sp[..sn]);
    let sfd = match fs::openat(fs::AT_FDCWD, spath, fs::O_CREAT | fs::O_TRUNC | fs::O_RDWR) {
        Ok(fd) => fd,
        Err(_) => {
            puts(out, "split: cannot create temporary file for filter\n");
            return false;
        }
    };
    let mut buf = [0u8; fs::IO_MAX];
    let mut total_records: u64 = 0;
    let mut total_bytes: u64 = 0;
    let mut last: u8 = 0;
    let mut ok = true;
    loop {
        let nr = src.read(&mut buf);
        if nr < 0 {
            puts(out, "split: read error\n");
            ok = false;
            break;
        }
        if nr == 0 { break; }
        let bytes = &buf[..nr as usize];
        total_bytes += nr as u64;
        last = bytes[bytes.len() - 1];
        for &b in bytes {
            if b == sep { total_records += 1; }
        }
        if !fs::write_all(sfd, bytes) { puts(out, "split: write error\n"); ok = false; break; }
    }
    if ok && total_bytes > 0 && last != sep { total_records += 1; }
    let mut c: u64 = 0;
    while ok && c < n {
        if elide && c >= total_records { break; }
        if !set.open_next(shell, out) { ok = false; break; }
        if fs::lseek(sfd, 0, fs::SEEK_SET) < 0 { ok = false; break; }
        let mut rec: u64 = 0;
        'slot: loop {
            let nr = fs::read(sfd, &mut buf);
            if nr < 0 { puts(out, "split: read error\n"); ok = false; break; }
            if nr == 0 { break; }
            let bytes = &buf[..nr as usize];
            let mut start = 0usize;
            while start < bytes.len() {
                let mut e = start;
                while e < bytes.len() && bytes[e] != sep { e += 1; }
                let ended = e < bytes.len();
                let seg_end = if ended { e + 1 } else { e };
                if rec % n == c && !set.write(shell, &bytes[start..seg_end], out) {
                    ok = false;
                    break 'slot;
                }
                if ended { rec += 1; }
                start = seg_end;
            }
        }
        if ok && !set.close(shell, out) { ok = false; break; }
        c += 1;
    }
    fs::close(sfd);
    let _ = fs::unlink(spath);
    ok
}

fn number_round_robin_stdout(
    src: &mut Src, k: u64, n: u64, sep: u8, out: &mut dyn Sink,
) -> bool {
    let mut rec: u64 = 0;
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let nr = src.read(&mut buf);
        if nr < 0 { puts(out, "split: read error\n"); return false; }
        if nr == 0 { break; }
        let mut start = 0usize;
        while start < nr as usize {
            let mut e = start;
            while e < nr as usize && buf[e] != sep { e += 1; }
            let ended = e < nr as usize;
            let seg_end = if ended { e + 1 } else { e };
            let slice = &buf[start..seg_end];
            if rec % n == k - 1 && !slice.is_empty() { out.write(slice); }
            if ended { rec += 1; }
            start = seg_end;
        }
    }
    true
}

fn bad_short(out: &mut dyn Sink, ch: u8) {
    puts(out, "split: invalid option -- '");
    out.write(&[ch]);
    puts(out, "'\n");
    try_help(out);
}

fn take_width(out: &mut dyn Sink, val: &[u8]) -> Option<usize> {
    const SUFFIX_WIDTH_MAX: u64 = u64::MAX / 8;
    match parse_uint_ws(val) {
        NumStat::Ok(v) if v <= SUFFIX_WIDTH_MAX => Some(if v == 0 { 2 } else { v as usize }),
        NumStat::Ok(_) => { bad_num(out, "invalid suffix length", val, true); None }
        NumStat::Overflow => { bad_num(out, "invalid suffix length", val, true); None }
        NumStat::Invalid => { bad_num(out, "invalid suffix length", val, false); None }
    }
}

fn take_lines(out: &mut dyn Sink, val: &[u8]) -> Option<u64> {
    match parse_uint_ws(val) {
        NumStat::Ok(0) => { number_spec_bad(out, "invalid number of lines", val, false, true); None }
        NumStat::Ok(v) => Some(v),
        NumStat::Overflow => { bad_num(out, "invalid number of lines", val, true); None }
        NumStat::Invalid => { bad_num(out, "invalid number of lines", val, false); None }
    }
}

fn take_size(out: &mut dyn Sink, val: &[u8]) -> Option<u64> {
    match parse_size_ws(val, i64::MAX as u64) {
        NumStat::Ok(0) => { number_spec_bad(out, "invalid number of bytes", val, false, true); None }
        NumStat::Ok(v) => Some(v),
        NumStat::Overflow => { bad_num(out, "invalid number of bytes", val, true); None }
        NumStat::Invalid => { bad_num(out, "invalid number of bytes", val, false); None }
    }
}

fn take_separator(out: &mut dyn Sink, val: &[u8], sep: &mut u8) -> bool {
    if val == b"\\0" { *sep = 0; true }
    else if val.is_empty() {
        puts(out, "split: empty record separator\n"); false
    } else if val.len() != 1 {
        puts(out, "split: multi-character separator ");
        quote_to(out, val);
        puts(out, "\n");
        false
    } else { *sep = val[0]; true }
}

pub(super) fn cmd_split(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mode: Option<Mode> = None;
    let mut sep: u8 = b'\n';
    let mut width: usize = 2;
    let mut kind = SufKind::Alpha;
    let mut start: u64 = 0;
    let mut start_overflow_digits: usize = 0;
    let mut additional: &[u8] = b"";
    let mut verbose = false;
    let mut elide = false;
    let mut filter: Option<&[u8]> = None;
    let mut operands = [0usize; MAX_ARGS];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut only_ops = false;

    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_ops && a == b"--" { only_ops = true; i += 1; continue; }
        if !only_ops && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq = None;
            let mut q = 0usize;
            while q < body.len() { if body[q] == b'=' { eq = Some(q); break; } q += 1; }
            let key = match eq { Some(q) => &body[..q], None => body };
            let candidates: [&[u8]; 16] = [
                b"bytes", b"lines", b"line-bytes", b"number", b"elide-empty-files",
                b"unbuffered", b"suffix-length", b"additional-suffix",
                b"numeric-suffixes", b"hex-suffixes", b"filter", b"verbose",
                b"separator", b"-io-blksize", b"help", b"version",
            ];
            let mut matches: [&[u8]; 16] = [b""; 16];
            let mut mcount = 0usize;
            for name in candidates {
                if name.starts_with(key) {
                    matches[mcount] = name;
                    mcount += 1;
                }
            }
            if mcount == 0 {
                puts(out, "split: unrecognized option '--"); putb(out, body); puts(out, "'\n");
                try_help(out);
                return 1;
            }
            if mcount > 1 {
                puts(out, "split: option '--"); putb(out, body);
                puts(out, "' is ambiguous; possibilities:");
                for m in matches.iter().take(mcount) {
                    puts(out, " '--"); putb(out, m); puts(out, "'");
                }
                puts(out, "\n");
                try_help(out);
                return 1;
            }
            let name = matches[0];
            if name == b"help" || name == b"version" {
                if eq.is_some() {
                    puts(out, "split: option '--"); putb(out, name);
                    puts(out, "' doesn't allow an argument\n"); try_help(out); return 1;
                }
                if name == b"help" { puts(out, SPLIT_HELP); }
                else { puts(out, "split (Novus OS nsh) 1.0\n"); }
                return 0;
            }
            let needs_arg = matches!(name, b"suffix-length" | b"additional-suffix" | b"bytes" | b"line-bytes" | b"lines" | b"number" | b"separator" | b"filter" | b"-io-blksize");
            let optional_arg = matches!(name, b"numeric-suffixes" | b"hex-suffixes");
            if needs_arg {
                let val: &[u8] = if let Some(q) = eq { &body[q + 1..] }
                    else if i + 1 < cmd.argc { i += 1; cmd.argv[i] }
                    else {
                        puts(out, "split: option '--"); putb(out, name);
                        puts(out, "' requires an argument\n"); try_help(out); return 1;
                    };
                match name {
                    b"suffix-length" => {
                        let Some(w) = take_width(out, val) else { return 1; };
                        width = w;
                    }
                    b"additional-suffix" => additional = val,
                    b"filter" => filter = Some(val),
                    b"bytes" | b"line-bytes" => {
                        let Some(v) = take_size(out, val) else { return 1; };
                        let m = if name == b"line-bytes" { Mode::LineBytes(v) } else { Mode::Bytes(v) };
                        if !set_mode(m, &mut mode, out) { return 1; }
                    }
                    b"lines" => {
                        let Some(v) = take_lines(out, val) else { return 1; };
                        if !set_mode(Mode::Lines(v), &mut mode, out) { return 1; }
                    }
                    b"number" => {
                        let Some(spec) = parse_number_spec(val, out) else { return 1; };
                        if !set_mode(Mode::Number(spec), &mut mode, out) { return 1; }
                    }
                    b"separator" => {
                        if !take_separator(out, val, &mut sep) { return 1; }
                    }
                    b"-io-blksize" => {
                        const IO_BLOCK_MAX: u64 = u64::MAX - 4096;
                        match parse_size_ws(val, IO_BLOCK_MAX) {
                            NumStat::Ok(0) => {
                                puts(out, "split: invalid IO block size: ");
                                quote_to(out, val);
                                puts(out, ": Numerical result out of range\n");
                                return 1;
                            }
                            NumStat::Ok(_) => {}
                            NumStat::Overflow => {
                                puts(out, "split: invalid IO block size: ");
                                quote_to(out, val);
                                puts(out, ": Value too large for defined data type\n");
                                return 1;
                            }
                            NumStat::Invalid => {
                                puts(out, "split: invalid IO block size: ");
                                quote_to(out, val);
                                puts(out, "\n");
                                return 1;
                            }
                        }
                    }
                    _ => {}
                }
            } else if optional_arg {
                let hex = type_is_hex(name);
                if hex { kind = SufKind::Hex; } else { kind = SufKind::Numeric; }
                if let Some(q) = eq {
                    let val = &body[q + 1..];
                    match parse_suffix_start(val, hex) {
                        Some((v, od)) => { start = v; start_overflow_digits = od; }
                        None => {
                            puts(out, "split: ");
                            quote_to(out, val);
                            if hex { puts(out, ": invalid start value for hexadecimal suffix\n"); }
                            else { puts(out, ": invalid start value for numerical suffix\n"); }
                            try_help(out);
                            return 1;
                        }
                    }
                }
            } else {
                if eq.is_some() {
                    puts(out, "split: option '--"); putb(out, name);
                    puts(out, "' doesn't allow an argument\n"); try_help(out); return 1;
                }
                if name == b"verbose" { verbose = true; }
                else if name == b"elide-empty-files" { elide = true; }
                // unbuffered accepted as a no-op; files are written synchronously
            }
            i += 1;
            continue;
        }
        if !only_ops && a.len() >= 2 && a[0] == b'-' && a != b"-" {
            if a[1] >= b'0' && a[1] <= b'9' {
                let Some(v) = parse_u64(&a[1..]) else {
                    bad_num(out, "invalid number of lines", &a[1..], matches!(parse_uint_ws(&a[1..]), NumStat::Overflow)); return 1;
                };
                if v == 0 {
                    number_spec_bad(out, "invalid number of lines", &a[1..], false, true); return 1;
                }
                if !set_mode(Mode::Lines(v), &mut mode, out) { return 1; }
                i += 1;
                continue;
            }
            let mut q = 1usize;
            while q < a.len() {
                let ch = a[q];
                match ch {
                    b'd' => { kind = SufKind::Numeric; q += 1; }
                    b'x' => { kind = SufKind::Hex; q += 1; }
                    b'u' => { q += 1; }
                    b'e' => { elide = true; q += 1; }
                    b'a' | b'b' | b'l' | b't' | b'C' | b'n' => {
                        let val: &[u8];
                        if q + 1 < a.len() { val = &a[q + 1..]; }
                        else if i + 1 < cmd.argc { i += 1; val = cmd.argv[i]; }
                        else {
                            puts(out, "split: option requires an argument -- '");
                            out.write(&[ch]);
                            puts(out, "'\n"); try_help(out); return 1;
                        }
                        match ch {
                            b'a' => {
                                let Some(w) = take_width(out, val) else { return 1; };
                                width = w;
                            }
                            b'b' => {
                                let Some(v) = take_size(out, val) else { return 1; };
                                if !set_mode(Mode::Bytes(v), &mut mode, out) { return 1; }
                            }
                            b'l' => {
                                let Some(v) = take_lines(out, val) else { return 1; };
                                if !set_mode(Mode::Lines(v), &mut mode, out) { return 1; }
                            }
                            b't' => {
                                if !take_separator(out, val, &mut sep) { return 1; }
                            }
                            b'C' => {
                                let Some(v) = take_size(out, val) else { return 1; };
                                if !set_mode(Mode::LineBytes(v), &mut mode, out) { return 1; }
                            }
                            b'n' => {
                                let Some(spec) = parse_number_spec(val, out) else { return 1; };
                                if !set_mode(Mode::Number(spec), &mut mode, out) { return 1; }
                            }
                            _ => { bad_short(out, ch); return 1; }
                        }
                        q = a.len();
                    }
                    other => { bad_short(out, other); return 1; }
                }
            }
            i += 1;
            continue;
        }
        operands[nops] = i;
        nops += 1;
        i += 1;
    }

    if nops > 2 {
        puts(out, "split: extra operand ");
        quote_to(out, cmd.argv[operands[2]]);
        puts(out, "\n");
        try_help(out);
        return 1;
    }
    // Validate start value fits suffix width (GNU checks before reading input).
    {
        let dummy = OutSet { prefix: b"", additional: b"", width, kind, index: start, fd: None, verbose, rdwr: false, filter: None, name_buf: [0u8; PATH_MAX], name_len: 0, scratch_buf: [0u8; 32], scratch_len: 0, verbose_log: None, verbose_path: [0u8; 32], verbose_plen: 0, fail_rc: 0 };
        if !dummy.suffix_fits(start)
            || (start_overflow_digits > 0 && width < start_overflow_digits) {
            puts(out, "split: numerical suffix start value is too large for the suffix length\n");
            try_help(out);
            return 1;
        }
    }
    let mode = mode.unwrap_or(Mode::Lines(1000));
    if filter.is_some() {
        if let Mode::Number(spec) = mode {
            if spec.kth.is_some() {
                puts(out, "split: --filter does not process a chunk extracted to stdout\n");
                try_help(out);
                return 1;
            }
        }
    }
    let file_idx = if nops >= 1 { Some(operands[0]) } else { None };
    let prefix: &[u8] = if nops >= 2 { cmd.argv[operands[1]] } else { b"x" };

    let mut file_fd: Option<u64> = None;
    let mut rc = 0i32;
    let use_stdin = match file_idx {
        None => true,
        Some(idx) => cmd.argv[idx] == b"-",
    };
    if !use_stdin && file_idx.is_some() {
        let name = cmd.argv[file_idx.unwrap()];
        let mut abs = [0u8; PATH_MAX];
        match abs_raw_path(shell, name, &mut abs) {
            Err(code) => {
                cannot_open_read(out, name, errno_text(code));
                return 1;
            }
            Ok(n) => {
                let pcheck = lexical_path_error(&abs[..n], PATH_TARGET_NO_CREATE);
                if pcheck != 0 {
                    cannot_open_read(out, name, errno_text(pcheck));
                    return 1;
                }
                let ap = to_str(&abs[..n]);
                match fs::stat(ap) {
                    None => {
                        cannot_open_read(out, name, "No such file or directory");
                        return 1;
                    }
                    Some(s) if s.mode == fs::MODE_DIR => {
                        puts(out, "split: ");
                        put_filename(out, name);
                        if matches!(mode, Mode::Number(spec) if spec.kind != NKind::RoundRobin) {
                            puts(out, ": cannot determine file size: Is a directory\n");
                        } else {
                            puts(out, ": Is a directory\n");
                        }
                        return 1;
                    }
                    Some(_) => {
                        match fs::openat(fs::AT_FDCWD, ap, fs::O_RDONLY) {
                            Ok(fd) => file_fd = Some(fd),
                            Err(code) => {
                                cannot_open_read(out, name, errno_text(code));
                                return 1;
                            }
                        }
                    }
                }
            }
        }
    }

    let mut byte_size: Option<u64> = None;
    if let Mode::Number(spec) = mode {
        if spec.kind != NKind::RoundRobin {
            byte_size = if let Some(fd) = file_fd {
                fs::fstat(fd).ok().map(|st| st.size)
            } else if stdin.is_regular_file() {
                if let Some(fd) = stdin.fd() {
                    fs::fstat(fd).ok().map(|st| {
                        let cur = fs::lseek(fd, 0, fs::SEEK_CUR);
                        if cur >= 0 && (cur as u64) <= st.size { st.size - cur as u64 } else { st.size }
                    })
                } else { None }
            } else { None };
            if byte_size.is_none() {
                let name: &[u8] = match file_idx {
                    Some(idx) if cmd.argv[idx] != b"-" => cmd.argv[idx],
                    _ => b"-",
                };
                puts(out, "split: ");
                put_filename(out, name);
                puts(out, ": cannot determine file size\n");
                if let Some(fd) = file_fd { fs::close(fd); }
                return 1;
            }
        }
    }
    if let Mode::Number(spec) = mode {
        if spec.chunks > i64::MAX as u64 {
            if spec.kind == NKind::RoundRobin {
                if spec.kth.is_none() {
                    puts(out, "split: memory exhausted\n");
                    if let Some(fd) = file_fd { fs::close(fd); }
                    return 1;
                }
            } else {
                number_spec_bad(out, "invalid number of chunks", spec.raw_n, true, false);
                if let Some(fd) = file_fd { fs::close(fd); }
                return 1;
            }
        }
    }

    let mut set = OutSet { prefix, additional, width, kind, index: start, fd: None, verbose, rdwr: matches!(mode, Mode::LineBytes(_)) || filter.is_some(), filter, name_buf: [0u8; PATH_MAX], name_len: 0, scratch_buf: [0u8; 32], scratch_len: 0, verbose_log: None, verbose_path: [0u8; 32], verbose_plen: 0, fail_rc: 0 };
    let ok;
    {
        let mut src = match file_fd {
            Some(fd) => Src::File(fd),
            None => Src::Stdin(stdin),
        };
        ok = match mode {
            Mode::Bytes(n) => run_bytes(&mut src, n, &mut set, shell, out),
            Mode::Lines(n) => run_lines(&mut src, n, sep, &mut set, shell, out),
            Mode::LineBytes(n) => run_line_bytes(&mut src, n, sep, &mut set, shell, out),
            Mode::Number(spec) => {
                let sz = byte_size.unwrap_or(0);
                let chunk = core::cmp::max(1u64, sz / spec.chunks);
                match spec.kind {
                    NKind::Bytes => match spec.kth {
                        Some(k) => number_bytes_stdout(&mut src, k, spec.chunks, sz, chunk, out),
                        None => number_bytes_files(&mut src, sz, spec.chunks, chunk, elide, &mut set, shell, out),
                    },
                    NKind::Lines => match spec.kth {
                        Some(k) => number_lines_stdout(&mut src, k, spec.chunks, chunk, sep, out),
                        None => number_lines_files(&mut src, sz, spec.chunks, chunk, sep, elide, &mut set, shell, out),
                    },
                    NKind::RoundRobin => match spec.kth {
                        Some(k) => number_round_robin_stdout(&mut src, k, spec.chunks, sep, out),
                        None => if filter.is_some() {
                            number_round_robin_files_filter(&mut src, spec.chunks, sep, elide, &mut set, shell, out)
                        } else {
                            number_round_robin_files(&mut src, spec.chunks, sep, elide, start, &mut set, shell, out)
                        },
                    },
                }
            }
        };
    }
    let closed = set.close(shell, out);
    set.flush_verbose_log(out);
    if let Some(fd) = file_fd { fs::close(fd); }
    if !ok || !closed { rc = if set.fail_rc != 0 { set.fail_rc } else { 1 }; }
    rc
}
