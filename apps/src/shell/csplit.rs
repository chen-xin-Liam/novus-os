//! `csplit`: split a file into pieces determined by line numbers or regular
//! expressions.
//!
//! Implements the GNU coreutils interface for the common patterns:
//! `INTEGER`, `/REGEXP/[OFFSET]`, `%REGEXP%[OFFSET]`, `{INTEGER}` and `{*}`,
//! plus `-b/--suffix-format`, `-f/--prefix`, `-n/--digits`, `-s/--quiet`
//! (`-q`/`--silent`), `-z/--elide-empty-files`, `-k/--keep-files`,
//! `--suppress-matched`, `--help` and `--version`.  Input is buffered in a
//! static 64 KiB arena with a 4096-entry line table (no heap).

use core::cell::UnsafeCell;
use super::cut::{put_filename, put_filename_always, quote_to};
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use super::sed::{compile_re, re_is_match, ReProg};
use crate::fs;
use crate::sys::{
    SVC_EACCES, SVC_EINVAL, SVC_EIO, SVC_EISDIR, SVC_ENAMETOOLONG, SVC_ENOENT, SVC_ENOSPC,
    SVC_ENOTDIR, SVC_EOVERFLOW, SVC_EROFS,
};

const CSPLIT_HELP: &str = r#"Usage: csplit [OPTION]... FILE PATTERN...
Output pieces of FILE separated by PATTERN(s) to files 'xx00', 'xx01', ...,
and output byte counts of each piece to standard output.

Read standard input if FILE is -

Mandatory arguments to long options are mandatory for short options too.
  -b, --suffix-format=FORMAT  use sprintf FORMAT instead of %02d
  -f, --prefix=PREFIX        use PREFIX instead of 'xx'
  -k, --keep-files           do not remove output files on errors
      --suppress-matched     suppress the lines matching PATTERN
  -n, --digits=DIGITS        use specified number of digits instead of 2
  -s, --quiet, --silent      do not print counts of output file sizes
  -z, --elide-empty-files    remove empty output files
      --help     display this help and exit
      --version  output version information and exit

Each PATTERN may be:
  INTEGER            copy up to but not including specified line number
  /REGEXP/[OFFSET]   copy up to but not including a matching line
  %REGEXP%[OFFSET]   skip to, but not including a matching line
  {INTEGER}          repeat the previous pattern specified number of times
  {*}                repeat the previous pattern as many times as possible

A line OFFSET is a required '+' or '-' followed by a positive integer.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/csplit>
or available locally via: info '(coreutils) csplit invocation'
"#;

const INPUT_CAP: usize = 64 * 1024;
const MAX_LINES: usize = 4096;
const MAX_OUTS: usize = 1024;
const MAX_OPS: usize = 128;
const NAME_CAP: usize = 1024;
pub(super) const PATH_TARGET_NO_CREATE: u8 = 1;

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }
fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    let mut buf = [0u8; 24];
    let mut n = 0usize;
    if v == 0 {
        out.write(b"0");
        return;
    }
    while v > 0 {
        buf[n] = b'0' + (v % 10) as u8;
        n += 1;
        v /= 10;
    }
    while n > 0 {
        n -= 1;
        out.write(&buf[n..n + 1]);
    }
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'csplit --help' for more information.\n");
}

struct State {
    data: [u8; INPUT_CAP],
    off: [u32; MAX_LINES + 1],
    nbytes: usize,
    nlines: usize,
    outs: [u64; MAX_OUTS],
    nouts: usize,
    sizes: [u64; MAX_OUTS],
    nsizes: usize,
    regex_floor: usize,
    discard_final: bool,
    force_cleanup: bool,
}

struct StateCell(UnsafeCell<State>);
unsafe impl Sync for StateCell {}

static STATE: StateCell = StateCell(UnsafeCell::new(State {
    data: [0u8; INPUT_CAP],
    off: [0u32; MAX_LINES + 1],
    nbytes: 0,
    nlines: 0,
    outs: [0u64; MAX_OUTS],
    nouts: 0,
    sizes: [0u64; MAX_OUTS],
    nsizes: 0,
    regex_floor: 0,
    discard_final: false,
    force_cleanup: false,
}));

fn st() -> &'static mut State {
    unsafe { &mut *STATE.0.get() }
}

struct ReCell(UnsafeCell<ReProg>);
unsafe impl Sync for ReCell {}

static CRE: ReCell = ReCell(UnsafeCell::new(ReProg::blank(false)));

fn build_lines(s: &mut State) -> bool {
    let mut n = 0usize;
    let mut start = 0usize;
    let mut i = 0usize;
    while i < s.nbytes {
        if s.data[i] == b'\n' {
            if n >= MAX_LINES { return false; }
            s.off[n] = start as u32;
            n += 1;
            start = i + 1;
        }
        i += 1;
    }
    if start < s.nbytes {
        if n >= MAX_LINES { return false; }
        s.off[n] = start as u32;
        n += 1;
    }
    s.off[n] = s.nbytes as u32;
    s.nlines = n;
    true
}

fn line_slice(s: &State, i: usize) -> &[u8] {
    let a = s.off[i] as usize;
    let b = s.off[i + 1] as usize;
    &s.data[a..b]
}

fn strip_nl(mut l: &[u8]) -> &[u8] {
    if l.last() == Some(&b'\n') { l = &l[..l.len() - 1]; }
    l
}

/* Search lines [start, nlines) for PAT (GNU basic regular expression).
 * An empty pattern matches the first searched line, like GNU csplit's //. */
fn find_match(pat: &[u8], start: usize, nlines: usize) -> Result<Option<usize>, &'static str> {
    if start >= nlines { return Ok(None); }
    if pat.is_empty() { return Ok(Some(start)); }
    let ptr = CRE.0.get();
    if let Err(e) = compile_re(pat, false, false, ptr) {
        return Err(e);
    }
    let prog = unsafe { &*ptr };
    let s = st();
    let mut i = start;
    while i < nlines {
        let line = strip_nl(line_slice(s, i));
        if re_is_match(prog, line) { return Ok(Some(i)); }
        i += 1;
    }
    Ok(None)
}

