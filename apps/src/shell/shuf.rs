//! `shuf`: print a random permutation of input lines.
//!
//! Scripts use `shuf` to pick random entries (`shuf -n 1 -e a b c`), shuffle
//! files, or sample a numeric range (`shuf -i 1-10 -n 3`). Input is buffered
//! in a fixed 64 KiB arena (up to 4096 lines, no heap). Random selection uses
//! the same byte-driven `randint_genmax` / forward Fisher-Yates permutation
//! algorithm as GNU coreutils 8.32, so `--random-source=FILE` produces the
//! same permuted output as GNU shuf for a given byte stream. It supports
//! `-e/--echo`, `-i/--input-range=LO-HI`, `-n/--head-count=COUNT`,
//! `-o/--output=FILE`, `-r/--repeat`, `-z/--zero-terminated`,
//! `--random-source=FILE`, `--help` and `--version`.

use core::cell::UnsafeCell;
use super::{to_str, Cmd, FileSink, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys;

const SHUF_HELP: &str = concat!(
    "Usage: shuf [OPTION]... [FILE]\n",
    "  or:  shuf -e [OPTION]... [ARG]...\n",
    "  or:  shuf -i LO-HI [OPTION]...\n",
    "Write a random permutation of the input lines to standard output.\n",
    "\n",
    "With no FILE, or when FILE is -, read standard input.\n",
    "\n",
    "Mandatory arguments to long options are mandatory for short options too.\n",
    "  -e, --echo                treat each ARG as an input line\n",
    "  -i, --input-range=LO-HI   treat each number LO through HI as an input line\n",
    "  -n, --head-count=COUNT    output at most COUNT lines\n",
    "  -o, --output=FILE         write result to FILE instead of standard output\n",
    "      --random-source=FILE  get random bytes from FILE\n",
    "  -r, --repeat              output lines can be repeated\n",
    "  -z, --zero-terminated     line delimiter is NUL, not newline\n",
    "      --help     display this help and exit\n",
    "      --version  output version information and exit\n",
    "\n",
    "GNU coreutils online help: <https://www.gnu.org/software/coreutils/>\n",
    "Report any translation bugs to <https://translationproject.org/team/>\n",
    "Full documentation <https://www.gnu.org/software/coreutils/shuf>\n",
    "or available locally via: info '(coreutils) shuf invocation'\n",
);

const DATA_CAP: usize = 64 * 1024;
const LINES_CAP: usize = 4096;
/* --input-range stores only indices, so a range can cover more values than
 * the line arena's 4096-line limit before the fixed permutation table fills. */
const RANGE_CAP: usize = 65536;
const PERM_CAP: usize = RANGE_CAP;

struct Arena {
    data: UnsafeCell<[u8; DATA_CAP]>,
    starts: UnsafeCell<[u32; LINES_CAP]>,
    lens: UnsafeCell<[u32; LINES_CAP]>,
}

unsafe impl Sync for Arena {}

static ARENA: Arena = Arena {
    data: UnsafeCell::new([0u8; DATA_CAP]),
    starts: UnsafeCell::new([0u32; LINES_CAP]),
    lens: UnsafeCell::new([0u32; LINES_CAP]),
};

struct PermCell(UnsafeCell<[u32; PERM_CAP]>);
unsafe impl Sync for PermCell {}
static PERM: PermCell = PermCell(UnsafeCell::new([0u32; PERM_CAP]));

fn perm_init(n: usize) {
    unsafe {
        let p = &mut *PERM.0.get();
        let mut i = 0usize;
        while i < n && i < PERM_CAP {
            p[i] = i as u32;
            i += 1;
        }
    }
}

fn perm_swap(a: usize, b: usize) {
    unsafe {
        let p = &mut *PERM.0.get();
        let t = p[a];
        p[a] = p[b];
        p[b] = t;
    }
}

fn perm_get(i: usize) -> u32 {
    unsafe { (&*PERM.0.get())[i] }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "shuf: ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn is_safe_name(name: &[u8]) -> bool {
    if name.is_empty() {
        return false;
    }
    let mut i = 0usize;
    while i < name.len() {
        let c = name[i];
        let ok = (c >= b'A' && c <= b'Z')
            || (c >= b'a' && c <= b'z')
            || (c >= b'0' && c <= b'9')
            || c == b'_' || c == b'.' || c == b'/' || c == b':' || c == b'+'
            || c == b'-' || c == b'=' || c == b',' || c == b'@' || c == b'%';
        if !ok {
            return false;
        }
        i += 1;
    }
    true
}

/* gnulib quotef()/quote() shell-escape wording used by GNU diagnostics:
 * plain names stay bare, whitespace or backslashes get single quotes (and
 * embedded apostrophes are backslash-escaped), while a name that contains an
 * apostrophe but no double-quote metacharacter uses double quotes. */
fn put_shell_name(out: &mut dyn Sink, name: &[u8]) {
    if is_safe_name(name) {
        putb(out, name);
        return;
    }
    if name.is_empty() {
        puts(out, "''");
        return;
    }
    let mut has_single = false;
    let mut double_ok = true;
    let mut i = 0usize;
    while i < name.len() {
        let c = name[i];
        if c == b'\'' {
            has_single = true;
        }
        if c == b'\'' {
            /* handled below */
        } else if c == b'"' || c == b'\\' || c == b'$' || c == b'`'
            || c == b'\n' || c == b'\r' || c < 0x20
        {
            double_ok = false;
        }
        i += 1;
    }
    if has_single && double_ok {
        puts(out, "\"");
        putb(out, name);
        puts(out, "\"");
    } else {
        puts(out, "'");
        i = 0;
        while i < name.len() {
            let c = name[i];
            if c == b'\'' {
                puts(out, "\\'");
            } else {
                out.write(&[c]);
            }
            i += 1;
        }
        puts(out, "'");
    }
}

fn diag_q(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "shuf: ");
    put_shell_name(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn put_sq(out: &mut dyn Sink, s: &[u8]) {
    puts(out, "'");
    let mut i = 0usize;
    while i < s.len() {
        let c = s[i];
        if c == b'\'' {
            puts(out, "\\'");
        } else {
            out.write(&[c]);
        }
        i += 1;
    }
    puts(out, "'");
}

fn diag_rand_fail(out: &mut dyn Sink, name: Option<&[u8]>, fail: RandFail) {
    if let Some(n) = name {
        puts(out, "shuf: ");
        put_sq(out, n);
        match fail {
            RandFail::Eof => puts(out, ": end of file\n"),
            RandFail::ReadErr => puts(out, ": read error\n"),
            RandFail::None => puts(out, "\n"),
        }
    }
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'shuf --help' for more information.\n");
}

struct Buf {
    data: *mut [u8; DATA_CAP],
    starts: *mut [u32; LINES_CAP],
    lens: *mut [u32; LINES_CAP],
    used: usize,
    n: usize,
}

impl Buf {
    fn new() -> Buf {
        Buf {
            data: ARENA.data.get(),
            starts: ARENA.starts.get(),
            lens: ARENA.lens.get(),
            used: 0,
            n: 0,
        }
    }

    fn push_line(&mut self, bytes: &[u8]) -> bool {
        if self.n >= LINES_CAP || self.used + bytes.len() > DATA_CAP {
            return false;
        }
        unsafe {
            let d = &mut *self.data;
            let s = &mut *self.starts;
            let l = &mut *self.lens;
            let mut i = 0usize;
            while i < bytes.len() {
                d[self.used + i] = bytes[i];
                i += 1;
            }
            s[self.n] = self.used as u32;
            l[self.n] = bytes.len() as u32;
        }
        self.used += bytes.len();
        self.n += 1;
        true
    }

    /* Append raw bytes into the arena as a partial line; caller finalizes on
     * the delimiter. Returns false when the arena is full. */
    fn feed(&mut self, bytes: &[u8], cur_start: &mut usize) -> bool {
        if self.used + bytes.len() > DATA_CAP {
            return false;
        }
        unsafe {
            let d = &mut *self.data;
            let mut i = 0usize;
            while i < bytes.len() {
                d[self.used + i] = bytes[i];
                i += 1;
            }
        }
        self.used += bytes.len();
        let _ = cur_start;
        true
    }

    fn finish_line(&mut self, cur_start: &mut usize) -> bool {
        if self.n >= LINES_CAP {
            return false;
        }
        unsafe {
            let s = &mut *self.starts;
            let l = &mut *self.lens;
            s[self.n] = *cur_start as u32;
            l[self.n] = (self.used - *cur_start) as u32;
        }
        self.n += 1;
        *cur_start = self.used;
        true
    }

    fn line(&self, idx: usize) -> &[u8] {
        unsafe {
            let d = &*self.data;
            let s = &*self.starts;
            let l = &*self.lens;
            &d[s[idx] as usize..(s[idx] as usize + l[idx] as usize)]
        }
    }
}

#[derive(Clone, Copy)]
enum Num {
    Ok(u64),
    Overflow,
    Bad,
}

/* GNU xstrtoumax(..., 10): skip leading blanks, accept an optional '+',
 * require at least one digit and no trailing characters. */
fn parse_dec(s: &[u8]) -> Num {
    let mut i = 0usize;
    while i < s.len() {
        let c = s[i];
        if c == b' ' || c == b'\t' || c == b'\n' || c == b'\r'
            || c == 0x0b || c == 0x0c
        {
            i += 1;
        } else {
            break;
        }
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    let start = i;
    let mut v = 0u64;
    let mut overflow = false;
    while i < s.len() {
        let c = s[i];
        if c < b'0' || c > b'9' {
            break;
        }
        let d = (c - b'0') as u64;
        match v.checked_mul(10).and_then(|x| x.checked_add(d)) {
            Some(x) => v = x,
            None => overflow = true,
        }
        i += 1;
    }
    if i == start || i < s.len() {
        return Num::Bad;
    }
    if overflow { Num::Overflow } else { Num::Ok(v) }
}

#[derive(Clone, Copy)]
struct Range {
    lo: u64,
    hi: u64,
    count: u64,
}

fn range_error(out: &mut dyn Sink, part: &[u8], overflow: bool) {
    puts(out, "shuf: invalid input range: ");
    put_sq(out, part);
    if overflow {
        puts(out, ": Value too large for defined data type");
    }
    puts(out, "\n");
}

fn parse_range_out(s: &[u8], out: &mut dyn Sink) -> Option<Range> {
    let mut dash: Option<usize> = None;
    let mut i = 0usize;
    while i < s.len() {
        if s[i] == b'-' {
            dash = Some(i);
            break;
        }
        i += 1;
    }
    let at = match dash {
        Some(p) => p,
        None => {
            match parse_dec(s) {
                Num::Overflow => range_error(out, s, true),
                _ => range_error(out, s, false),
            }
            return None;
        }
    };
    let lo_part = &s[..at];
    let hi_part = &s[at + 1..];
    let lo = match parse_dec(lo_part) {
        Num::Ok(v) => v,
        Num::Overflow => { range_error(out, lo_part, true); return None; }
        Num::Bad => { range_error(out, lo_part, false); return None; }
    };
    let hi = match parse_dec(hi_part) {
        Num::Ok(v) => v,
        Num::Overflow => { range_error(out, hi_part, true); return None; }
        Num::Bad => { range_error(out, hi_part, false); return None; }
    };
    let count = hi.wrapping_sub(lo).wrapping_add(1);
    let invalid = (lo <= hi) == (count == 0);
    if invalid {
        range_error(out, s, false);
        return None;
    }
    Some(Range { lo, hi, count })
}

fn parse_count_out(val: &[u8], count: &mut Option<u64>, out: &mut dyn Sink) -> bool {
    match parse_dec(val) {
        Num::Ok(v) => {
            let cur = count.unwrap_or(u64::MAX);
            *count = Some(if v < cur { v } else { cur });
            true
        }
        /* GNU ignores an overflowing -n argument (xstrtoumax LONGINT_OVERFLOW). */
        Num::Overflow => true,
        Num::Bad => {
            puts(out, "shuf: invalid line count: ");
            put_sq(out, val);
            puts(out, "\n");
            false
        }
    }
}

fn open_input(shell: &Shell, name: &[u8], out: &mut dyn Sink) -> Option<u64> {
    if name.is_empty() {
        diag_q(out, name, "No such file or directory");
        return None;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag_q(out, name, "No such file or directory");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => { diag_q(out, name, "No such file or directory"); None }
        Some(st) if st.mode == fs::MODE_DIR => {
            puts(out, "shuf: read error: Is a directory\n");
            None
        }
        Some(_) => match fs::open(ap, false) {
            Some(fd) => Some(fd),
            None => { diag_q(out, name, "Permission denied"); None }
        },
    }
}

fn read_stream(mut feed_byte: impl FnMut(u8) -> bool, fd: Option<u64>, stdin: &mut Stdin) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = match fd {
            Some(f) => {
                let x = fs::read(f, &mut buf);
                if x < 0 { return false; }
                x as usize
            }
            None => stdin.read(&mut buf),
        };
        if r == 0 {
            return true;
        }
        let mut i = 0usize;
        while i < r {
            if !feed_byte(buf[i]) {
                return false;
            }
            i += 1;
        }
    }
}

fn feed_delim(b: &mut Buf, delim: u8, cur_start: &mut usize, c: u8) -> bool {
    if c == delim {
        if !b.finish_line(cur_start) {
            return false;
        }
    } else if !b.feed(&[c], cur_start) {
        return false;
    }
    true
}

fn next_rand(state: &mut u64) -> u64 {
    let mut x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    x.wrapping_mul(0x2545_f491_4f6c_dd1d)
}

#[derive(Clone, Copy, PartialEq)]
enum RandFail {
    None,
    Eof,
    ReadErr,
}

/* GNU coreutils 8.32 randint/randread port. When a named source is used its
 * bytes are consumed strictly in order; the unnamed case feeds the same
 * algorithm from a local xorshift64* byte stream. */
struct Rand {
    state: u64,
    fd: Option<u64>,
    buf: [u8; 64],
    pos: usize,
    len: usize,
    randnum: u64,
    randmax: u64,
    fail: RandFail,
}

impl Rand {
    fn new_unnamed() -> Rand {
        let mut state = 0x9e37_79b9_7f4a_7c15u64 ^ sys::getpid();
        if let Some(t) = sys::localtime() {
            state ^= ((t.year as u64) << 40)
                ^ ((t.month as u64) << 32)
                ^ ((t.day as u64) << 24)
                ^ ((t.hour as u64) << 16)
                ^ ((t.minute as u64) << 8)
                ^ (t.second as u64);
        }
        if state == 0 {
            state = 0x2545_f491_4f6c_dd1d;
        }
        Rand {
            state,
            fd: None,
            buf: [0u8; 64],
            pos: 0,
            len: 0,
            randnum: 0,
            randmax: 0,
            fail: RandFail::None,
        }
    }

    fn new_named(fd: u64) -> Rand {
        Rand {
            state: 0,
            fd: Some(fd),
            buf: [0u8; 64],
            pos: 0,
            len: 0,
            randnum: 0,
            randmax: 0,
            fail: RandFail::None,
        }
    }

    fn close(&mut self) {
        if let Some(fd) = self.fd.take() {
            fs::close(fd);
        }
    }

    fn next_byte(&mut self) -> Option<u8> {
        if self.fail != RandFail::None {
            return None;
        }
        if let Some(fd) = self.fd {
            if self.pos >= self.len {
                let r = fs::read(fd, &mut self.buf);
                if r < 0 {
                    self.fail = RandFail::ReadErr;
                    return None;
                }
                if r == 0 {
                    self.fail = RandFail::Eof;
                    return None;
                }
                self.pos = 0;
                self.len = r as usize;
            }
            let b = self.buf[self.pos];
            self.pos += 1;
            Some(b)
        } else {
            let x = next_rand(&mut self.state);
            Some((x >> 56) as u8)
        }
    }

    fn choose(&mut self, choices: u64) -> Result<u64, RandFail> {
        let genmax = choices - 1;
        let mut randnum = self.randnum;
        let mut randmax = self.randmax;
        loop {
            if randmax < genmax {
                let mut need = 0usize;
                let mut rmax = randmax;
                loop {
                    rmax = rmax.wrapping_shl(8).wrapping_add(255);
                    need += 1;
                    if rmax >= genmax || need >= 8 {
                        break;
                    }
                }
                let mut bytes = [0u8; 8];
                let mut k = 0usize;
                while k < need {
                    match self.next_byte() {
                        Some(b) => bytes[k] = b,
                        None => return Err(self.fail),
                    }
                    k += 1;
                }
                let mut j = 0usize;
                loop {
                    randnum = randnum.wrapping_shl(8)
                        .wrapping_add(bytes[j] as u64);
                    randmax = randmax.wrapping_shl(8)
                        .wrapping_add(255);
                    j += 1;
                    if randmax >= genmax || j >= need {
                        break;
                    }
                }
            }
            if randmax == genmax {
                self.randnum = 0;
                self.randmax = 0;
                return Ok(randnum);
            }
            let excess = randmax - genmax;
            let unusable = excess % choices;
            let last_usable = randmax - unusable;
            let reduced = randnum % choices;
            if randnum <= last_usable {
                self.randnum = randnum / choices;
                self.randmax = excess / choices;
                return Ok(reduced);
            }
            randnum = reduced;
            randmax = unusable - 1;
        }
    }
}

fn errno_text(code: i64) -> &'static str {
    match code {
        sys::SVC_EACCES => "Permission denied",
        sys::SVC_EPERM => "Operation not permitted",
        sys::SVC_ENOSPC => "No space left on device",
        sys::SVC_EEXIST => "File exists",
        sys::SVC_ENOENT => "No such file or directory",
        sys::SVC_ENAMETOOLONG => "File name too long",
        sys::SVC_ENOTDIR => "Not a directory",
        sys::SVC_EISDIR => "Is a directory",
        sys::SVC_EROFS => "Read-only file system",
        sys::SVC_EIO => "Input/output error",
        sys::SVC_ENOMEM => "Cannot allocate memory",
        _ => "Invalid argument",
    }
}

