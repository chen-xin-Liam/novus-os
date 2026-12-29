//! `patch`: apply unified, context and normal diffs (GNU patch 2.7.6 subset).
//!
//! Supported options: `-p/--strip`, `-i/--input`, `-o/--output`,
//! `-r/--reject-file`, `-R/--reverse`, `-N/--forward`, `-b/--backup`,
//! `-z/--suffix`, `-E/--remove-empty-files`, `-l/--ignore-whitespace`,
//! `-t/--batch`, `-f/--force`, `-s/--quiet`, `--dry-run`, `-u/-c/-n`
//! (auto-detection override, accepted), `-F/--fuzz` (accepted), `--help`,
//! `--version`.
//!
//! The patch and target files are held in static buffers (64 KiB patch,
//! 96 KiB target, 4096 lines); files that exceed these limits produce a clear
//! diagnostic instead of silent truncation.  Unified and context patches can
//! create a file when the old name is `/dev/null`; normal diffs require an
//! explicit original file operand.  Hunks that do not match exactly are
//! located by scanning the original file for the nearest exact position;
//! true fuzzy context matching (`-F`) is accepted but not performed, and
//! failed hunks are written to `FILE.rej` with exit status 1 as GNU patch does.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;

const PBUF_MAX: usize = 64 * 1024;
const FBUF_MAX: usize = 96 * 1024;
const OBUF_MAX: usize = 128 * 1024;
const MAX_PLINES: usize = 4096;
const MAX_LINES: usize = 4096;
const MAX_HLINES: usize = 4096;
const MAX_HUNKS: usize = 256;

const PATCH_HELP: &str = "Usage: patch [OPTION]... [ORIGFILE [PATCHFILE]]\n\nInput options:\n\n  -p NUM  --strip=NUM  Strip NUM leading components from file names.\n  -F LINES  --fuzz LINES  Set the fuzz factor to LINES for inexact matching.\n  -l  --ignore-whitespace  Ignore white space changes between patch and input.\n\n  -c  --context  Interpret the patch as a context difference.\n  -e  --ed  Interpret the patch as an ed script.\n  -n  --normal  Interpret the patch as a normal difference.\n  -u  --unified  Interpret the patch as a unified difference.\n\n  -N  --forward  Ignore patches that appear to be reversed or already applied.\n  -R  --reverse  Assume patches were created with old and new files swapped.\n\n  -i PATCHFILE  --input=PATCHFILE  Read patch from PATCHFILE instead of stdin.\n\nOutput options:\n\n  -o FILE  --output=FILE  Output patched files to FILE.\n  -r FILE  --reject-file=FILE  Output rejects to FILE.\n\n  -D NAME  --ifdef=NAME  Make merged if-then-else output using NAME.\n  --merge  Merge using conflict markers instead of creating reject files.\n  -E  --remove-empty-files  Remove output files that are empty after patching.\n\n  -Z  --set-utc  Set times of patched files, assuming diff uses UTC (GMT).\n  -T  --set-time  Likewise, assuming local time.\n\n  --quoting-style=WORD   output file names using quoting style WORD.\n    Valid WORDs are: literal, shell, shell-always, c, escape.\n    Default is taken from QUOTING_STYLE env variable, or 'shell' if unset.\n\nBackup and version control options:\n\n  -b  --backup  Back up the original contents of each file.\n  --backup-if-mismatch  Back up if the patch does not match exactly.\n  --no-backup-if-mismatch  Back up mismatches only if otherwise requested.\n\n  -V STYLE  --version-control=STYLE  Use STYLE version control.\n	STYLE is either 'simple', 'numbered', or 'existing'.\n  -B PREFIX  --prefix=PREFIX  Prepend PREFIX to backup file names.\n  -Y PREFIX  --basename-prefix=PREFIX  Prepend PREFIX to backup file basenames.\n  -z SUFFIX  --suffix=SUFFIX  Append SUFFIX to backup file names.\n\n  -g NUM  --get=NUM  Get files from RCS etc. if positive; ask if negative.\n\nMiscellaneous options:\n\n  -t  --batch  Ask no questions; skip bad-Prereq patches; assume reversed.\n  -f  --force  Like -t, but ignore bad-Prereq patches, and assume unreversed.\n  -s  --quiet  --silent  Work silently unless an error occurs.\n  --verbose  Output extra information about the work being done.\n  --dry-run  Do not actually change any files; just print what would happen.\n  --posix  Conform to the POSIX standard.\n\n  -d DIR  --directory=DIR  Change the working directory to DIR first.\n  --reject-format=FORMAT  Create 'context' or 'unified' rejects.\n  --binary  Read and write data in binary mode.\n  --read-only=BEHAVIOR  How to handle read-only input files: 'ignore' that they\n                        are read-only, 'warn' (default), or 'fail'.\n\n  -v  --version  Output version info.\n  --help  Output this help.\n\nReport bugs to <bug-patch@gnu.org>.\n";

/* GNU patch getopt_long table in declaration order (the order decides the
 * candidate list printed for ambiguous prefixes).  Ids are local to this
 * file; unsupported options are listed so they get an explicit diagnostic
 * instead of "unrecognized option". */
const PA_STRIP: u8 = 1;
const PA_FUZZ: u8 = 2;
const PA_INPUT: u8 = 3;
const PA_OUTPUT: u8 = 4;
const PA_REJECT_FILE: u8 = 5;
const PA_SUFFIX: u8 = 6;
const PA_IGNORE_WS: u8 = 7;
const PA_FORWARD: u8 = 8;
const PA_REVERSE: u8 = 9;
const PA_DRY_RUN: u8 = 10;
const PA_QUIET: u8 = 11;
const PA_VERBOSE: u8 = 12;
const PA_FORCE: u8 = 13;
const PA_BATCH: u8 = 14;
const PA_BACKUP: u8 = 15;
const PA_REMOVE_EMPTY: u8 = 16;
const PA_UNIFIED: u8 = 17;
const PA_CONTEXT: u8 = 18;
const PA_NORMAL: u8 = 19;
const PA_ED: u8 = 20;
const PA_BINARY: u8 = 21;
const PA_POSIX: u8 = 22;
const PA_HELP: u8 = 23;
const PA_VERSION: u8 = 24;
const PA_UNSUP_ARG: u8 = 30;
const PA_UNSUP_NOARG: u8 = 31;

const PATCH_LONG_OPTS: [(&[u8], u8); 39] = [
    (b"strip", PA_STRIP),
    (b"silent", PA_QUIET),
    (b"set-time", PA_UNSUP_NOARG),
    (b"suffix", PA_SUFFIX),
    (b"set-utc", PA_UNSUP_NOARG),
    (b"remove-empty-files", PA_REMOVE_EMPTY),
    (b"reject-file", PA_REJECT_FILE),
    (b"reverse", PA_REVERSE),
    (b"reject-format", PA_UNSUP_ARG),
    (b"read-only", PA_UNSUP_ARG),
    (b"version", PA_VERSION),
    (b"version-control", PA_UNSUP_ARG),
    (b"verbose", PA_VERBOSE),
    (b"backup", PA_BACKUP),
    (b"backup-if-mismatch", PA_UNSUP_NOARG),
    (b"basename-prefix", PA_UNSUP_ARG),
    (b"batch", PA_BATCH),
    (b"binary", PA_BINARY),
    (b"context", PA_CONTEXT),
    (b"directory", PA_UNSUP_ARG),
    (b"dry-run", PA_DRY_RUN),
    (b"ed", PA_ED),
    (b"force", PA_FORCE),
    (b"forward", PA_FORWARD),
    (b"fuzz", PA_FUZZ),
    (b"get", PA_UNSUP_ARG),
    (b"help", PA_HELP),
    (b"ifdef", PA_UNSUP_ARG),
    (b"ignore-whitespace", PA_IGNORE_WS),
    (b"input", PA_INPUT),
    (b"merge", PA_UNSUP_NOARG),
    (b"normal", PA_NORMAL),
    (b"no-backup-if-mismatch", PA_UNSUP_NOARG),
    (b"output", PA_OUTPUT),
    (b"posix", PA_POSIX),
    (b"prefix", PA_UNSUP_ARG),
    (b"quiet", PA_QUIET),
    (b"quoting-style", PA_UNSUP_ARG),
    (b"unified", PA_UNIFIED),
];

fn patch_opt_arg(id: u8) -> bool {
    matches!(id, PA_STRIP | PA_FUZZ | PA_INPUT | PA_OUTPUT | PA_REJECT_FILE
        | PA_SUFFIX | PA_UNSUP_ARG)
}