struct NamSpec<'a> {
    prefix: &'a [u8],
    fmt: Option<&'a [u8]>,
    digits: usize,
}

enum FmtErr { MissingPct, MissingConv, Invalid(u8), InvalidFlags, TooMany, MemExhausted }

fn validate_fmt(fmt: &[u8]) -> Result<(), FmtErr> {
    let mut i = 0usize;
    let mut conv = 0usize;
    while i < fmt.len() {
        if fmt[i] == b'%' {
            i += 1;
            if i >= fmt.len() { return Err(FmtErr::MissingConv); }
            if fmt[i] == b'%' { i += 1; continue; }
            conv += 1;
            if conv > 1 { return Err(FmtErr::TooMany); }
            let mut hash = false;
            while i < fmt.len() {
                match fmt[i] {
                    b'-' | b'0' => i += 1,
                    b'#' => { hash = true; i += 1; }
                    _ => break,
                }
            }
            let mut width_ov = false;
            let mut width: usize = 0;
            while i < fmt.len() && fmt[i].is_ascii_digit() {
                width = match width.checked_mul(10).and_then(|x| x.checked_add((fmt[i] - b'0') as usize)) {
                    Some(x) => x,
                    None => { width_ov = true; width }
                };
                i += 1;
            }
            if width_ov || width > 16_000_000 { return Err(FmtErr::MemExhausted); }
            if i < fmt.len() && fmt[i] == b'.' {
                i += 1;
                let mut prec: usize = 0;
                let mut prec_ov = false;
                while i < fmt.len() && fmt[i].is_ascii_digit() {
                    prec = match prec.checked_mul(10).and_then(|x| x.checked_add((fmt[i] - b'0') as usize)) {
                        Some(x) => x,
                        None => { prec_ov = true; prec }
                    };
                    i += 1;
                }
                if prec_ov || prec > 16_000_000 { return Err(FmtErr::MemExhausted); }
            }
            if i >= fmt.len() { return Err(FmtErr::MissingConv); }
            let c = fmt[i];
            if !matches!(c, b'd' | b'i' | b'u' | b'o' | b'x' | b'X') {
                return Err(FmtErr::Invalid(c));
            }
            if hash && !matches!(c, b'o' | b'x' | b'X') {
                return Err(FmtErr::InvalidFlags);
            }
            i += 1;
        } else {
            i += 1;
        }
    }
    if conv == 0 { Err(FmtErr::MissingPct) } else { Ok(()) }
}

fn render_num(idx: u64, width: usize, zero: bool, left: bool, plus: bool, space: bool,
              prec: Option<usize>, base: u64, upper: bool, alt: bool,
              dst: &mut [u8]) -> Option<usize> {
    let mut digs = [0u8; 96];
    let mut nd = 0usize;
    let mut v = idx;
    if v == 0 {
        if prec != Some(0) {
            digs[0] = b'0';
            nd = 1;
        }
    } else {
        while v > 0 {
            let r = (v % base) as u8;
            digs[nd] = if r < 10 { b'0' + r }
                else if upper { b'A' + (r - 10) }
                else { b'a' + (r - 10) };
            nd += 1;
            v /= base;
        }
    }
    let mut prefix = [0u8; 4];
    let mut plen = 0usize;
    if alt {
        if base == 8 {
            if idx != 0 && (prec.is_none() || prec == Some(0)) {
                prefix[plen] = b'0'; plen += 1;
            }
        } else if base == 16 && idx != 0 {
            prefix[plen] = b'0'; plen += 1;
            prefix[plen] = if upper { b'X' } else { b'x' }; plen += 1;
        }
    }
    let min_digits = prec.unwrap_or(0);
    let zeros = if min_digits > nd + plen { min_digits - nd - plen } else { 0 };
    if nd + zeros + plen > digs.len() { return None; }
    let mut full = [0u8; 128];
    let mut fnlen = 0usize;
    for k in 0..plen { full[fnlen] = prefix[k]; fnlen += 1; }
    let mut kz = zeros;
    while kz > 0 { full[fnlen] = b'0'; fnlen += 1; kz -= 1; }
    let mut j = nd;
    while j > 0 { j -= 1; full[fnlen] = digs[j]; fnlen += 1; }
    let sign: Option<u8> = if plus { Some(b'+') } else if space { Some(b' ') } else { None };
    let body = fnlen + if sign.is_some() { 1 } else { 0 };
    let pad = if width > body { width - body } else { 0 };
    let total = body + pad;
    if total > dst.len() { return None; }
    let use_zero = zero && prec.is_none() && !left;
    let mut o = 0usize;
    if !left && !use_zero {
        let mut k = pad;
        while k > 0 { dst[o] = b' '; o += 1; k -= 1; }
    }
    if let Some(c) = sign { dst[o] = c; o += 1; }
    if !left && use_zero {
        let mut k = pad;
        while k > 0 { dst[o] = b'0'; o += 1; k -= 1; }
    }
    dst[o..o + fnlen].copy_from_slice(&full[..fnlen]);
    o += fnlen;
    if left {
        let mut k = pad;
        while k > 0 { dst[o] = b' '; o += 1; k -= 1; }
    }
    Some(o)
}