fn open_output(shell: &Shell, name: &[u8], out: &mut dyn Sink) -> Option<u64> {
    if name.is_empty() {
        diag_q(out, name, "No such file or directory");
        return None;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag_q(out, name, "No such file or directory");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::openat(fs::AT_FDCWD, ap, fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC) {
        Ok(fd) => Some(fd),
        Err(e) => { diag_q(out, name, errno_text(e)); None }
    }
}

fn write_u64(out: &mut dyn Sink, v: u64) {
    if v == 0 {
        out.write(b"0");
        return;
    }
    let mut tmp = [0u8; 20];
    let mut x = v;
    let mut p = tmp.len();
    while x > 0 {
        p -= 1;
        tmp[p] = b'0' + (x % 10) as u8;
        x /= 10;
    }
    out.write(&tmp[p..]);
}

fn emit_permuted(
    sink: &mut dyn Sink,
    b: &Buf,
    use_range: bool,
    range_lo: u64,
    ahead: u64,
    delim: u8,
) {
    let mut k = 0usize;
    while (k as u64) < ahead {
        let idx = perm_get(k) as usize;
        if use_range {
            write_u64(sink, range_lo.wrapping_add(idx as u64));
        } else {
            sink.write(b.line(idx));
        }
        sink.write(&[delim]);
        k += 1;
    }
}

fn write_repeat(
    sink: &mut dyn Sink,
    rand: &mut Rand,
    b: &Buf,
    use_range: bool,
    range_lo: u64,
    range_count: u64,
    n_lines: u64,
    count: u64,
    delim: u8,
) -> Result<(), RandFail> {
    let choices = if use_range { range_count } else { n_lines };
    let mut k = 0u64;
    while k < count {
        let r = rand.choose(choices)?;
        if use_range {
            write_u64(sink, range_lo.wrapping_add(r));
        } else {
            sink.write(b.line(r as usize));
        }
        sink.write(&[delim]);
        k += 1;
    }
    Ok(())
}

#[derive(PartialEq)]
enum LongArg {
    No,
    Required,
}

struct LongOpt {
    name: &'static [u8],
    arg: LongArg,
}

/* GNU getopt_long table order for shuf. */
const LONG_OPTS: [LongOpt; 9] = [
    LongOpt { name: b"echo", arg: LongArg::No },
    LongOpt { name: b"input-range", arg: LongArg::Required },
    LongOpt { name: b"head-count", arg: LongArg::Required },
    LongOpt { name: b"output", arg: LongArg::Required },
    LongOpt { name: b"random-source", arg: LongArg::Required },
    LongOpt { name: b"repeat", arg: LongArg::No },
    LongOpt { name: b"zero-terminated", arg: LongArg::No },
    LongOpt { name: b"help", arg: LongArg::No },
    LongOpt { name: b"version", arg: LongArg::No },
];

fn resolve_long(name: &[u8]) -> Option<usize> {
    let mut exact: Option<usize> = None;
    let mut found: Option<usize> = None;
    let mut count = 0usize;
    for idx in 0..LONG_OPTS.len() {
        let m = LONG_OPTS[idx].name;
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = Some(idx);
            } else if found.is_none() {
                found = Some(idx);
            }
        }
    }
    if exact.is_some() {
        return exact;
    }
    if count == 1 { found } else { None }
}