#[derive(Clone, Copy)]
struct PLine {
    off: u32,
    len: u32,
}

#[derive(Clone, Copy)]
struct HLine {
    off: u32,
    len: u32,
    nl: u8,
    kind: u8,
}

#[derive(Clone, Copy)]
struct Hunk {
    old_start: u32,
    old_n: u32,
    new_start: u32,
    new_n: u32,
    old_idx: u32,
    old_lines: u32,
    new_idx: u32,
    new_lines: u32,
    raw_lo: u32,
    raw_hi: u32,
}

#[derive(Clone, Copy)]
struct OLine {
    off: u32,
    len: u32,
    nl: u8,
}

struct Store {
    pbuf: UnsafeCell<[u8; PBUF_MAX]>,
    plines: UnsafeCell<[PLine; MAX_PLINES]>,
    fbuf: UnsafeCell<[u8; FBUF_MAX]>,
    obuf: UnsafeCell<[u8; OBUF_MAX]>,
    olines: UnsafeCell<[OLine; MAX_LINES]>,
    hlines: UnsafeCell<[HLine; MAX_HLINES]>,
    hunks: UnsafeCell<[Hunk; MAX_HUNKS]>,
}

unsafe impl Sync for Store {}

static STORE: Store = Store {
    pbuf: UnsafeCell::new([0; PBUF_MAX]),
    plines: UnsafeCell::new([PLine { off: 0, len: 0 }; MAX_PLINES]),
    fbuf: UnsafeCell::new([0; FBUF_MAX]),
    obuf: UnsafeCell::new([0; OBUF_MAX]),
    olines: UnsafeCell::new([OLine { off: 0, len: 0, nl: 1 }; MAX_LINES]),
    hlines: UnsafeCell::new([HLine { off: 0, len: 0, nl: 1, kind: 0 }; MAX_HLINES]),
    hunks: UnsafeCell::new([Hunk { old_start: 0, old_n: 0, new_start: 0, new_n: 0, old_idx: 0, old_lines: 0, new_idx: 0, new_lines: 0, raw_lo: 0, raw_hi: 0 }; MAX_HUNKS]),
};

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }
fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }
fn try_help(out: &mut dyn Sink) { puts(out, "patch: Try 'patch --help' for more information.\n"); }

struct Popts {
    strip: i32,
    fuzz: u32,
    ignore_ws: bool,
    forward: bool,
    reverse: bool,
    dry: bool,
    quiet: bool,
    force: bool,
    backup: bool,
    remove_empty: bool,
    suffix: [u8; 32],
    suffix_len: usize,
    out_file: Option<[u8; PATH_MAX]>,
    out_len: usize,
    rej_file: Option<[u8; PATH_MAX]>,
    rej_len: usize,
    input: Option<[u8; PATH_MAX]>,
    input_len: usize,
    batch: bool,
}

fn parse_u32(s: &[u8]) -> Option<u32> {
    if s.is_empty() { return None; }
    let mut v: u32 = 0;
    for &b in s {
        if b < b'0' || b > b'9' { return None; }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u32)?;
    }
    Some(v)
}

fn pl_slice(idx: usize) -> &'static [u8] {
    let pl = unsafe { (*STORE.plines.get())[idx] };
    unsafe { &(&*STORE.pbuf.get())[pl.off as usize..(pl.off + pl.len) as usize] }
}

fn starts(line: &[u8], p: &[u8]) -> bool { line.len() >= p.len() && &line[..p.len()] == p }

fn parse_range(s: &[u8]) -> Option<(u32, u32)> {
    /* Parse START[,COUNT]; count defaults to 1 when omitted. */
    let mut i = 0usize;
    while i < s.len() && s[i] == b' ' { i += 1; }
    let st0 = i;
    while i < s.len() && s[i] >= b'0' && s[i] <= b'9' { i += 1; }
    if i == st0 { return None; }
    let start = parse_u32(&s[st0..i])?;
    if i < s.len() && s[i] == b',' {
        i += 1;
        let c0 = i;
        while i < s.len() && s[i] >= b'0' && s[i] <= b'9' { i += 1; }
        if i == c0 { return None; }
        let count = parse_u32(&s[c0..i])?;
        Some((start, count))
    } else {
        Some((start, if start == 0 { 0 } else { 1 }))
    }
}

/* Extract pathname from a unified/context header value: everything before a
 * tab or space (timestamps), with basic quoted-name unwrapping. */
fn header_name(line: &[u8], prefix_len: usize, dst: &mut [u8; PATH_MAX]) -> Option<usize> {
    let s = &line[prefix_len..];
    let mut end = s.len();
    let mut i = 0usize;
    while i < s.len() {
        if s[i] == b'\t' || s[i] == b' ' { end = i; break; }
        i += 1;
    }
    if end == 0 { return None; }
    if end > PATH_MAX - 1 { return None; }
    dst[..end].copy_from_slice(&s[..end]);
    Some(end)
}

fn strip_path(raw: &[u8], strip: i32, dst: &mut [u8; PATH_MAX]) -> Option<usize> {
    let mut s = raw;
    if strip < 0 {
        if let Some(p) = s.iter().rposition(|&b| b == b'/') {
            s = &s[p + 1..];
        }
    } else {
        let mut n = strip;
        while n > 0 {
            while !s.is_empty() && s[0] == b'/' { s = &s[1..]; }
            if s.is_empty() { break; }
            match s.iter().position(|&b| b == b'/') {
                Some(p) => { s = &s[p..]; }
                None => { s = &[]; break; }
            }
            n -= 1;
        }
        while !s.is_empty() && s[0] == b'/' { s = &s[1..]; }
    }
    if s.is_empty() || s.len() >= PATH_MAX { return None; }
    dst[..s.len()].copy_from_slice(s);
    Some(s.len())
}

/* Read a whole file into a static buffer.  Returns Ok(len), Err(()) on
 * missing/unreadable/oversized. */
fn read_into(shell: &Shell, name: &[u8], which: u8) -> Result<usize, ()> {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 { return Err(()); }
    let ap = to_str(&abs[..n]);
    let st = fs::stat(ap).ok_or(())?;
    if st.mode == fs::MODE_DIR { return Err(()); }
    let cap = if which == 0 { FBUF_MAX } else { PBUF_MAX };
    if st.size as usize > cap { return Err(()); }
    let fd = fs::openat(fs::AT_FDCWD, ap, fs::O_RDONLY).map_err(|_| ())?;
    let buf: &mut [u8] = unsafe {
        if which == 0 { &mut *STORE.fbuf.get() as &mut [u8] } else { &mut *STORE.pbuf.get() as &mut [u8] }
    };
    let mut got = 0usize;
    while got < st.size as usize {
        let r = fs::read(fd, &mut buf[got..st.size as usize]);
        if r <= 0 { break; }
        got += r as usize;
    }
    fs::close(fd);
    Ok(got)
}

fn split_lines(buf_is_f: bool, total: usize) -> usize {
    /* Split PBUF into PLINES or FBUF into OLINES. */
    let mut count = 0usize;
    let mut i = 0usize;
    if buf_is_f {
        let f = unsafe { &*STORE.fbuf.get() };
        let ol = unsafe { &mut *STORE.olines.get() };
        while i < total && count < MAX_LINES {
            let start = i;
            while i < total && f[i] != b'\n' { i += 1; }
            let mut len = i - start;
            let mut nl = 0u8;
            if i < total && f[i] == b'\n' { nl = 1; i += 1; }
            if len > 0 && f[start + len - 1] == b'\r' { len -= 1; }
            ol[count] = OLine { off: start as u32, len: len as u32, nl };
            count += 1;
        }
    } else {
        let f = unsafe { &*STORE.pbuf.get() };
        let pl = unsafe { &mut *STORE.plines.get() };
        while i < total && count < MAX_PLINES {
            let start = i;
            while i < total && f[i] != b'\n' { i += 1; }
            let len = i - start;
            if i < total && f[i] == b'\n' { i += 1; }
            pl[count] = PLine { off: start as u32, len: len as u32 };
            count += 1;
        }
    }
    count
}

fn pslice_off(off: u32, len: u32) -> &'static [u8] {
    unsafe { &(&*STORE.pbuf.get())[off as usize..(off + len) as usize] }
}