fn render_suffix(fmt: &[u8], idx: u64, dst: &mut [u8]) -> Option<usize> {
    let mut o = 0usize;
    let mut i = 0usize;
    while i < fmt.len() {
        if fmt[i] == b'%' && i + 1 < fmt.len() && fmt[i + 1] == b'%' {
            if o >= dst.len() { return None; }
            dst[o] = b'%';
            o += 1;
            i += 2;
            continue;
        }
        if fmt[i] == b'%' {
            i += 1;
            let mut zero = false;
            let mut left = false;
            let mut hash = false;
            while i < fmt.len() {
                match fmt[i] {
                    b'-' => left = true,
                    b'0' => zero = true,
                    b'#' => hash = true,
                    _ => break,
                }
                i += 1;
            }
            let mut width = 0usize;
            while i < fmt.len() && fmt[i].is_ascii_digit() {
                width = width.saturating_mul(10).saturating_add((fmt[i] - b'0') as usize);
                i += 1;
            }
            let mut prec: Option<usize> = None;
            if i < fmt.len() && fmt[i] == b'.' {
                i += 1;
                let mut p = 0usize;
                while i < fmt.len() && fmt[i].is_ascii_digit() {
                    p = p.saturating_mul(10).saturating_add((fmt[i] - b'0') as usize);
                    i += 1;
                }
                prec = Some(p);
            }
            if i < fmt.len() {
                let c = fmt[i];
                let (base, upper) = match c {
                    b'd' | b'i' | b'u' => (10u64, false),
                    b'o' => (8u64, false),
                    b'x' => (16u64, false),
                    b'X' => (16u64, true),
                    _ => (0u64, false),
                };
                if base != 0 {
                    i += 1;
                    let mut tmp = [0u8; 160];
                    let n = render_num(idx, width, zero, left, false, false, prec,
                                       base, upper, hash, &mut tmp)?;
                    if o + n > dst.len() { return None; }
                    dst[o..o + n].copy_from_slice(&tmp[..n]);
                    o += n;
                    continue;
                }
            }
        }
        if o >= dst.len() { return None; }
        dst[o] = fmt[i];
        o += 1;
        i += 1;
    }
    Some(o)
}

fn render_name(spec: &NamSpec, idx: u64, buf: &mut [u8]) -> Option<usize> {
    if spec.prefix.len() >= buf.len() { return None; }
    buf[..spec.prefix.len()].copy_from_slice(spec.prefix);
    let mut o = spec.prefix.len();
    match spec.fmt {
        Some(f) => {
            let n = render_suffix(f, idx, &mut buf[o..])?;
            o += n;
        }
        None => {
            let n = render_num(idx, spec.digits, true, false, false, false, None,
                               10, false, false, &mut buf[o..])?;
            o += n;
        }
    }
    Some(o)
}

pub(super) fn errno_text(code: i64) -> &'static str {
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

pub(super) fn abs_raw_path(shell: &Shell, input: &[u8], out: &mut [u8; PATH_MAX]) -> Result<usize, i64> {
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

pub(super) fn lexical_path_error(path: &[u8], mode: u8) -> i64 {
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
                    return if mode == 0 { SVC_EISDIR } else { SVC_ENOTDIR };
                }
                return 0;
            }
            None => {
                if trailing {
                    return if mode == 0 { SVC_EISDIR } else { SVC_ENOENT };
                }
                return 0;
            }
        }
    }
    0
}

/// Resolve an input operand like Linux `fopen` path lookup: collapse
/// duplicate slashes, honor `.`/`..`, verify every non-final component is a
/// directory, and require existing targets before trailing slashes/`.`/`..`.
/// Returns the normalized absolute path, or the errno the kernel reports.
pub(super) fn input_operand_path(shell: &Shell, input: &[u8], out: &mut [u8; PATH_MAX]) -> Result<usize, i64> {
    let mut raw = [0u8; PATH_MAX];
    let n = abs_raw_path(shell, input, &mut raw)?;
    let trailing = n > 1 && raw[n - 1] == b'/';
    out[0] = b'/';
    let mut w = 1usize;
    let mut i = 0usize;
    while i < n {
        while i < n && raw[i] == b'/' { i += 1; }
        if i >= n { break; }
        let st = i;
        while i < n && raw[i] != b'/' { i += 1; }
        let comp = &raw[st..i];
        let mut j = i;
        while j < n && raw[j] == b'/' { j += 1; }
        let has_more = j < n;
        if comp == b"." {
            if !has_more {
                let cur = to_str(&out[..w]);
                match fs::stat(cur) {
                    Some(s) if s.mode == fs::MODE_DIR => {}
                    Some(_) => return Err(SVC_ENOTDIR),
                    None => return Err(SVC_ENOENT),
                }
            }
            continue;
        }
        if comp == b".." {
            if w > 1 {
                let mut k = w;
                while k > 0 && out[k - 1] != b'/' { k -= 1; }
                if k > 1 { w = k - 1; } else { w = 1; }
            }
            if !has_more {
                return Ok(w);
            }
            continue;
        }
        if w > 1 {
            if w + 1 >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
            if out[w - 1] != b'/' { out[w] = b'/'; w += 1; }
        }
        if w + comp.len() >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
        out[w..w + comp.len()].copy_from_slice(comp);
        w += comp.len();
        let require_dir = has_more || trailing;
        let cur = to_str(&out[..w]);
        match fs::stat(cur) {
            None => return Err(SVC_ENOENT),
            Some(s) if s.mode != fs::MODE_DIR && require_dir => return Err(SVC_ENOTDIR),
            Some(_) => {}
        }
        if !has_more {
            return Ok(w);
        }
    }
    Ok(w)
}

fn cannot_open_read(out: &mut dyn Sink, name: &[u8], reason: &str) {
    puts(out, "csplit: cannot open ");
    put_filename_always(out, name);
    puts(out, " for reading: ");
    puts(out, reason);
    puts(out, "\n");
}