fn long_is_ambiguous(name: &[u8]) -> bool {
    let mut exact = false;
    let mut count = 0usize;
    for idx in 0..LONG_OPTS.len() {
        let m = LONG_OPTS[idx].name;
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = true;
            }
        }
    }
    !exact && count > 1
}

pub(super) fn cmd_shuf(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut echo = false;
    let mut range: Option<Range> = None;
    let mut count: Option<u64> = None;
    let mut zero = false;
    let mut seed_name: Option<&[u8]> = None;
    let mut output_name: Option<&[u8]> = None;
    let mut ops = [0usize; MAX_ARGS];
    let mut nops = 0usize;
    let mut repeat = false;
    let mut only_operands = false;
    let mut i = 1usize;

    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at: Option<usize> = None;
            let mut k = 0usize;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let name = if let Some(e) = eq_at { &body[..e] } else { body };
            let eq_val = eq_at.map(|e| &body[e + 1..]);
            if long_is_ambiguous(name) {
                puts(out, "shuf: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut t = 0usize;
                while t < LONG_OPTS.len() {
                    let m = LONG_OPTS[t].name;
                    if name.len() <= m.len() && &m[..name.len()] == name {
                        puts(out, " '--");
                        putb(out, m);
                        puts(out, "'");
                    }
                    t += 1;
                }
                out.write(b"\n");
                try_help(out);
                return 1;
            }
            let which = match resolve_long(name) {
                Some(w) => w,
                None => {
                    puts(out, "shuf: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    try_help(out);
                    return 1;
                }
            };
            if LONG_OPTS[which].arg == LongArg::No && eq_at.is_some() {
                puts(out, "shuf: option '--");
                putb(out, LONG_OPTS[which].name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if which == 7 {
                puts(out, SHUF_HELP);
                return 0;
            } else if which == 8 {
                puts(out, "shuf (Novus OS nsh) 1.0\n");
                return 0;
            } else if which == 0 {
                echo = true;
            } else if which == 5 {
                repeat = true;
            } else if which == 6 {
                zero = true;
            } else {
                let val: &[u8] = if let Some(v) = eq_val {
                    v
                } else if i + 1 < cmd.argc {
                    i += 1;
                    cmd.argv[i]
                } else {
                    puts(out, "shuf: option '--");
                    putb(out, LONG_OPTS[which].name);
                    puts(out, "' requires an argument\n");
                    try_help(out);
                    return 1;
                };
                if which == 1 {
                    if range.is_some() {
                        puts(out, "shuf: multiple -i options specified\n");
                        return 1;
                    }
                    match parse_range_out(val, out) {
                        Some(r) => range = Some(r),
                        None => return 1,
                    }
                } else if which == 2 {
                    if !parse_count_out(val, &mut count, out) {
                        return 1;
                    }
                } else if which == 3 {
                    if let Some(old) = output_name {
                        if old != val {
                            puts(out, "shuf: multiple output files specified\n");
                            return 1;
                        }
                    }
                    output_name = Some(val);
                } else {
                    if let Some(old) = seed_name {
                        if old != val {
                            puts(out, "shuf: multiple random sources specified\n");
                            return 1;
                        }
                    }
                    seed_name = Some(val);
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            let mut consumed = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b'e' => echo = true,
                    b'z' => zero = true,
                    b'r' => repeat = true,
                    b'n' | b'i' | b'o' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            consumed = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "shuf: option requires an argument -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                            try_help(out);
                            return 1;
                        };
                        if c == b'n' {
                            if !parse_count_out(val, &mut count, out) {
                                return 1;
                            }
                        } else if c == b'i' {
                            if range.is_some() {
                                puts(out, "shuf: multiple -i options specified\n");
                                return 1;
                            }
                            match parse_range_out(val, out) {
                                Some(r) => range = Some(r),
                                None => return 1,
                            }
                        } else {
                            if let Some(old) = output_name {
                                if old != val {
                                    puts(out, "shuf: multiple output files specified\n");
                                    return 1;
                                }
                            }
                            output_name = Some(val);
                        }
                        break;
                    }
                    _ => {
                        puts(out, "shuf: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        try_help(out);
                        return 1;
                    }
                }
                k += 1;
            }
            i += 1;
            if consumed {
                i += 1;
            }
            continue;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }

    if echo && range.is_some() {
        puts(out, "shuf: cannot combine -e and -i options\n");
        try_help(out);
        return 1;
    }
    if (range.is_some() && nops > 0) || (!range.is_some() && !echo && nops > 1) {
        let idx = if range.is_some() { ops[0] } else { ops[1] };
        puts(out, "shuf: extra operand ");
        put_sq(out, cmd.argv[idx]);
        puts(out, "\n");
        try_help(out);
        return 1;
    }
    if repeat && count.is_none() {
        puts(out, "shuf: --repeat requires --head-count on Novus nsh\n");
        return 1;
    }

    let delim: u8 = if zero { 0 } else { b'\n' };
    let no_input = count == Some(0);
    let mut b = Buf::new();
    let mut use_range = false;
    let mut range_lo = 0u64;
    let mut range_count = 0u64;
    let mut n_lines = 0u64;

    if !no_input {
        if echo {
            let mut k = 0usize;
            while k < nops {
                if !b.push_line(cmd.argv[ops[k]]) {
                    puts(out, "shuf: too much input\n");
                    return 1;
                }
                k += 1;
            }
            n_lines = b.n as u64;
        } else if let Some(r) = range {
            use_range = true;
            range_lo = r.lo;
            range_count = r.count;
            n_lines = r.count;
            if !repeat && r.count > RANGE_CAP as u64 {
                puts(out, "shuf: input range too large\n");
                return 1;
            }
        } else if nops == 1 {
            let name = cmd.argv[ops[0]];
            let mut cur = 0usize;
            if name == b"-" {
                let ok = read_stream(|c| feed_delim(&mut b, delim, &mut cur, c), None, stdin);
                if !ok {
                    puts(out, "shuf: read error\n");
                    return 1;
                }
            } else {
                let fd = match open_input(shell, name, out) {
                    Some(f) => f,
                    None => return 1,
                };
                let ok = read_stream(|c| feed_delim(&mut b, delim, &mut cur, c), Some(fd), stdin);
                fs::close(fd);
                if !ok {
                    diag_q(out, name, "read error");
                    return 1;
                }
            }
            if cur < b.used {
                if !b.finish_line(&mut cur) {
                    puts(out, "shuf: too much input\n");
                    return 1;
                }
            }
            n_lines = b.n as u64;
        } else {
            let mut cur = 0usize;
            let ok = read_stream(|c| feed_delim(&mut b, delim, &mut cur, c), None, stdin);
            if !ok {
                puts(out, "shuf: too much input\n");
                return 1;
            }
            if cur < b.used {
                if !b.finish_line(&mut cur) {
                    puts(out, "shuf: too much input\n");
                    return 1;
                }
            }
            n_lines = b.n as u64;
        }
    }

    let head = count.unwrap_or(u64::MAX);
    let ahead = if repeat {
        head
    } else if head < n_lines {
        head
    } else {
        n_lines
    };

    let need_seed = repeat || ahead > 0;
    let mut seed_fd: Option<u64> = None;
    if let Some(name) = seed_name {
        if need_seed {
            match open_input(shell, name, out) {
                Some(f) => seed_fd = Some(f),
                None => return 1,
            }
        }
    }
    let mut rand = match seed_fd {
        Some(f) => Rand::new_named(f),
        None => Rand::new_unnamed(),
    };

    if repeat {
        if let Some(name) = output_name {
            let fd = match open_output(shell, name, out) {
                Some(f) => f,
                None => {
                    rand.close();
                    return 1;
                }
            };
            let mut fsink = FileSink::new(fd);
            let mut status = 0i32;
            let mut rf = RandFail::None;
            if head == 0 {
                status = 0;
            } else if n_lines == 0 {
                puts(out, "shuf: no lines to repeat\n");
                status = 1;
            } else {
                match write_repeat(&mut fsink, &mut rand, &b, use_range, range_lo,
                                  range_count, n_lines, head, delim)
                {
                    Ok(()) => {}
                    Err(f) => {
                        rf = f;
                        status = 1;
                    }
                }
            }
            rand.close();
            let ok = fsink.ok();
            fs::close(fd);
            if status == 0 && !ok {
                diag_q(out, name, "write error");
                return 1;
            }
            if rf != RandFail::None {
                diag_rand_fail(out, seed_name, rf);
            }
            return status;
        }
        let mut status = 0i32;
        let mut rf = RandFail::None;
        if head == 0 {
            status = 0;
        } else if n_lines == 0 {
            puts(out, "shuf: no lines to repeat\n");
            status = 1;
        } else {
            match write_repeat(out, &mut rand, &b, use_range, range_lo,
                               range_count, n_lines, head, delim)
            {
                Ok(()) => {}
                Err(f) => {
                    rf = f;
                    status = 1;
                }
            }
        }
        rand.close();
        if rf != RandFail::None {
            diag_rand_fail(out, seed_name, rf);
        }
        return status;
    }

    if ahead > 0 && n_lines > 0 {
        perm_init(n_lines as usize);
        let mut k = 0usize;
        while (k as u64) < ahead {
            let choices = n_lines - k as u64;
            match rand.choose(choices) {
                Ok(r) => {
                    let j = k + r as usize;
                    perm_swap(k, j);
                    k += 1;
                }
                Err(f) => {
                    rand.close();
                    diag_rand_fail(out, seed_name, f);
                    return 1;
                }
            }
        }
    }
    rand.close();

    if let Some(name) = output_name {
        let fd = match open_output(shell, name, out) {
            Some(f) => f,
            None => return 1,
        };
        let mut fsink = FileSink::new(fd);
        emit_permuted(&mut fsink, &b, use_range, range_lo, ahead, delim);
        let ok = fsink.ok();
        fs::close(fd);
        if !ok {
            diag_q(out, name, "write error");
            return 1;
        }
        return 0;
    }
    emit_permuted(out, &b, use_range, range_lo, ahead, delim);
    0
}