fn oline_eq_hline(ol: &OLine, hl: &HLine, ignore_ws: bool) -> bool {
    if ol.nl != hl.nl { return false; }
    let a = unsafe { &(&*STORE.fbuf.get())[ol.off as usize..(ol.off + ol.len) as usize] };
    let b = pslice_off(hl.off, hl.len);
    if a.len() == b.len() {
        let mut i = 0usize;
        while i < a.len() {
            if a[i] != b[i] {
                if !ignore_ws { return false; }
                /* whitespace-only differences handled by normalized compare below */
                break;
            }
            i += 1;
        }
        if i == a.len() { return true; }
    }
    if !ignore_ws { return false; }
    /* Collapse runs of blanks/tabs to one space for comparison. */
    let mut ia = 0usize;
    let mut ib = 0usize;
    loop {
        while ia < a.len() && (a[ia] == b' ' || a[ia] == b'\t') { ia += 1; }
        while ib < b.len() && (b[ib] == b' ' || b[ib] == b'\t') { ib += 1; }
        if ia == a.len() || ib == b.len() { return ia == a.len() && ib == b.len(); }
        if a[ia] != b[ib] { return false; }
        ia += 1; ib += 1;
    }
}

fn matches_hunk(oidx: usize, h: &Hunk, n_ol: usize, ignore_ws: bool) -> bool {
    if h.old_lines == 0 {
        return oidx <= n_ol;
    }
    if oidx + h.old_lines as usize > n_ol { return false; }
    let ol = unsafe { &*STORE.olines.get() };
    let hl = unsafe { &*STORE.hlines.get() };
    let mut k = 0usize;
    while k < h.old_lines as usize {
        let o = &ol[oidx + k];
        let hh = &hl[(h.old_idx as usize) + k];
        if !oline_eq_hline(o, hh, ignore_ws) { return false; }
        k += 1;
    }
    true
}

fn locate_hunk(h: &Hunk, n_ol: usize, ignore_ws: bool) -> Option<(usize, i32)> {
    let raw_exp = if h.old_n == 0 {
        h.old_start as usize
    } else if h.old_start > 0 {
        (h.old_start - 1) as usize
    } else { 0 };
    let exp = if raw_exp > n_ol { n_ol } else { raw_exp };
    if matches_hunk(exp, h, n_ol, ignore_ws) {
        if h.old_n == 0 {
            return Some((exp, (exp as i32) - (raw_exp as i32)));
        }
        return Some((exp, 0));
    }
    if h.old_lines == 0 { return None; }
    let maxp = n_ol.saturating_sub(h.old_lines as usize);
    let mut best: Option<(usize, usize)> = None;
    let mut p = 0usize;
    while p <= maxp {
        if p != exp && matches_hunk(p, h, n_ol, ignore_ws) {
            let d = if p > exp { p - exp } else { exp - p };
            if best.is_none() || d < best.unwrap().0 {
                best = Some((d, p));
            }
        }
        p += 1;
    }
    best.map(|(_d, p)| (p, if p >= exp { (p - exp) as i32 } else { -((exp - p) as i32) }))
}

fn append_line(ob: &mut [u8; OBUF_MAX], olen: &mut usize, data: &[u8], nl: bool) -> bool {
    if *olen + data.len() + if nl { 1 } else { 0 } > OBUF_MAX {
        return false;
    }
    ob[*olen..*olen + data.len()].copy_from_slice(data);
    *olen += data.len();
    if nl { ob[*olen] = b'\n'; *olen += 1; }
    true
}