fn output_open_err(out: &mut dyn Sink, name: &[u8], reason: &str) {
    puts(out, "csplit: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, reason);
    puts(out, "\n");
}

fn should_cleanup(keep: bool) -> bool { !keep || st().force_cleanup }

fn cleanup(shell: &mut Shell, spec: &NamSpec) {
    let s = st();
    let mut i = 0usize;
    while i < s.nouts {
        let idx = s.outs[i];
        i += 1;
        let mut name = [0u8; NAME_CAP];
        if let Some(n) = render_name(spec, idx, &mut name) {
            let mut abs = [0u8; PATH_MAX];
            if let Ok(an) = abs_raw_path(shell, &name[..n], &mut abs) {
                let _ = fs::unlink(to_str(&abs[..an]));
            }
        }
    }
    st().nouts = 0;
}

fn emit_piece(shell: &mut Shell, out: &mut dyn Sink, spec: &NamSpec,
              _quiet: bool, elide: bool, idx: &mut u64, from: usize, to: usize) -> bool {
    let empty = from == to;
    if empty && elide {
        return true;
    }
    let s = st();
    let mut name = [0u8; NAME_CAP];
    let nlen = match render_name(spec, *idx, &mut name) {
        Some(n) => n,
        None => {
            puts(out, "csplit: output file name too long\n");
            return false;
        }
    };
    let mut abs = [0u8; PATH_MAX];
    let an = match abs_raw_path(shell, &name[..nlen], &mut abs) {
        Ok(n) => n,
        Err(code) => {
            output_open_err(out, &name[..nlen], errno_text(code));
            return false;
        }
    };
    let flags = fs::O_CREAT | fs::O_TRUNC | fs::O_WRONLY;
    let fd = match fs::openat(fs::AT_FDCWD, to_str(&abs[..an]), flags) {
        Ok(fd) => fd,
        Err(code) => {
            output_open_err(out, &name[..nlen], errno_text(code));
            return false;
        }
    };
    if s.nouts >= MAX_OUTS {
        fs::close(fd);
        puts(out, "csplit: too many output files\n");
        return false;
    }
    s.outs[s.nouts] = *idx;
    s.nouts += 1;
    let start = s.off[from] as usize;
    let end = s.off[to] as usize;
    let count = (end - start) as u64;
    let mut ok = true;
    if end > start {
        if !fs::write_all(fd, &s.data[start..end]) { ok = false; }
    }
    fs::close(fd);
    if !ok {
        puts(out, "csplit: write error\n");
        return false;
    }
    let s = st();
    if s.nsizes < MAX_OUTS {
        s.sizes[s.nsizes] = count;
        s.nsizes += 1;
    }
    *idx += 1;
    true
}

fn flush_sizes(out: &mut dyn Sink, quiet: bool) {
    let s = st();
    if !quiet {
        let mut i = 0usize;
        while i < s.nsizes {
            put_u64(out, s.sizes[i]);
            puts(out, "\n");
            i += 1;
        }
    }
    s.nsizes = 0;
}

#[derive(Clone, Copy)]
struct Pat {
    kind: u8, // 0 = line number, 1 = /regex/ split, 2 = %regex% skip
    line_no: u64,
    offset: i64,
    argv_i: usize,
    pstart: usize,
    plen: usize,
}

enum PatErr {
    InvalidPattern,
    IntegerExpected,
    ZeroLine,
    MissingDelim(u8),
}

fn is_c_space(c: u8) -> bool {
    matches!(c, b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r')
}

fn parse_pat(cmd: &Cmd, ai: usize) -> Result<Pat, PatErr> {
    let a = cmd.argv[ai];
    if a.is_empty() { return Err(PatErr::InvalidPattern); }
    if a[0] == b'/' || a[0] == b'%' {
        let delim = a[0];
        let mut end = 1usize;
        let mut closed = false;
        while end < a.len() {
            if a[end] == b'\\' && end + 1 < a.len() {
                end += 2;
                continue;
            }
            if a[end] == delim { closed = true; break; }
            end += 1;
        }
        if !closed { return Err(PatErr::MissingDelim(delim)); }
        let mut offset: i64 = 0;
        let rest = &a[end + 1..];
        if !rest.is_empty() {
            let neg = rest[0] == b'-';
            let mut k = 0usize;
            if rest[0] == b'+' || neg { k = 1; }
            if k >= rest.len() { return Err(PatErr::IntegerExpected); }
            let mut v: u64 = 0;
            while k < rest.len() {
                if !rest[k].is_ascii_digit() { return Err(PatErr::IntegerExpected); }
                v = match v.checked_mul(10).and_then(|x| x.checked_add((rest[k] - b'0') as u64)) {
                    Some(x) => x,
                    None => return Err(PatErr::IntegerExpected),
                };
                k += 1;
            }
            if neg {
                if v > (1u64 << 63) { return Err(PatErr::IntegerExpected); }
                offset = if v == (1u64 << 63) { i64::MIN } else { -(v as i64) };
            } else {
                if v > i64::MAX as u64 { return Err(PatErr::IntegerExpected); }
                offset = v as i64;
            }
        }
        return Ok(Pat {
            kind: if delim == b'/' { 1 } else { 2 },
            line_no: 0,
            offset,
            argv_i: ai,
            pstart: 1,
            plen: end - 1,
        });
    }
    let mut i = 0usize;
    while i < a.len() && is_c_space(a[i]) { i += 1; }
    if i < a.len() && a[i] == b'+' { i += 1; }
    let ds = i;
    let mut v: u64 = 0;
    while i < a.len() && a[i].is_ascii_digit() {
        v = match v.checked_mul(10).and_then(|x| x.checked_add((a[i] - b'0') as u64)) {
            Some(x) => x,
            None => return Err(PatErr::InvalidPattern),
        };
        i += 1;
    }
    if i == ds || i != a.len() { return Err(PatErr::InvalidPattern); }
    if v == 0 { return Err(PatErr::ZeroLine); }
    Ok(Pat { kind: 0, line_no: v, offset: 0, argv_i: ai, pstart: 0, plen: 0 })
}

fn starts_brace(arg: &[u8]) -> bool {
    !arg.is_empty() && arg[0] == b'{'
}

fn is_brace(arg: &[u8]) -> bool {
    arg.len() >= 2 && arg[0] == b'{' && arg[arg.len() - 1] == b'}'
}

#[derive(Clone, Copy)]
enum RepSpec { Finite(u64), Star }

enum RepErr { CloseRequired, IntegerRequired }

fn parse_rep(arg: &[u8]) -> Result<RepSpec, RepErr> {
    if arg.len() < 2 || arg[arg.len() - 1] != b'}' {
        return Err(RepErr::CloseRequired);
    }
    let inner = &arg[1..arg.len() - 1];
    if inner == b"*" { return Ok(RepSpec::Star); }
    let mut i = 0usize;
    while i < inner.len() && is_c_space(inner[i]) { i += 1; }
    if i < inner.len() && inner[i] == b'+' { i += 1; }
    let ds = i;
    let mut v: u64 = 0;
    while i < inner.len() && inner[i].is_ascii_digit() {
        v = match v.checked_mul(10).and_then(|x| x.checked_add((inner[i] - b'0') as u64)) {
            Some(x) => x,
            None => return Err(RepErr::IntegerRequired),
        };
        i += 1;
    }
    if i == ds || i != inner.len() { return Err(RepErr::IntegerRequired); }
    Ok(RepSpec::Finite(v))
}

fn diag_pat(out: &mut dyn Sink, cmd: &Cmd, ai: usize, msg: &str) {
    puts(out, "csplit: ");
    quote_to(out, cmd.argv[ai]);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn diag_pat_num(out: &mut dyn Sink, cmd: &Cmd, ai: usize, msg: &str, n: u64) {
    puts(out, "csplit: ");
    quote_to(out, cmd.argv[ai]);
    puts(out, ": ");
    puts(out, msg);
    puts(out, " ");
    put_u64(out, n);
    puts(out, "\n");
}

fn diag_rep_int(out: &mut dyn Sink, arg: &[u8]) {
    puts(out, "csplit: ");
    quote_to(out, &arg[..arg.len() - 1]);
    puts(out, "}: integer required between '{' and '}'\n");
}

fn touch_empty_untracked(shell: &mut Shell, spec: &NamSpec, idx: u64) {
    let mut name = [0u8; NAME_CAP];
    if let Some(nlen) = render_name(spec, idx, &mut name) {
        let mut abs = [0u8; PATH_MAX];
        if let Ok(an) = abs_raw_path(shell, &name[..nlen], &mut abs) {
            let flags = fs::O_CREAT | fs::O_TRUNC | fs::O_WRONLY;
            if let Ok(fd) = fs::openat(fs::AT_FDCWD, to_str(&abs[..an]), flags) {
                fs::close(fd);
            }
        }
    }
}

fn keep_remainder(shell: &mut Shell, out: &mut dyn Sink, cfg: &NamSpec, quiet: bool,
                  elide: bool, out_idx: &mut u64, cur: usize) {
    let nlines = st().nlines;
    let _ = emit_piece(shell, out, cfg, quiet, elide, out_idx, cur, nlines);
}

fn line_occ(
    cmd: &Cmd,
    ai: usize,
    pat: &Pat,
    occ_no: u64,
    rep_no: u64,
    shell: &mut Shell,
    out: &mut dyn Sink,
    cfg: &NamSpec,
    quiet: bool,
    elide: bool,
    suppress: bool,
    cur: &mut usize,
    out_idx: &mut u64,
) -> Result<(), ()> {
    let line_val = pat.line_no.saturating_mul(occ_no);
    let nlines = st().nlines;
    if nlines == 0 {
        if rep_no > 0 {
            diag_pat_num(out, cmd, ai, "line number out of range on repetition", rep_no);
        } else {
            touch_empty_untracked(shell, cfg, *out_idx);
            *out_idx += 1;
            puts(out, "csplit: input disappeared\n");
        }
        return Err(());
    }
    if line_val > nlines as u64 {
        keep_remainder(shell, out, cfg, quiet, elide, out_idx, *cur);
        if rep_no > 0 {
            diag_pat_num(out, cmd, ai, "line number out of range on repetition", rep_no);
        } else {
            diag_pat(out, cmd, ai, "line number out of range");
        }
        return Err(());
    }
    let target = (line_val - 1) as usize;
    if target < *cur {
        /* GNU emits an empty piece without moving the current position
         * when a line pattern points behind the current cut point. */
        if !emit_piece(shell, out, cfg, quiet, elide, out_idx, *cur, *cur) {
            return Err(());
        }
        if suppress && *cur < nlines {
            *cur += 1;
        }
        return Ok(());
    }
    if !emit_piece(shell, out, cfg, quiet, elide, out_idx, *cur, target) {
        return Err(());
    }
    if suppress && target < nlines {
        *cur = target + 1;
    } else {
        *cur = target;
    }
    Ok(())
}


fn read_input(shell: &mut Shell, name: &[u8], stdin: &mut Stdin, out: &mut dyn Sink) -> Result<bool, ()> {
    let s = st();
    s.nbytes = 0;
    s.nouts = 0;
    s.nsizes = 0;
    s.regex_floor = 0;
    s.discard_final = false;
    s.force_cleanup = false;
    if name == b"-" {
        let mut buf = [0u8; 2048];
        loop {
            let n = stdin.read(&mut buf);
            if n == 0 { break; }
            if s.nbytes + n > INPUT_CAP {
                puts(out, "csplit: input too large (limit 65536 bytes)\n");
                return Err(());
            }
            s.data[s.nbytes..s.nbytes + n].copy_from_slice(&buf[..n]);
            s.nbytes += n;
        }
    } else {
        let mut abs = [0u8; PATH_MAX];
        let an = match abs_raw_path(shell, name, &mut abs) {
            Ok(n) => n,
            Err(code) => {
                cannot_open_read(out, name, errno_text(code));
                return Err(());
            }
        };
        let ap = to_str(&abs[..an]);
        let le = lexical_path_error(&abs[..an], PATH_TARGET_NO_CREATE);
        if le != 0 {
            cannot_open_read(out, name, errno_text(le));
            return Err(());
        }
        match fs::stat(ap) {
            None => {
                cannot_open_read(out, name, errno_text(SVC_ENOENT));
                return Err(());
            }
            Some(v) if v.mode == fs::MODE_DIR => {
                return Ok(true);
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                cannot_open_read(out, name, errno_text(SVC_EACCES));
                return Err(());
            }
        };
        let mut buf = [0u8; 2048];
        loop {
            let n = fs::read(fd, &mut buf);
            if n <= 0 { break; }
            let n = n as usize;
            if s.nbytes + n > INPUT_CAP {
                fs::close(fd);
                puts(out, "csplit: input too large (limit 65536 bytes)\n");
                return Err(());
            }
            s.data[s.nbytes..s.nbytes + n].copy_from_slice(&buf[..n]);
            s.nbytes += n;
        }
        fs::close(fd);
    }
    Ok(false)
}

#[derive(Clone, Copy)]
struct Group {
    pat: Pat,
    rep: Option<RepSpec>,
}

fn parse_groups(
    cmd: &Cmd,
    ops: &[usize; MAX_OPS],
    nops: usize,
    out: &mut dyn Sink,
) -> Result<([Group; MAX_OPS], usize), ()> {
    let blank_pat = Pat { kind: 0, line_no: 0, offset: 0, argv_i: 0, pstart: 0, plen: 0 };
    let mut groups = [Group { pat: blank_pat, rep: None }; MAX_OPS];
    let mut ng = 0usize;
    let mut i = 1usize;
    let mut prev_line: u64 = 0;
    while i < nops {
        let ai = ops[i];
        if starts_brace(cmd.argv[ai]) {
            diag_pat(out, cmd, ai, "invalid pattern");
            return Err(());
        }
        let pat = match parse_pat(cmd, ai) {
            Ok(p) => p,
            Err(PatErr::ZeroLine) => {
                puts(out, "csplit: ");
                putb(out, cmd.argv[ai]);
                puts(out, ": line number must be greater than zero\n");
                return Err(());
            }
            Err(PatErr::IntegerExpected) => {
                diag_pat(out, cmd, ai, "integer expected after delimiter");
                return Err(());
            }
            Err(PatErr::InvalidPattern) => {
                diag_pat(out, cmd, ai, "invalid pattern");
                return Err(());
            }
            Err(PatErr::MissingDelim(d)) => {
                puts(out, "csplit: ");
                putb(out, cmd.argv[ai]);
                puts(out, ": closing delimiter '");
                out.write(&[d]);
                puts(out, "' missing\n");
                return Err(());
            }
        };
        if pat.kind == 0 {
            if prev_line > 0 {
                if pat.line_no < prev_line {
                    puts(out, "csplit: line number '");
                    put_u64(out, pat.line_no);
                    puts(out, "' is smaller than preceding line number, ");
                    put_u64(out, prev_line);
                    puts(out, "\n");
                    return Err(());
                } else if pat.line_no == prev_line {
                    puts(out, "csplit: warning: line number '");
                    put_u64(out, pat.line_no);
                    puts(out, "' is the same as preceding line number\n");
                }
            }
            prev_line = pat.line_no;
        }
        i += 1;
        let mut rep = None;
        if i < nops && starts_brace(cmd.argv[ops[i]]) {
            let ri = ops[i];
            match parse_rep(cmd.argv[ri]) {
                Ok(r) => { rep = Some(r); }
                Err(RepErr::CloseRequired) => {
                    diag_pat(out, cmd, ri, "'}' is required in repeat count");
                    return Err(());
                }
                Err(RepErr::IntegerRequired) => {
                    diag_rep_int(out, cmd.argv[ri]);
                    return Err(());
                }
            }
            i += 1;
        }
        if ng >= MAX_OPS {
            puts(out, "csplit: too many operands\n");
            return Err(());
        }
        groups[ng] = Group { pat, rep };
        ng += 1;
    }
    Ok((groups, ng))
}

/* Execute one parsed pattern group.  Returns Ok(()) or Err(()) with
 * diagnostics already written. */
fn run_group_parsed(
    cmd: &Cmd,
    pat: &Pat,
    rep: Option<RepSpec>,
    later_operand: bool,
    shell: &mut Shell,
    out: &mut dyn Sink,
    cfg: &NamSpec,
    quiet: bool,
    elide: bool,
    suppress: bool,
    keep: bool,
    cur: &mut usize,
    out_idx: &mut u64,
) -> Result<(), ()> {
    let ai = pat.argv_i;
    if pat.kind == 0 {
        let mut occ_no: u64 = 1;
        if line_occ(cmd, ai, pat, occ_no, 0, shell, out, cfg, quiet, elide,
                    suppress, cur, out_idx).is_err() {
            if should_cleanup(keep) { cleanup(shell, cfg); }
            return Err(());
        }
        match rep {
            None => {}
            Some(RepSpec::Finite(n)) => {
                let mut k: u64 = 0;
                while k < n {
                    k += 1;
                    occ_no += 1;
                    if line_occ(cmd, ai, pat, occ_no, k, shell, out, cfg, quiet,
                                elide, suppress, cur, out_idx).is_err() {
                        if should_cleanup(keep) { cleanup(shell, cfg); }
                        return Err(());
                    }
                }
            }
            Some(RepSpec::Star) => {
                let mut k: u64 = 0;
                loop {
                    k += 1;
                    occ_no += 1;
                    if line_occ(cmd, ai, pat, occ_no, k, shell, out, cfg, quiet,
                                elide, suppress, cur, out_idx).is_err() {
                        if should_cleanup(keep) { cleanup(shell, cfg); }
                        return Err(());
                    }
                }
            }
        }
        return Ok(());
    }

    let parg = &cmd.argv[pat.argv_i][pat.pstart..pat.pstart + pat.plen];
    let mut reps = [RepSpec::Finite(0); 1];
    let nreps = if let Some(r) = rep { reps[0] = r; 1usize } else { 0usize };
    let mut spec_i = 0usize;
    let mut spec_started = false;
    let mut rem: u64 = 0;
    let mut rep_no: u64 = 0;
    let mut in_star = false;
    let mut first = true;
    loop {
        let floor = st().regex_floor;
        let search_start = if floor > *cur { floor } else { *cur };
        let m = match find_match(parg, search_start, st().nlines) {
            Ok(Some(m)) => m,
            Ok(None) => {
                if in_star {
                    if pat.kind == 2 && !later_operand { st().discard_final = true; }
                    break;
                }
                keep_remainder(shell, out, cfg, quiet, elide, out_idx, *cur);
                if rep_no > 0 {
                    diag_pat_num(out, cmd, pat.argv_i, "match not found on repetition", rep_no);
                } else {
                    diag_pat(out, cmd, pat.argv_i, "match not found");
                }
                if should_cleanup(keep) { cleanup(shell, cfg); }
                return Err(());
            }
            Err(e) => {
                puts(out, "csplit: ");
                quote_to(out, cmd.argv[pat.argv_i]);
                puts(out, ": invalid regular expression: ");
                puts(out, e);
                puts(out, "\n");
                if should_cleanup(keep) { cleanup(shell, cfg); }
                return Err(());
            }
        };
        let target_i64 = m as i64 + pat.offset;
        let nlines = st().nlines;
        if target_i64 < 0 || target_i64 as usize > nlines || (target_i64 as usize) < *cur {
            keep_remainder(shell, out, cfg, quiet, elide, out_idx, *cur);
            if rep_no > 0 {
                diag_pat_num(out, cmd, pat.argv_i, "line number out of range on repetition", rep_no);
            } else {
                diag_pat(out, cmd, pat.argv_i, "line number out of range");
            }
            if should_cleanup(keep) { cleanup(shell, cfg); }
            return Err(());
        }
        let target = target_i64 as usize;
        let future_occ = if first {
            rep.map_or(false, |r| match r {
                RepSpec::Star => true,
                RepSpec::Finite(n) => n > 0,
            })
        } else if in_star {
            true
        } else {
            rem > 0 || spec_i + 1 < nreps
        };
        let future = later_operand || future_occ;
        if pat.kind == 1 {
            if suppress && future && target < nlines {
                if !emit_piece(shell, out, cfg, quiet, elide, out_idx, *cur, target) {
                    if should_cleanup(keep) { cleanup(shell, cfg); }
                    return Err(());
                }
                *cur = target + 1;
                st().regex_floor = *cur;
            } else {
                if !emit_piece(shell, out, cfg, quiet, elide, out_idx, *cur, target) {
                    if should_cleanup(keep) { cleanup(shell, cfg); }
                    return Err(());
                }
                *cur = target;
                let base = if target > m { target } else { m };
                st().regex_floor = base + 1;
            }
        } else {
            *cur = target;
            let base = if target > m { target } else { m };
            st().regex_floor = base + 1;
        }
        first = false;
        let mut have_next = false;
        while spec_i < nreps {
            match reps[spec_i] {
                RepSpec::Finite(n) => {
                    if !spec_started {
                        spec_started = true;
                        rem = n;
                        rep_no = 0;
                    }
                    if rem > 0 {
                        rem -= 1;
                        rep_no += 1;
                        in_star = false;
                        have_next = true;
                        break;
                    }
                    spec_i += 1;
                    spec_started = false;
                }
                RepSpec::Star => {
                    rep_no += 1;
                    in_star = true;
                    have_next = true;
                    break;
                }
            }
        }
        if !have_next { break; }
    }
    Ok(())
}

fn report_fmt_err(out: &mut dyn Sink, v: &[u8], e: FmtErr) {
    match e {
        FmtErr::MissingPct => puts(out, "csplit: missing % conversion specification in suffix\n"),
        FmtErr::MissingConv => puts(out, "csplit: missing conversion specifier in suffix\n"),
        FmtErr::Invalid(c) => {
            puts(out, "csplit: invalid conversion specifier in suffix: ");
            if (0x20..=0x7e).contains(&c) {
                out.write(&[c]);
            } else {
                puts(out, "\\");
                out.write(&[b'0' + (c >> 6), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
            }
            puts(out, "\n");
        }
        FmtErr::InvalidFlags => {
            puts(out, "csplit: invalid flags in conversion specification: ");
            putb(out, v);
            puts(out, "\n");
        }
        FmtErr::TooMany => puts(out, "csplit: too many % conversion specifications in suffix\n"),
        FmtErr::MemExhausted => puts(out, "csplit: memory exhausted\n"),
    }
}

fn parse_digits_arg(v: &[u8]) -> Result<usize, u8> {
    let mut i = 0usize;
    while i < v.len() && is_c_space(v[i]) { i += 1; }
    let mut neg = false;
    if i < v.len() && (v[i] == b'+' || v[i] == b'-') {
        neg = v[i] == b'-';
        i += 1;
    }
    let ds = i;
    let mut val: u64 = 0;
    let mut ov = false;
    while i < v.len() && v[i].is_ascii_digit() {
        match val.checked_mul(10).and_then(|x| x.checked_add((v[i] - b'0') as u64)) {
            Some(x) => val = x,
            None => ov = true,
        }
        i += 1;
    }
    if i == ds || i != v.len() { return Err(1); }
    if ov || val > i32::MAX as u64 { return Err(3); }
    if neg {
        if val == 0 { return Ok(0); }
        if val >= 1_073_741_825 { return Err(3); }
        return Err(2);
    }
    Ok(val as usize)
}

fn report_digits_err(out: &mut dyn Sink, v: &[u8], kind: u8) {
    puts(out, "csplit: invalid number: ");
    quote_to(out, v);
    if kind == 2 {
        puts(out, ": Numerical result out of range");
    } else if kind == 3 {
        puts(out, ": Value too large for defined data type");
    }
    puts(out, "\n");
}

struct LongOpt {
    name: &'static [u8],
    arg: bool,
    id: u8,
}

const LONG_OPTS: &[LongOpt] = &[
    LongOpt { name: b"digits", arg: true, id: b'n' },
    LongOpt { name: b"quiet", arg: false, id: b'q' },
    LongOpt { name: b"silent", arg: false, id: b'q' },
    LongOpt { name: b"keep-files", arg: false, id: b'k' },
    LongOpt { name: b"elide-empty-files", arg: false, id: b'z' },
    LongOpt { name: b"prefix", arg: true, id: b'f' },
    LongOpt { name: b"suffix-format", arg: true, id: b'b' },
    LongOpt { name: b"suppress-matched", arg: false, id: b'm' },
    LongOpt { name: b"help", arg: false, id: b'h' },
    LongOpt { name: b"version", arg: false, id: b'v' },
];

pub(super) fn cmd_csplit(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut quiet = false;
    let mut elide = false;
    let mut keep = false;
    let mut suppress = false;
    let mut prefix: &[u8] = b"xx";
    let mut fmt: Option<&[u8]> = None;
    let mut digits: usize = 2;
    let mut ops: [usize; MAX_OPS] = [0; MAX_OPS];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut end_opts = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if end_opts || a.len() < 2 || a[0] != b'-' || a == b"-" {
            if nops >= MAX_OPS {
                puts(out, "csplit: too many operands\n");
                return 1;
            }
            ops[nops] = i;
            nops += 1;
            i += 1;
            continue;
        }
        if a == b"--" {
            end_opts = true;
            i += 1;
            continue;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let mut name_end = 2usize;
            while name_end < a.len() && a[name_end] != b'=' { name_end += 1; }
            let name = &a[2..name_end];
            let has_eq = name_end < a.len();
            let mut matches = [0usize; 16];
            let mut nmatch = 0usize;
            for (idx, opt) in LONG_OPTS.iter().enumerate() {
                if opt.name.starts_with(name) {
                    if nmatch < matches.len() { matches[nmatch] = idx; }
                    nmatch += 1;
                }
            }
            if nmatch == 0 {
                puts(out, "csplit: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                try_help(out);
                return 1;
            }
            if nmatch > 1 {
                puts(out, "csplit: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for k in 0..nmatch.min(matches.len()) {
                    puts(out, " '--");
                    putb(out, LONG_OPTS[matches[k]].name);
                    puts(out, "'");
                }
                puts(out, "\n");
                try_help(out);
                return 1;
            }
            let opt = &LONG_OPTS[matches[0]];
            let mut val: Option<&[u8]> = if has_eq { Some(&a[name_end + 1..]) } else { None };
            if !opt.arg && has_eq {
                puts(out, "csplit: option '--");
                putb(out, opt.name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if opt.arg && val.is_none() {
                i += 1;
                if i >= cmd.argc {
                    puts(out, "csplit: option '--");
                    putb(out, opt.name);
                    puts(out, "' requires an argument\n");
                    try_help(out);
                    return 1;
                }
                val = Some(cmd.argv[i]);
            }
            match opt.id {
                b'h' => { puts(out, CSPLIT_HELP); return 0; }
                b'v' => { puts(out, "csplit (Novus OS nsh) 1.0\n"); return 0; }
                b'q' => { quiet = true; }
                b'k' => { keep = true; }
                b'z' => { elide = true; }
                b'm' => { suppress = true; }
                b'f' => { prefix = val.unwrap(); }
                b'n' => {
                    let v = val.unwrap();
                    match parse_digits_arg(v) {
                        Ok(n) => { digits = n; }
                        Err(kind) => {
                            report_digits_err(out, v, kind);
                            return 1;
                        }
                    }
                }
                b'b' => { fmt = Some(val.unwrap()); }
                _ => {}
            }
            i += 1;
            continue;
        }
        /* Short options (including clusters). */
        let mut k = 1usize;
        while k < a.len() {
            let c = a[k];
            if c == b's' || c == b'q' { quiet = true; k += 1; }
            else if c == b'z' { elide = true; k += 1; }
            else if c == b'k' { keep = true; k += 1; }
            else if c == b'f' || c == b'n' || c == b'b' {
                let val: &[u8];
                if k + 1 < a.len() {
                    val = &a[k + 1..];
                    k = a.len();
                } else {
                    i += 1;
                    if i >= cmd.argc {
                        puts(out, "csplit: option requires an argument -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        try_help(out);
                        return 1;
                    }
                    val = cmd.argv[i];
                    k = a.len();
                }
                if c == b'f' {
                    prefix = val;
                } else if c == b'n' {
                    match parse_digits_arg(val) {
                        Ok(n) => { digits = n; }
                        Err(kind) => {
                            report_digits_err(out, val, kind);
                            return 1;
                        }
                    }
                } else {
                    fmt = Some(val);
                }
            } else {
                puts(out, "csplit: invalid option -- '");
                out.write(&[c]);
                puts(out, "'\n");
                try_help(out);
                return 1;
            }
        }
        i += 1;
    }
    if nops == 0 {
        puts(out, "csplit: missing operand\n");
        try_help(out);
        return 1;
    }
    if nops == 1 {
        puts(out, "csplit: missing operand after ");
        quote_to(out, cmd.argv[ops[0]]);
        puts(out, "\n");
        try_help(out);
        return 1;
    }
    if let Some(v) = fmt {
        if let Err(e) = validate_fmt(v) {
            report_fmt_err(out, v, e);
            return 1;
        }
    }
    let file_arg = cmd.argv[ops[0]];
    let spec = NamSpec { prefix, fmt, digits };
    let is_dir = match read_input(shell, file_arg, stdin, out) {
        Ok(d) => d,
        Err(()) => return 1,
    };
    if is_dir {
        /* GNU validates all control records before reading; a directory
         * then fails at the first read after an empty first piece. */
        if parse_groups(cmd, &ops, nops, out).is_err() {
            return 1;
        }
        let mut out_idx: u64 = 0;
        if !emit_piece(shell, out, &spec, quiet, elide, &mut out_idx, 0, 0) {
            return 1;
        }
        puts(out, "csplit: read error: Is a directory\n");
        if should_cleanup(keep) { cleanup(shell, &spec); }
        flush_sizes(out, quiet);
        return 1;
    }
    if !build_lines(st()) {
        puts(out, "csplit: too many lines (limit 4096)\n");
        return 1;
    }
    let (groups, ng) = match parse_groups(cmd, &ops, nops, out) {
        Ok(g) => g,
        Err(()) => return 1,
    };
    let mut cur: usize = 0;
    let mut out_idx: u64 = 0;
    for gi in 0..ng {
        let g = groups[gi];
        let later = gi + 1 < ng;
        if run_group_parsed(cmd, &g.pat, g.rep, later, shell, out, &spec,
                            quiet, elide, suppress, keep, &mut cur, &mut out_idx).is_err() {
            flush_sizes(out, quiet);
            return 1;
        }
    }
    let nlines = st().nlines;
    let discard = st().discard_final;
    if !discard {
        if !emit_piece(shell, out, &spec, quiet, elide, &mut out_idx, cur, nlines) {
            if should_cleanup(keep) { cleanup(shell, &spec); }
            flush_sizes(out, quiet);
            return 1;
        }
    }
    flush_sizes(out, quiet);
    0
}