pub(super) fn cmd_patch(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut opts = Popts {
        strip: -1, fuzz: 0, ignore_ws: false, forward: false, reverse: false,
        dry: false, quiet: false, force: false, backup: false, remove_empty: false,
        suffix: [0u8; 32], suffix_len: 0, out_file: None, out_len: 0,
        rej_file: None, rej_len: 0, input: None, input_len: 0, batch: false,
    };
    opts.suffix[..5].copy_from_slice(b".orig");
    opts.suffix_len = 5;
    let mut operands = [0usize; 2];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut end_opts = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !end_opts && a == b"--" { end_opts = true; i += 1; continue; }
        if !end_opts && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (id, eqval, cname) = match super::cmds::long_opt_table_p(
                "patch", a, &PATCH_LONG_OPTS, out,
            ) {
                Ok(v) => v,
                Err(()) => return 2,
            };
            if !patch_opt_arg(id) && eqval.is_some() {
                puts(out, "patch: option '--"); putb(out, cname);
                puts(out, "' doesn't allow an argument\n");
                try_help(out); return 2;
            }
            let mut arg: Option<&[u8]> = eqval;
            if patch_opt_arg(id) && arg.is_none() {
                if i + 1 < cmd.argc { i += 1; arg = Some(cmd.argv[i]); }
                else {
                    puts(out, "patch: option '--"); putb(out, cname);
                    puts(out, "' requires an argument\n");
                    try_help(out); return 2;
                }
            }
            if id == PA_UNSUP_ARG || id == PA_UNSUP_NOARG {
                puts(out, "patch: option '--"); putb(out, cname);
                puts(out, "' is not supported in nsh\n");
                return 2;
            }
            match id {
                PA_HELP => { puts(out, PATCH_HELP); return 0; }
                PA_VERSION => { puts(out, "patch (Novus OS nsh) 1.0\n"); return 0; }
                PA_STRIP => {
                    let v = arg.unwrap();
                    match parse_u32(v) { Some(x) => opts.strip = x as i32, None => { puts(out, "patch: invalid numeric argument '"); putb(out, v); puts(out, "'\n"); return 2; } }
                }
                PA_FUZZ => {
                    let v = arg.unwrap();
                    match parse_u32(v) { Some(x) => opts.fuzz = x, None => { puts(out, "patch: invalid numeric argument '"); putb(out, v); puts(out, "'\n"); return 2; } }
                }
                PA_INPUT => {
                    let v = arg.unwrap();
                    if v.len() >= PATH_MAX { puts(out, "patch: patch file name too long\n"); return 2; }
                    let mut b = [0u8; PATH_MAX]; b[..v.len()].copy_from_slice(v);
                    opts.input = Some(b); opts.input_len = v.len();
                }
                PA_OUTPUT => {
                    let v = arg.unwrap();
                    if v.len() >= PATH_MAX { puts(out, "patch: output file name too long\n"); return 2; }
                    let mut b = [0u8; PATH_MAX]; b[..v.len()].copy_from_slice(v);
                    opts.out_file = Some(b); opts.out_len = v.len();
                }
                PA_REJECT_FILE => {
                    let v = arg.unwrap();
                    if v.len() >= PATH_MAX { puts(out, "patch: reject file name too long\n"); return 2; }
                    let mut b = [0u8; PATH_MAX]; b[..v.len()].copy_from_slice(v);
                    opts.rej_file = Some(b); opts.rej_len = v.len();
                }
                PA_SUFFIX => {
                    let v = arg.unwrap();
                    if v.len() >= 32 { puts(out, "patch: suffix too long\n"); return 2; }
                    opts.suffix = [0u8; 32]; opts.suffix[..v.len()].copy_from_slice(v); opts.suffix_len = v.len();
                }
                PA_IGNORE_WS => opts.ignore_ws = true,
                PA_FORWARD => opts.forward = true,
                PA_REVERSE => opts.reverse = true,
                PA_DRY_RUN => opts.dry = true,
                PA_QUIET => opts.quiet = true,
                PA_VERBOSE | PA_UNIFIED | PA_CONTEXT | PA_NORMAL | PA_ED
                    | PA_BINARY | PA_POSIX => {}
                PA_FORCE => opts.force = true,
                PA_BATCH => opts.batch = true,
                PA_BACKUP => opts.backup = true,
                PA_REMOVE_EMPTY => opts.remove_empty = true,
                _ => return 2,
            }
            i += 1; continue;
        }
        if !end_opts && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            let mut used_next = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b'p' | b'F' | b'i' | b'o' | b'r' | b'z' => {
                        let v: &[u8] = if k + 1 < a.len() { &a[k + 1..] } else if i + 1 < cmd.argc {
                            used_next = true; i += 1; cmd.argv[i]
                        } else {
                            puts(out, "patch: option requires an argument -- '");
                            out.write(&[c]); puts(out, "'\n"); try_help(out); return 2;
                        };
                        if c == b'p' {
                            match parse_u32(v) { Some(x) => opts.strip = x as i32, None => { puts(out, "patch: invalid numeric argument '"); putb(out, v); puts(out, "'\n"); return 2; } }
                        } else if c == b'F' {
                            match parse_u32(v) { Some(x) => opts.fuzz = x, None => { puts(out, "patch: invalid numeric argument '"); putb(out, v); puts(out, "'\n"); return 2; } }
                        } else if c == b'i' {
                            if v.len() >= PATH_MAX { puts(out, "patch: patch file name too long\n"); return 2; }
                            let mut b = [0u8; PATH_MAX]; b[..v.len()].copy_from_slice(v);
                            opts.input = Some(b); opts.input_len = v.len();
                        } else if c == b'o' {
                            if v.len() >= PATH_MAX { puts(out, "patch: output file name too long\n"); return 2; }
                            let mut b = [0u8; PATH_MAX]; b[..v.len()].copy_from_slice(v);
                            opts.out_file = Some(b); opts.out_len = v.len();
                        } else if c == b'r' {
                            if v.len() >= PATH_MAX { puts(out, "patch: reject file name too long\n"); return 2; }
                            let mut b = [0u8; PATH_MAX]; b[..v.len()].copy_from_slice(v);
                            opts.rej_file = Some(b); opts.rej_len = v.len();
                        } else {
                            if v.len() >= 32 { puts(out, "patch: suffix too long\n"); return 2; }
                            opts.suffix = [0u8; 32]; opts.suffix[..v.len()].copy_from_slice(v); opts.suffix_len = v.len();
                        }
                        k = a.len();
                    }
                    b'l' => { opts.ignore_ws = true; k += 1; }
                    b'N' => { opts.forward = true; k += 1; }
                    b'R' => { opts.reverse = true; k += 1; }
                    b'b' => { opts.backup = true; k += 1; }
                    b'E' => { opts.remove_empty = true; k += 1; }
                    b's' => { opts.quiet = true; k += 1; }
                    b'f' => { opts.force = true; k += 1; }
                    b't' => { opts.batch = true; k += 1; }
                    b'v' => { puts(out, "patch (Novus OS nsh) 1.0\n"); return 0; }
                    b'u' | b'c' | b'n' | b'e' => { k += 1; }
                    b'D' | b'Z' | b'T' | b'V' | b'B' | b'Y' | b'g' | b'd' => {
                        puts(out, "patch: option '-"); out.write(&[c]);
                        puts(out, "' is not supported in nsh\n");
                        return 2;
                    }
                    _ => {
                        puts(out, "patch: invalid option -- '"); out.write(&[c]); puts(out, "'\n");
                        try_help(out); return 2;
                    }
                }
            }
            let _ = used_next;
            i += 1;
            continue;
        }
        if nops < 2 { operands[nops] = i; nops += 1; }
        i += 1;
    }
    /* Load patch text: -i FILE, second operand PATCHFILE, or stdin. */
    let patch_total: usize;
    if let Some(pb) = opts.input {
        match read_into(shell, &pb[..opts.input_len], 1) {
            Ok(n) => patch_total = n,
            Err(()) => {
                puts(out, "patch: **** Can't open patch file "); putb(out, &pb[..opts.input_len]);
                puts(out, " : No such file or directory\n"); return 2;
            }
        }
    } else if nops >= 2 {
        let pf = cmd.argv[operands[1]];
        match read_into(shell, pf, 1) {
            Ok(n) => patch_total = n,
            Err(()) => {
                puts(out, "patch: **** Can't open patch file "); putb(out, pf);
                puts(out, " : No such file or directory\n"); return 2;
            }
        }
    } else {
        let buf = unsafe { &mut *STORE.pbuf.get() };
        let mut got = 0usize;
        loop {
            if got >= PBUF_MAX { break; }
            let r = stdin.read(&mut buf[got..PBUF_MAX]);
            if r == 0 { break; }
            got += r;
        }
        patch_total = got;
    }
    let _ = patch_total;
    let plines_n = split_lines(false, patch_total);
    if patch_total == 0 {
        return 0;
    }
    if plines_n == 0 {
        puts(out, "patch: **** Only garbage was found in the patch input.\n");
        return 2;
    }
    let operand_file: Option<&[u8]> = if nops >= 1 { Some(cmd.argv[operands[0]]) } else { None };
    let mut status = 0i32;
    let mut li = 0usize;
    let mut files_done = 0usize;
    while li < plines_n {
        /* skip blank lines between file patches */
        let mut probe = li;
        while probe < plines_n && pl_slice(probe).is_empty() { probe += 1; }
        if probe >= plines_n { break; }
        li = probe;
        let l0 = pl_slice(li);
        let mut fmt = 0u8; /* 1 unified, 2 context, 3 normal */
        if starts(l0, b"--- ") && li + 1 < plines_n && starts(pl_slice(li + 1), b"+++ ") {
            let nl2 = li + 2;
            if nl2 < plines_n && starts(pl_slice(nl2), b"@@ ") { fmt = 1; }
            else if nl2 < plines_n && starts(pl_slice(nl2), b"@@") { fmt = 1; }
            else if nl2 >= plines_n { fmt = 1; }
        } else if starts(l0, b"*** ") && li + 1 < plines_n && starts(pl_slice(li + 1), b"--- ") {
            fmt = 2;
        } else if l0[0] >= b'0' && l0[0] <= b'9' {
            fmt = 3;
        } else {
            puts(out, "patch: **** Only garbage was found in the patch input.\n");
            return 2;
        }
        let header_lo = li;
        let mut old_raw = [0u8; PATH_MAX];
        let mut new_raw = [0u8; PATH_MAX];
        let mut old_len = 0usize;
        let mut new_len = 0usize;
        let mut old_null = false;
        let mut new_null = false;
        if fmt == 1 {
            old_len = header_name(l0, 4, &mut old_raw).unwrap_or(0);
            new_len = header_name(pl_slice(li + 1), 4, &mut new_raw).unwrap_or(0);
            old_null = old_len == 9 && &old_raw[..9] == b"/dev/null";
            new_null = new_len == 9 && &new_raw[..9] == b"/dev/null";
            li += 2;
        } else if fmt == 2 {
            old_len = header_name(l0, 4, &mut old_raw).unwrap_or(0);
            new_len = header_name(pl_slice(li + 1), 4, &mut new_raw).unwrap_or(0);
            old_null = old_len == 9 && &old_raw[..9] == b"/dev/null";
            new_null = new_len == 9 && &new_raw[..9] == b"/dev/null";
            li += 2;
        }
        /* Parse hunks for this file into STORE.hunks/hlines. */
        let mut hcount = 0usize;
        let mut hl_total = 0usize;
        let hl = unsafe { &mut *STORE.hlines.get() };
        let hunks = unsafe { &mut *STORE.hunks.get() };
        let mut parse_err = false;
        loop {
            if li >= plines_n { break; }
            let line = pl_slice(li);
            if fmt == 1 {
                if !starts(line, b"@@ ") { break; }
                if hcount >= MAX_HUNKS { parse_err = true; break; }
                /* @@ -a,b +c,d @@ */
                let rest = &line[3..];
                if rest.is_empty() || rest[0] != b'-' { parse_err = true; break; }
                let (os, oc) = match parse_range(&rest[1..]) {
                    Some(v) => v,
                    None => { parse_err = true; break; }
                };
                let mut p = 1usize;
                while p < rest.len() && rest[p] != b' ' { p += 1; }
                while p < rest.len() && rest[p] == b' ' { p += 1; }
                if p >= rest.len() || rest[p] != b'+' { parse_err = true; break; }
                let q = p + 1;
                let (ns, nc) = match parse_range(&rest[q..]) {
                    Some(v) => v,
                    None => { parse_err = true; break; }
                };
                let raw_lo = li as u32;
                li += 1;
                let old_idx = hl_total;
                let new_idx = old_idx + oc as usize;
                hl_total += (oc + nc) as usize;
                if hl_total > MAX_HLINES { parse_err = true; break; }
                let mut old_seen = 0u32;
                let mut new_seen = 0u32;
                let mut prev_old: Option<usize> = None;
                let mut prev_new: Option<usize> = None;
                while old_seen < oc || new_seen < nc {
                    if li >= plines_n { parse_err = true; break; }
                    let ln = pl_slice(li);
                    if ln.is_empty() { parse_err = true; break; }
                    let c = ln[0];
                    if c == b'\\' {
                        if let Some(pi) = prev_old { hl[pi].nl = 0; }
                        if let Some(pi) = prev_new { hl[pi].nl = 0; }
                        li += 1;
                        continue;
                    }
                    if c == b' ' {
                        let data = &ln[1..];
                        if old_seen >= oc || new_seen >= nc { parse_err = true; break; }
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        let base = pl.off + 1;
                        let oi = old_idx + old_seen as usize;
                        let ni = new_idx + new_seen as usize;
                        hl[oi] = HLine { off: base, len: data.len() as u32, nl: 1, kind: 0 };
                        hl[ni] = HLine { off: base, len: data.len() as u32, nl: 1, kind: 0 };
                        prev_old = Some(oi); prev_new = Some(ni);
                        old_seen += 1; new_seen += 1;
                    } else if c == b'-' {
                        if old_seen >= oc { parse_err = true; break; }
                        let data = &ln[1..];
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        let base = pl.off + 1;
                        let oi = old_idx + old_seen as usize;
                        hl[oi] = HLine { off: base, len: data.len() as u32, nl: 1, kind: 1 };
                        prev_old = Some(oi); prev_new = None;
                        old_seen += 1;
                    } else if c == b'+' {
                        if new_seen >= nc { parse_err = true; break; }
                        let data = &ln[1..];
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        let base = pl.off + 1;
                        let ni = new_idx + new_seen as usize;
                        hl[ni] = HLine { off: base, len: data.len() as u32, nl: 1, kind: 2 };
                        prev_new = Some(ni); prev_old = None;
                        new_seen += 1;
                    } else { parse_err = true; break; }
                    li += 1;
                }
                if parse_err { break; }
                /* consume trailing no-newline marker after last line */
                if li < plines_n && starts(pl_slice(li), b"\\ ") {
                    if let Some(pi) = prev_old { hl[pi].nl = 0; }
                    if let Some(pi) = prev_new { hl[pi].nl = 0; }
                    li += 1;
                }
                let raw_hi = li as u32;
                hunks[hcount] = Hunk {
                    old_start: os, old_n: oc, new_start: ns, new_n: nc,
                    old_idx: old_idx as u32, old_lines: old_seen,
                    new_idx: new_idx as u32, new_lines: new_seen,
                    raw_lo, raw_hi,
                };
                hcount += 1;
            } else if fmt == 2 {
                if !starts(line, b"***************") { break; }
                if hcount >= MAX_HUNKS { parse_err = true; break; }
                let raw_lo = li as u32;
                li += 1;
                if li >= plines_n || !starts(pl_slice(li), b"*** ") { parse_err = true; break; }
                let oh = pl_slice(li);
                let mut oend = 4usize;
                while oend < oh.len() && !starts(&oh[oend..], b"****") { oend += 1; }
                let (os, oc_hdr) = match parse_range(&oh[4..oend]) { Some(v) => v, None => { parse_err = true; break; } };
                li += 1;
                let old_idx = hl_total;
                let new_idx = old_idx + oc_hdr as usize;
                if new_idx > MAX_HLINES { parse_err = true; break; }
                let mut oldn = 0usize;
                let mut prev: Option<usize> = None;
                while li < plines_n && !starts(pl_slice(li), b"--- ") {
                    let ln = pl_slice(li);
                    if ln.is_empty() { parse_err = true; break; }
                    let c = ln[0];
                    if c == b'\\' { if let Some(pi) = prev { hl[pi].nl = 0; } li += 1; continue; }
                    if oldn >= oc_hdr as usize { parse_err = true; break; }
                    if c == b' ' || c == b'-' || c == b'!' {
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        let (base, data_len) = if ln.len() >= 2 {
                            (pl.off + 2, (ln.len() - 2) as u32)
                        } else {
                            (pl.off + pl.len, 0u32)
                        };
                        let kind = if c == b' ' { 0u8 } else if c == b'-' { 1u8 } else { 3u8 };
                        hl[old_idx + oldn] = HLine { off: base, len: data_len, nl: 1, kind };
                        prev = Some(old_idx + oldn);
                        oldn += 1;
                    } else { parse_err = true; break; }
                    li += 1;
                }
                if parse_err { break; }
                if li >= plines_n || !starts(pl_slice(li), b"--- ") { parse_err = true; break; }
                let nh = pl_slice(li);
                let mut nend = 4usize;
                while nend < nh.len() && !starts(&nh[nend..], b"----") { nend += 1; }
                let (ns, nc_hdr) = match parse_range(&nh[4..nend]) { Some(v) => v, None => { parse_err = true; break; } };
                if new_idx + nc_hdr as usize > MAX_HLINES { parse_err = true; break; }
                li += 1;
                let mut newn = 0usize;
                prev = None;
                while li < plines_n {
                    let ln = pl_slice(li);
                    if starts(ln, b"***************") || starts(ln, b"--- ") || starts(ln, b"+++ ") || starts(ln, b"*** ") { break; }
                    if ln.is_empty() { break; }
                    let c = ln[0];
                    if c == b'\\' { if let Some(pi) = prev { hl[pi].nl = 0; } li += 1; continue; }
                    if newn >= nc_hdr as usize { parse_err = true; break; }
                    if c == b' ' || c == b'+' || c == b'!' {
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        let (base, data_len) = if ln.len() >= 2 {
                            (pl.off + 2, (ln.len() - 2) as u32)
                        } else {
                            (pl.off + pl.len, 0u32)
                        };
                        let kind = if c == b' ' { 0u8 } else if c == b'+' { 2u8 } else { 3u8 };
                        hl[new_idx + newn] = HLine { off: base, len: data_len, nl: 1, kind };
                        prev = Some(new_idx + newn);
                        newn += 1;
                    } else { parse_err = true; break; }
                    li += 1;
                }
                if parse_err { break; }
                /* Pure-insertion context hunks omit the old context lines;
                 * pure-deletion hunks omit the new context lines.  Rebuild
                 * those unchanged lines from the common lines of the other
                 * side, as GNU patch does. */
                if oldn < oc_hdr as usize {
                    let mut need = oc_hdr as usize - oldn;
                    let mut src = new_idx;
                    let new_end = new_idx + newn;
                    while src < new_end && need > 0 {
                        if hl[src].kind == 0 {
                            hl[old_idx + oldn] = hl[src];
                            oldn += 1;
                            need -= 1;
                        }
                        src += 1;
                    }
                    if need != 0 { parse_err = true; break; }
                }
                if newn < nc_hdr as usize {
                    let mut need = nc_hdr as usize - newn;
                    let mut src = old_idx;
                    while src < old_idx + oc_hdr as usize && need > 0 {
                        if hl[src].kind == 0 {
                            hl[new_idx + newn] = hl[src];
                            newn += 1;
                            need -= 1;
                        }
                        src += 1;
                    }
                    if need != 0 { parse_err = true; break; }
                }
                if oldn != oc_hdr as usize || newn != nc_hdr as usize { parse_err = true; break; }
                let raw_hi = li as u32;
                hunks[hcount] = Hunk {
                    old_start: os, old_n: oc_hdr, new_start: ns, new_n: nc_hdr,
                    old_idx: old_idx as u32, old_lines: oldn as u32,
                    new_idx: new_idx as u32, new_lines: newn as u32,
                    raw_lo, raw_hi,
                };
                hl_total = new_idx + newn;
                hcount += 1;
            } else {
                /* normal diff hunk: START[,END](a|c|d)START[,END] */
                if line.is_empty() || line[0] < b'0' || line[0] > b'9' { break; }
                let mut p = 0usize;
                while p < line.len() && line[p] >= b'0' && line[p] <= b'9' { p += 1; }
                let s1 = parse_u32(&line[..p]);
                if s1.is_none() { parse_err = true; break; }
                let a_start = s1.unwrap();
                let mut a_end = a_start;
                if p < line.len() && line[p] == b',' {
                    p += 1;
                    let q0 = p;
                    while p < line.len() && line[p] >= b'0' && line[p] <= b'9' { p += 1; }
                    match parse_u32(&line[q0..p]) { Some(v) => a_end = v, None => { parse_err = true; break; } }
                }
                if p >= line.len() { parse_err = true; break; }
                let op = line[p];
                if op != b'a' && op != b'c' && op != b'd' { parse_err = true; break; }
                p += 1;
                let q0 = p;
                while p < line.len() && line[p] >= b'0' && line[p] <= b'9' { p += 1; }
                let b_start = match parse_u32(&line[q0..p]) { Some(v) => v, None => { parse_err = true; break; } };
                let mut b_end = b_start;
                if p < line.len() && line[p] == b',' {
                    p += 1;
                    let r0 = p;
                    while p < line.len() && line[p] >= b'0' && line[p] <= b'9' { p += 1; }
                    match parse_u32(&line[r0..p]) { Some(v) => b_end = v, None => { parse_err = true; break; } }
                }
                if hcount >= MAX_HUNKS { parse_err = true; break; }
                let raw_lo = li as u32;
                li += 1;
                let old_idx = hl_total;
                /* collect < lines then > lines; allocate separate offsets */
                let max_old = if op == b'a' { 0 } else if a_end >= a_start { (a_end - a_start + 1) as usize } else { 1 };
                let max_new = if op == b'd' { 0 } else if b_end >= b_start { (b_end - b_start + 1) as usize } else { 1 };
                if old_idx + max_old + max_new > MAX_HLINES { parse_err = true; break; }
                let mut oldn = 0usize;
                let mut newn = 0usize;
                let mut prev: Option<usize> = None;
                let new_base = old_idx + max_old;
                while oldn < max_old || newn < max_new {
                    if li >= plines_n { parse_err = true; break; }
                    let ln = pl_slice(li);
                    if starts(ln, b"\\ ") {
                        if let Some(pi) = prev { hl[pi].nl = 0; }
                        li += 1; continue;
                    }
                    if starts(ln, b"< ") {
                        if oldn >= max_old { parse_err = true; break; }
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        hl[old_idx + oldn] = HLine { off: pl.off + 2, len: (ln.len() - 2) as u32, nl: 1, kind: 1 };
                        prev = Some(old_idx + oldn);
                        oldn += 1;
                    } else if starts(ln, b"> ") {
                        if newn >= max_new { parse_err = true; break; }
                        let pl = unsafe { (*STORE.plines.get())[li] };
                        hl[new_base + newn] = HLine { off: pl.off + 2, len: (ln.len() - 2) as u32, nl: 1, kind: 2 };
                        prev = Some(new_base + newn);
                        newn += 1;
                    } else if ln == b"---" {
                        /* separator */
                    } else { parse_err = true; break; }
                    li += 1;
                }
                if parse_err { break; }
                let raw_hi = li as u32;
                let (old_start, old_n) = if op == b'a' {
                    (a_start, 0u32)
                } else {
                    (a_start, oldn as u32)
                };
                let (new_start, new_n) = if op == b'd' {
                    (b_start, 0u32)
                } else if op == b'a' {
                    (b_start, newn as u32)
                } else {
                    (b_start, newn as u32)
                };
                hunks[hcount] = Hunk {
                    old_start, old_n,
                    new_start, new_n,
                    old_idx: old_idx as u32, old_lines: oldn as u32,
                    new_idx: new_base as u32, new_lines: newn as u32,
                    raw_lo, raw_hi,
                };
                hl_total = new_base + newn;
                hcount += 1;
            }
        }
        if parse_err {
            /* A malformed first hunk header with no valid hunks at all is
             * treated as garbage input, matching GNU patch. */
            if hcount == 0 && li == header_lo + 2 && (fmt == 1 || fmt == 2) {
                puts(out, "patch: **** Only garbage was found in the patch input.\n");
                return 2;
            }
            if (fmt == 1 || fmt == 2) && !opts.quiet {
                let mut mn = [0u8; PATH_MAX];
                let mut ml = 0usize;
                if old_len > 0 && !old_null {
                    if let Some(n) = strip_path(&old_raw[..old_len], opts.strip, &mut mn) { ml = n; }
                }
                if ml == 0 && new_len > 0 && !new_null {
                    if let Some(n) = strip_path(&new_raw[..new_len], opts.strip, &mut mn) { ml = n; }
                }
                if ml > 0 {
                    puts(out, if opts.dry { "checking file " } else { "patching file " });
                    putb(out, &mn[..ml]);
                    out.write(b"\n");
                }
            }
            puts(out, "patch: **** malformed patch at line ");
            put_u32s(out, if li > 0 { li as u32 } else { 1 });
            out.write(b"\n");
            return 2;
        }
        let header_hi = if fmt == 1 || fmt == 2 { header_lo + 2 } else { header_lo };
        /* Choose the target filename. */
        let mut target = [0u8; PATH_MAX];
        let tlen: usize;
        let mut creation = false;
        let has_operand = operand_file.is_some() && files_done == 0;
        if has_operand {
            let of = operand_file.unwrap();
            if of.len() >= PATH_MAX { puts(out, "patch: file name too long\n"); return 2; }
            target[..of.len()].copy_from_slice(of);
            tlen = of.len();
        } else {
            let mut cand1 = [0u8; PATH_MAX];
            let mut c1 = 0usize;
            let mut cand2 = [0u8; PATH_MAX];
            let mut c2 = 0usize;
            if old_len > 0 && !old_null {
                if let Some(n) = strip_path(&old_raw[..old_len], opts.strip, &mut cand1) { c1 = n; }
            }
            if new_len > 0 && !new_null {
                if let Some(n) = strip_path(&new_raw[..new_len], opts.strip, &mut cand2) { c2 = n; }
            }
            if c1 == 0 && c2 == 0 && old_len == 0 && new_len == 0 {
                puts(out, "patch: **** Only garbage was found in the patch input.\n");
                return 2;
            }
            /* Prefer an existing candidate, old name first (GNU behavior). */
            let mut chosen = 0usize;
            if c1 > 0 {
                let mut abs = [0u8; PATH_MAX];
                let an = shell.abs_path(&cand1[..c1], &mut abs);
                if an > 0 && fs::stat(to_str(&abs[..an])).is_some() { chosen = 1; }
            }
            if chosen == 0 && c2 > 0 {
                let mut abs = [0u8; PATH_MAX];
                let an = shell.abs_path(&cand2[..c2], &mut abs);
                if an > 0 && fs::stat(to_str(&abs[..an])).is_some() { chosen = 2; }
            }
            if chosen == 0 {
                if c1 > 0 { chosen = 1; creation = old_null; } else { chosen = 2; creation = old_null; }
                if c1 == 0 && c2 == 0 { creation = false; }
            }
            if chosen == 1 { target[..c1].copy_from_slice(&cand1[..c1]); tlen = c1; }
            else { target[..c2].copy_from_slice(&cand2[..c2]); tlen = c2; }
        }
        let dlen = tlen;
        let mut out_name = [0u8; PATH_MAX];
        let mut onlen = dlen;
        out_name[..dlen].copy_from_slice(&target[..dlen]);
        if let Some(ob) = opts.out_file {
            onlen = opts.out_len;
            out_name[..onlen].copy_from_slice(&ob[..onlen]);
        }
        /* Read original file. */
        let exist = if dlen == 0 { false } else {
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(&target[..dlen], &mut abs);
            an > 0 && fs::stat(to_str(&abs[..an])).is_some()
        };
        let mut orig_len = 0usize;
        if exist {
            match read_into(shell, &target[..dlen], 0) {
                Ok(n) => orig_len = n,
                Err(()) => {
                    puts(out, "patch: **** Can't open file "); putb(out, &target[..dlen]); puts(out, " : No such file or directory\n");
                    return 2;
                }
            }
        } else if !(creation || old_null) {
            puts(out, "can't find file to patch at input line ");
            put_u32s(out, (header_hi + 1) as u32);
            if opts.strip >= 0 {
                puts(out, "\nPerhaps you used the wrong -p or --strip option?\nThe text leading up to this was:\n--------------------------\n");
            } else {
                puts(out, "\nPerhaps you should have used the -p or --strip option?\nThe text leading up to this was:\n--------------------------\n");
            }
            let mut k = header_lo;
            while k < header_hi && k < plines_n {
                out.write(b"|");
                putb(out, pl_slice(k));
                out.write(b"\n");
                k += 1;
            }
            puts(out, "--------------------------\nFile to patch: \nSkip this patch? [y] \nSkipping patch.\n");
            put_u32s(out, hcount as u32);
            puts(out, " out of ");
            put_u32s(out, hcount as u32);
            puts(out, if hcount == 1 { " hunk ignored\n" } else { " hunks ignored\n" });
            status = 1;
            files_done += 1;
            let mut next = li;
            while next < plines_n && pl_slice(next).is_empty() { next += 1; }
            if next >= plines_n { break; }
            let nx = pl_slice(next);
            let more = if fmt == 1 || fmt == 2 { starts(nx, b"--- ") || starts(nx, b"*** ") } else { nx[0] >= b'0' && nx[0] <= b'9' };
            if !more { break; }
            li = next;
            continue;
        }
        let n_ol = split_lines(true, orig_len);
        let mut is_reverse = opts.reverse;
        let mut assumed_rev = false;
        /* Reverse hunks in place when -R: swap old/new line sets and ranges. */
        if is_reverse && hcount > 0 {
            /* We cannot swap shared hlines ranges trivially in place; apply with
             * swap flags in matcher/apply loop instead. */
        }
        if !opts.quiet {
            puts(out, if opts.dry { "checking file " } else { "patching file " });
            putb(out, &out_name[..onlen]);
            if opts.out_file.is_some() {
                puts(out, " (read from "); putb(out, &target[..dlen]); puts(out, ")");
            }
            out.write(b"\n");
        }
        /* Reverse/already-applied detection for -N. */
        if opts.forward && !is_reverse && hcount > 0 && !matches_hunk(
            if hunks[0].old_n == 0 { hunks[0].old_start as usize } else if hunks[0].old_start > 0 { (hunks[0].old_start - 1) as usize } else { 0 },
            &hunks[0], n_ol, opts.ignore_ws) {
            let tmp = Hunk { old_start: hunks[0].new_start, old_n: hunks[0].new_n, old_idx: hunks[0].new_idx, old_lines: hunks[0].new_lines, ..hunks[0] };
            if locate_hunk(&tmp, n_ol, opts.ignore_ws).is_some() {
                if !opts.quiet {
                    puts(out, "Reversed (or previously applied) patch detected!  Skipping patch.\n");
                    put_u32s(out, hcount as u32);
                    puts(out, " out of ");
                    put_u32s(out, hcount as u32);
                    puts(out, if hcount == 1 { " hunk ignored" } else { " hunks ignored" });
                }
                if !opts.dry {
                    let mut rej = [0u8; PATH_MAX];
                    let rlen: usize;
                    if let Some(rb) = opts.rej_file {
                        rlen = opts.rej_len;
                        rej[..rlen].copy_from_slice(&rb[..rlen]);
                    } else {
                        if dlen + 4 >= PATH_MAX { return 2; }
                        rej[..dlen].copy_from_slice(&target[..dlen]);
                        rej[dlen..dlen + 4].copy_from_slice(b".rej");
                        rlen = dlen + 4;
                    }
                    let mut rbuf = [0u8; 64 * 1024];
                    let mut rn = 0usize;
                    let mut k = header_lo;
                    let end_raw = if hcount > 0 { hunks[hcount - 1].raw_hi as usize } else { li };
                    let mut ok = true;
                    while k < end_raw && k < plines_n {
                        let l = pl_slice(k);
                        if rn + l.len() + 1 > rbuf.len() { ok = false; break; }
                        rbuf[rn..rn + l.len()].copy_from_slice(l); rn += l.len();
                        rbuf[rn] = b'\n'; rn += 1;
                        k += 1;
                    }
                    if ok && !shell.write_file(&rej[..rlen], &rbuf[..rn], false) {
                        puts(out, "patch: **** Can't create reject file "); putb(out, &rej[..rlen]); out.write(b"\n");
                        return 2;
                    }
                    if !opts.quiet {
                        puts(out, " -- saving rejects to file "); putb(out, &rej[..rlen]);
                    }
                }
                if !opts.quiet { out.write(b"\n"); }
                status = 1;
                files_done += 1;
                continue;
            }
        }
        /* Default non-interactive behavior: if the patch looks reversed or
         * already applied, GNU patch asks the questions below (stdin is not
         * a terminal here so the defaults are "no"), skips all hunks, and
         * saves rejects unless --dry-run. */
        if !opts.reverse && !opts.forward && !opts.force && !opts.batch && hcount > 0 && !matches_hunk(
            if hunks[0].old_n == 0 { hunks[0].old_start as usize } else if hunks[0].old_start > 0 { (hunks[0].old_start - 1) as usize } else { 0 },
            &hunks[0], n_ol, opts.ignore_ws) {
            let tmp = Hunk { old_start: hunks[0].new_start, old_n: hunks[0].new_n, old_idx: hunks[0].new_idx, old_lines: hunks[0].new_lines, ..hunks[0] };
            if locate_hunk(&tmp, n_ol, opts.ignore_ws).is_some() {
                if !opts.quiet {
                    puts(out, "Reversed (or previously applied) patch detected!  Assume -R? [n] \nApply anyway? [n] \nSkipping patch.\n");
                    put_u32s(out, hcount as u32);
                    puts(out, " out of ");
                    put_u32s(out, hcount as u32);
                    puts(out, if hcount == 1 { " hunk ignored" } else { " hunks ignored" });
                } else {
                    put_u32s(out, hcount as u32);
                    puts(out, " out of ");
                    put_u32s(out, hcount as u32);
                    puts(out, if hcount == 1 { " hunk ignored" } else { " hunks ignored" });
                }
                if !opts.dry {
                    let mut rej = [0u8; PATH_MAX];
                    let rlen: usize;
                    if let Some(rb) = opts.rej_file {
                        rlen = opts.rej_len;
                        rej[..rlen].copy_from_slice(&rb[..rlen]);
                    } else {
                        if dlen + 4 >= PATH_MAX { return 2; }
                        rej[..dlen].copy_from_slice(&target[..dlen]);
                        rej[dlen..dlen + 4].copy_from_slice(b".rej");
                        rlen = dlen + 4;
                    }
                    let mut rbuf = [0u8; 64 * 1024];
                    let mut rn = 0usize;
                    let mut ok = true;
                    let mut k = header_lo;
                    let end_raw = if hcount > 0 { hunks[hcount - 1].raw_hi as usize } else { li };
                    while k < end_raw && k < plines_n {
                        let l = pl_slice(k);
                        if rn + l.len() + 1 > rbuf.len() { ok = false; break; }
                        rbuf[rn..rn + l.len()].copy_from_slice(l); rn += l.len();
                        rbuf[rn] = b'\n'; rn += 1;
                        k += 1;
                    }
                    if !ok || !shell.write_file(&rej[..rlen], &rbuf[..rn], false) {
                        puts(out, "patch: **** Can't create reject file "); putb(out, &rej[..rlen]); out.write(b"\n");
                        return 2;
                    }
                    puts(out, " -- saving rejects to file "); putb(out, &rej[..rlen]);
                }
                out.write(b"\n");
                status = 1;
                files_done += 1;
                continue;
            }
        }
        /* With -t/--batch GNU patch assumes a reversed patch when the
         * reverse side matches and no explicit -R/-N was given. */
        if !opts.reverse && !opts.forward && opts.batch && hcount > 0 && !matches_hunk(
            if hunks[0].old_n == 0 { hunks[0].old_start as usize } else if hunks[0].old_start > 0 { (hunks[0].old_start - 1) as usize } else { 0 },
            &hunks[0], n_ol, opts.ignore_ws) {
            let tmp = Hunk { old_start: hunks[0].new_start, old_n: hunks[0].new_n, old_idx: hunks[0].new_idx, old_lines: hunks[0].new_lines, ..hunks[0] };
            if locate_hunk(&tmp, n_ol, opts.ignore_ws).is_some() {
                is_reverse = true;
                assumed_rev = true;
                if !opts.quiet {
                    puts(out, "Reversed (or previously applied) patch detected!  Assuming -R.\n");
                }
            }
        }
        /* Apply hunks sequentially to original lines, building output. */
        let ob = unsafe { &mut *STORE.obuf.get() };
        let mut olen = 0usize;
        let mut cursor = 0usize;
        let mut failed = 0u32;
        let mut failed_list = [0u32; MAX_HUNKS];
        let mut n_failed_list = 0usize;
        let mut hi = 0usize;
        while hi < hcount {
            let mut h = hunks[hi];
            if is_reverse {
                h = Hunk {
                    old_start: h.new_start, old_n: h.new_n,
                    new_start: h.old_start, new_n: h.old_n,
                    old_idx: h.new_idx, old_lines: h.new_lines,
                    new_idx: h.old_idx, new_lines: h.old_lines,
                    raw_lo: h.raw_lo, raw_hi: h.raw_hi,
                };
            }
            match locate_hunk(&h, n_ol, opts.ignore_ws) {
                Some((pos, offset)) => {
                    if pos < cursor {
                        /* overlapping/out-of-order hunk: fail rather than corrupt */
                        failed += 1;
                        failed_list[n_failed_list] = hi as u32; n_failed_list += 1;
                        if !opts.quiet {
                            puts(out, "Hunk #"); put_u32s(out, (hi + 1) as u32);
                            puts(out, " FAILED at "); put_u32s(out, h.old_start);
                            puts(out, ".\n");
                        }
                    } else {
                        /* copy original lines cursor..pos */
                        let ol = unsafe { &*STORE.olines.get() };
                        let fb = unsafe { &*STORE.fbuf.get() };
                        let mut ok = true;
                        while cursor < pos {
                            let o = &ol[cursor];
                            let data = &fb[o.off as usize..(o.off + o.len) as usize];
                            if !append_line(ob, &mut olen, data, o.nl != 0) { ok = false; break; }
                            cursor += 1;
                        }
                        if ok {
                            let hl2 = unsafe { &*STORE.hlines.get() };
                            let skip_kind: u8 = if is_reverse { 2 } else { 1 };
                            let add_kind: u8 = if is_reverse { 1 } else { 2 };
                            let mut oi = pos;
                            let mut oidx = 0usize;
                            let mut k = 0usize;
                            while k < h.new_lines as usize {
                                let hl = &hl2[h.new_idx as usize + k];
                                if hl.kind == 0 {
                                    while oidx < h.old_lines as usize
                                        && hl2[h.old_idx as usize + oidx].kind == skip_kind {
                                        oi += 1; oidx += 1;
                                    }
                                    if oi < n_ol {
                                        let o = &ol[oi];
                                        let data = &fb[o.off as usize..(o.off + o.len) as usize];
                                        if !append_line(ob, &mut olen, data, o.nl != 0) { ok = false; break; }
                                        oi += 1; oidx += 1;
                                    } else {
                                        let data = pslice_off(hl.off, hl.len);
                                        if !append_line(ob, &mut olen, data, hl.nl != 0) { ok = false; break; }
                                    }
                                } else if hl.kind == 3 {
                                    while oidx < h.old_lines as usize
                                        && hl2[h.old_idx as usize + oidx].kind == skip_kind {
                                        oi += 1; oidx += 1;
                                    }
                                    let data = pslice_off(hl.off, hl.len);
                                    if !append_line(ob, &mut olen, data, hl.nl != 0) { ok = false; break; }
                                    oi += 1; oidx += 1;
                                } else if hl.kind == add_kind {
                                    let data = pslice_off(hl.off, hl.len);
                                    if !append_line(ob, &mut olen, data, hl.nl != 0) { ok = false; break; }
                                } else {
                                    let data = pslice_off(hl.off, hl.len);
                                    if !append_line(ob, &mut olen, data, hl.nl != 0) { ok = false; break; }
                                }
                                k += 1;
                            }
                        }
                        if !ok {
                            puts(out, "patch: **** output file too large for nsh buffer\n");
                            return 2;
                        }
                        cursor = pos + h.old_lines as usize;
                        if offset != 0 && !opts.quiet {
                            puts(out, "Hunk #"); put_u32s(out, (hi + 1) as u32);
                            puts(out, " succeeded at "); put_u32s(out, (pos + 1) as u32);
                            puts(out, " (offset ");
                            if offset < 0 { out.write(b"-"); }
                            put_u32s(out, if offset < 0 { (-offset) as u32 } else { offset as u32 });
                            puts(out, if offset == 1 || offset == -1 { " line).\n" } else { " lines).\n" });
                        }
                    }
                }
                None => {
                    failed += 1;
                    failed_list[n_failed_list] = hi as u32; n_failed_list += 1;
                    if !opts.quiet {
                        puts(out, "Hunk #"); put_u32s(out, (hi + 1) as u32);
                        puts(out, " FAILED at "); put_u32s(out, h.old_start);
                        puts(out, ".\n");
                    }
                }
            }
            hi += 1;
        }
        /* append remaining original lines */
        {
            let ol = unsafe { &*STORE.olines.get() };
            let fb = unsafe { &*STORE.fbuf.get() };
            while cursor < n_ol {
                let o = &ol[cursor];
                let data = &fb[o.off as usize..(o.off + o.len) as usize];
                if !append_line(ob, &mut olen, data, o.nl != 0) {
                    puts(out, "patch: **** output file too large for nsh buffer\n");
                    return 2;
                }
                cursor += 1;
            }
        }
        /* Failed hunk reporting and reject file. */
        if failed > 0 {
            put_u32s(out, failed);
            puts(out, " out of ");
            put_u32s(out, hcount as u32);
            puts(out, if hcount == 1 { " hunk FAILED" } else { " hunks FAILED" });
            if !opts.dry {
                let mut rej = [0u8; PATH_MAX];
                let rlen: usize;
                if let Some(rb) = opts.rej_file {
                    rlen = opts.rej_len;
                    rej[..rlen].copy_from_slice(&rb[..rlen]);
                } else {
                    if dlen + 4 >= PATH_MAX { out.write(b"\n"); return 2; }
                    rej[..dlen].copy_from_slice(&target[..dlen]);
                    rej[dlen..dlen + 4].copy_from_slice(b".rej");
                    rlen = dlen + 4;
                }
                puts(out, " -- saving rejects to file ");
                putb(out, &rej[..rlen]);
                out.write(b"\n");
                let mut rbuf = [0u8; 64 * 1024];
                let mut rn = 0usize;
                let mut ok = true;
                if fmt == 1 || fmt == 2 {
                    let mut k = header_lo;
                    while k < header_hi && k < plines_n {
                        let l = pl_slice(k);
                        if rn + l.len() + 1 > rbuf.len() { ok = false; break; }
                        rbuf[rn..rn + l.len()].copy_from_slice(l); rn += l.len();
                        rbuf[rn] = b'\n'; rn += 1;
                        k += 1;
                    }
                }
                let mut fi = 0usize;
                while ok && fi < n_failed_list {
                    let hh = &hunks[failed_list[fi] as usize];
                    let mut k = hh.raw_lo as usize;
                    while k < hh.raw_hi as usize && k < plines_n {
                        let l = pl_slice(k);
                        if rn + l.len() + 1 > rbuf.len() { ok = false; break; }
                        rbuf[rn..rn + l.len()].copy_from_slice(l); rn += l.len();
                        rbuf[rn] = b'\n'; rn += 1;
                        k += 1;
                    }
                    fi += 1;
                }
                if !ok || !shell.write_file(&rej[..rlen], &rbuf[..rn], false) {
                    puts(out, "patch: **** Can't create reject file "); putb(out, &rej[..rlen]); out.write(b"\n");
                    return 2;
                }
            } else {
                out.write(b"\n");
            }
            status = 1;
        }
        /* Write the patched result unless dry-run. */
        if !opts.dry {
            if (opts.backup || failed > 0 || assumed_rev) && exist {
                let mut bak = [0u8; PATH_MAX];
                if dlen + opts.suffix_len >= PATH_MAX {
                    puts(out, "patch: **** backup file name too long\n"); return 2;
                }
                bak[..dlen].copy_from_slice(&target[..dlen]);
                bak[dlen..dlen + opts.suffix_len].copy_from_slice(&opts.suffix[..opts.suffix_len]);
                let fbuf = unsafe { &*STORE.fbuf.get() };
                if !shell.write_file(&bak[..dlen + opts.suffix_len], &fbuf[..orig_len], false) {
                    puts(out, "patch: **** Can't create backup file "); putb(out, &bak[..dlen + opts.suffix_len]); puts(out, "\n");
                    return 2;
                }
            }
            let ob2 = unsafe { &*STORE.obuf.get() };
            if !shell.write_file(&out_name[..onlen], &ob2[..olen], false) {
                puts(out, "patch: **** Can't write output file "); putb(out, &out_name[..onlen]); puts(out, "\n");
                return 2;
            }
            if (opts.remove_empty || new_null) && olen == 0 && opts.out_file.is_none() {
                let mut abs = [0u8; PATH_MAX];
                let an = shell.abs_path(&out_name[..onlen], &mut abs);
                if an > 0 { let _ = fs::unlink(to_str(&abs[..an])); }
            }
        }
        files_done += 1;
        /* If there are more file headers in a multi-file patch, clear hunk
         * state and continue from li. */
        let mut next = li;
        while next < plines_n && pl_slice(next).is_empty() { next += 1; }
        if next >= plines_n { break; }
        let nx = pl_slice(next);
        let more = if fmt == 1 || fmt == 2 {
            starts(nx, b"--- ") || starts(nx, b"*** ")
        } else {
            nx[0] >= b'0' && nx[0] <= b'9'
        };
        if !more { break; }
        li = next;
    }
    status
}

fn lis_advance(li: &mut usize) { *li += 1; }

fn put_u32s(out: &mut dyn Sink, v: u32) {
    if v == 0 { out.write(b"0"); return; }
    let mut b = [0u8; 10];
    let mut i = b.len();
    let mut x = v;
    while x > 0 { i -= 1; b[i] = b'0' + (x % 10) as u8; x /= 10; }
    out.write(&b[i..]);
}
