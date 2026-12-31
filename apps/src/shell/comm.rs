//! `comm`: compare two sorted files line by line.
//!
//! nsh had no `comm` builtin, so the standard
//! `comm -12 sorted1 sorted2` set-intersection pipeline failed with
//! "comm: command not found". Lines are scanned with `lseek` and compared a
//! chunk at a time, so input line length is not capped by a fixed buffer.
//! Columns are the lines unique to FILE1, unique to FILE2 and common to both;
//! `-1`, `-2` and `-3` suppress them, `--output-delimiter=STR` changes the
//! column separator (TAB by default), `--total` appends the count summary and
//! `--check-order` / `--nocheck-order` select whether an out-of-order input
//! is diagnosed as GNU comm does. One operand may be `-` for standard input.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX, SPILL_RAM};
use crate::fs;

const COMM_TRY: &[u8] = b"Try 'comm --help' for more information.\n";
const COMM_HELP_USAGE: &[u8] = b"Usage: comm [OPTION]... FILE1 FILE2\nCompare sorted files FILE1 and FILE2 line by line.\n\nWhen FILE1 or FILE2 (not both) is -, read standard input.\n\nWith no options, produce three-column output.  Column one contains\nlines unique to FILE1, column two contains lines unique to FILE2,\nand column three contains lines common to both files.\n\n  -1              suppress column 1 (lines unique to FILE1)\n  -2              suppress column 2 (lines unique to FILE2)\n  -3              suppress column 3 (lines that appear in both files)\n\n  --check-order     check that the input is correctly sorted, even\n                      if all input lines are pairable\n  --nocheck-order   do not check that the input is correctly sorted\n  --output-delimiter=STR  separate columns with STR\n  --total           output a summary\n  -z, --zero-terminated    line delimiter is NUL, not newline\n      --help     display this help and exit\n      --version  output version information and exit\n\nNote, comparisons honor the rules specified by 'LC_COLLATE'.\n\nExamples:\n  comm -12 file1 file2  Print only lines present in both file1 and file2.\n  comm -3 file1 file2  Print lines in file1 not in file2, and vice versa.\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/comm>\nor available locally via: info '(coreutils) comm invocation'\n";
const SCAN_BUF: usize = fs::IO_MAX;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

/// Read-only byte source: an in-memory slice (stdin buffer) or an open file.
enum Source<'a> {
    Mem(&'a [u8]),
    Fd(u64),
}

impl<'a> Source<'a> {
    fn read_at(&self, off: u64, buf: &mut [u8]) -> i64 {
        match self {
            Source::Mem(data) => {
                if off >= data.len() as u64 {
                    return 0;
                }
                let at = off as usize;
                let n = buf.len().min(data.len() - at);
                buf[..n].copy_from_slice(&data[at..at + n]);
                n as i64
            }
            Source::Fd(fd) => {
                if fs::lseek(*fd, off as i64, fs::SEEK_SET) < 0 {
                    return -1;
                }
                fs::read(*fd, buf)
            }
        }
    }
}

/// Position and bounds of one line. `len` excludes the newline; `nl` says
/// whether the newline was present. `pos == len == 0 && !nl && !valid` is
/// treated as EOF; `valid` distinguishes an empty final line at EOF from no
/// line at all.
#[derive(Clone, Copy)]
struct Line {
    pos: u64,
    len: u64,
    nl: bool,
    valid: bool,
}

impl Line {
    fn empty() -> Line {
        Line { pos: 0, len: 0, nl: false, valid: false }
    }
}

/// Advance `line` to the next line starting at `line.pos + line.len + nl`.
/// Returns Ok(true) when a line was found, Ok(false) at EOF, Err(()) on a
/// read or seek failure.
fn advance(src: &Source<'_>, line: &mut Line, term: u8) -> Result<bool, ()> {
    let start = if line.valid {
        line.pos.saturating_add(line.len).saturating_add(if line.nl { 1 } else { 0 })
    } else {
        line.pos
    };
    let mut buf = [0u8; SCAN_BUF];
    let mut off: u64 = 0;
    loop {
        let r = src.read_at(start.saturating_add(off), &mut buf);
        if r < 0 {
            return Err(());
        }
        if r == 0 {
            if off == 0 {
                line.valid = false;
                return Ok(false);
            }
            *line = Line { pos: start, len: off, nl: false, valid: true };
            return Ok(true);
        }
        let n = r as usize;
        for k in 0..n {
            if buf[k] == term {
                *line = Line {
                    pos: start,
                    len: off + k as u64,
                    nl: true,
                    valid: true,
                };
                return Ok(true);
            }
        }
        off += n as u64;
    }
}

fn byte_at(src: &Source<'_>, at: u64) -> Result<u8, ()> {
    let mut b = [0u8; 1];
    if src.read_at(at, &mut b) != 1 {
        return Err(());
    }
    Ok(b[0])
}

/// Compare the bytes of two lines, ignoring the final newline. Returns -1, 0
/// or 1.
fn compare_lines(a_src: &Source<'_>, a: &Line, b_src: &Source<'_>, b: &Line)
                   -> Result<i32, ()>
{
    let n = if a.len < b.len { a.len } else { b.len };
    let mut ca = [0u8; 64];
    let mut cb = [0u8; 64];
    let mut off: u64 = 0;
    while off < n {
        let want = if n - off < 64 { (n - off) as usize } else { 64 };
        let ra = a_src.read_at(a.pos + off, &mut ca[..want]);
        let rb = b_src.read_at(b.pos + off, &mut cb[..want]);
        if ra != want as i64 || rb != want as i64 {
            return Err(());
        }
        for k in 0..want {
            if ca[k] != cb[k] {
                return Ok(if ca[k] < cb[k] { -1 } else { 1 });
            }
        }
        off += want as u64;
    }
    if a.len != b.len {
        return Ok(if a.len < b.len { -1 } else { 1 });
    }
    /* A missing final newline does not make an otherwise identical line
     * different, matching GNU comm (it compares the line contents). */
    Ok(0)
}

/// Emit a line's bytes followed by a newline, in device-sized chunks.
fn emit_line(src: &Source<'_>, line: &Line, term: u8, out: &mut dyn Sink) -> Result<(), ()> {
    let mut buf = [0u8; SCAN_BUF];
    let mut off: u64 = 0;
    while off < line.len {
        let want = if line.len - off < SCAN_BUF as u64 {
            (line.len - off) as usize
        } else {
            SCAN_BUF
        };
        if src.read_at(line.pos + off, &mut buf[..want]) != want as i64 {
            return Err(());
        }
        out.write(&buf[..want]);
        off += want as u64;
    }
    out.write(&[term]);
    Ok(())
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    let mut d = [0u8; 20];
    let mut n = 0usize;
    if v == 0 {
        out.write(b"0");
        return;
    }
    while v > 0 {
        d[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    let mut rev = [0u8; 20];
    for k in 0..n {
        rev[k] = d[n - 1 - k];
    }
    out.write(&rev[..n]);
}

#[derive(Clone, Copy)]
struct CommOpts<'a> {
    show1: bool,
    show2: bool,
    show3: bool,
    total: bool,
    /* 0 = default (warn only after an unpairable line), 1 = --check-order
       (fatal), 2 = --nocheck-order. */
    order_mode: u8,
    delim_set: bool,
    /* Raw --output-delimiter argument.  There is no fixed length cap: the
       option argument is a slice of the command line and stays alive for
       the whole command.  An empty argument encodes one NUL byte for line
       indentation (and no byte on the --total line), matching GNU comm. */
    delim: &'a [u8],
    /* Input line and output record terminator: newline, or NUL with -z. */
    term: u8,
}

impl<'a> CommOpts<'a> {
    fn new() -> CommOpts<'a> {
        CommOpts {
            show1: true,
            show2: true,
            show3: true,
            total: false,
            order_mode: 0,
            delim_set: false,
            delim: b"\t",
            term: b'\n',
        }
    }

    fn emit_delim(&self, out: &mut dyn Sink) {
        if self.delim.is_empty() {
            out.write(&[0]);
        } else {
            out.write(self.delim);
        }
    }

    fn emit_total_delim(&self, out: &mut dyn Sink) {
        out.write(self.delim);
    }

    /* GNU comm writes one delimiter for every earlier column that is
     * displayed: column 2 is indented once when column 1 is on, and column 3
     * twice when both 1 and 2 are on (so --output-delimiter=: gives "::b"). */
    fn emit_indent_before_second(&self, out: &mut dyn Sink) {
        if self.show1 {
            self.emit_delim(out);
        }
    }

    fn emit_indent_before_third(&self, out: &mut dyn Sink) {
        if self.show1 {
            self.emit_delim(out);
        }
        if self.show2 {
            self.emit_delim(out);
        }
    }
}

fn set_delim<'a>(o: &mut CommOpts<'a>, arg: &'a [u8]) {
    /* GNU comm copies --output-delimiter bytes literally (no backslash
       escape decoding); an empty argument selects a single NUL byte for
       line indentation but an empty string on the --total line. */
    o.delim = arg;
}

/* Long option names in getopt_long lookup order.  Every entry is uniquely
   identifiable by any non-empty prefix (no two names share a prefix). */
const LONG_OPTS: [&[u8]; 7] = [
    b"check-order", b"nocheck-order", b"output-delimiter", b"total",
    b"zero-terminated", b"help", b"version",
];

fn resolve_long(name: &[u8]) -> (Option<usize>, usize) {
    let mut exact: Option<usize> = None;
    let mut found: Option<usize> = None;
    let mut count = 0usize;
    let mut k = 0usize;
    while k < LONG_OPTS.len() {
        let m = LONG_OPTS[k];
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = Some(k);
            } else if found.is_none() {
                found = Some(k);
            }
        }
        k += 1;
    }
    if let Some(e) = exact {
        (Some(e), 1)
    } else if count == 1 {
        (found, 1)
    } else {
        (None, count)
    }
}

fn opt_error(out: &mut dyn Sink, msg1: &[u8], name: &[u8], msg2: &[u8]) -> i32 {
    puts(out, "comm: ");
    out.write(msg1);
    out.write(name);
    out.write(msg2);
    out.write(COMM_TRY);
    1
}

/* Track previous, current line per side and diagnose out-of-order input as
 * GNU comm does.  In the default mode the check is armed only after an
 * unpairable line has been seen, is a non-fatal warning once per file, and
 * an EOF re-check catches a disorder that happened before the arming line.
 * Explicit --check-order makes the first disorder fatal. */
struct OrderState {
    seen_unpairable: bool,
    issued: [bool; 2],
    fatal: bool,
}

impl OrderState {
    fn new() -> OrderState {
        OrderState { seen_unpairable: false, issued: [false, false], fatal: false }
    }
}

fn check_pair(
    src: &Source<'_>,
    prev: &Line,
    cur: &Line,
    file_no: u8,
    o: &CommOpts,
    st: &mut OrderState,
    out: &mut dyn Sink,
) -> bool {
    if !prev.valid || !cur.valid || o.order_mode == 2 {
        return true;
    }
    if o.order_mode == 0 && !st.seen_unpairable {
        return true;
    }
    let slot = (file_no - 1) as usize;
    if st.issued[slot] {
        return true;
    }
    match compare_lines(src, prev, src, cur) {
        Ok(v) if v > 0 => {
            puts(out, "comm: file ");
            put_u64(out, file_no as u64);
            puts(out, " is not in sorted order\n");
            st.issued[slot] = true;
            if o.order_mode == 1 {
                st.fatal = true;
                return false;
            }
            true
        }
        Ok(_) => true,
        Err(()) => {
            puts(out, "comm: read error\n");
            false
        }
    }
}

struct Side<'a> {
    src: Source<'a>,
    cur: Line,
    prev: Line,
    prevprev: Line,
    file_no: u8,
}

impl<'a> Side<'a> {
    fn new(src: Source<'a>, file_no: u8) -> Side<'a> {
        Side { src, cur: Line::empty(), prev: Line::empty(), prevprev: Line::empty(), file_no }
    }

    fn next(&mut self, o: &CommOpts, st: &mut OrderState, out: &mut dyn Sink) -> i32 {
        /* 1 = have line, 0 = EOF, -1 = read error, -2 = fatal disorder. */
        if self.cur.valid {
            self.prevprev = self.prev;
            self.prev = self.cur;
        }
        match advance(&self.src, &mut self.cur, o.term) {
            Ok(true) => {
                if !check_pair(&self.src, &self.prev, &self.cur, self.file_no, o, st, out) {
                    return if st.fatal { -2 } else { -1 };
                }
                1
            }
            Ok(false) => {
                /* At EOF, re-check the two lines before it: an unpairable
                   line may have armed the check after they were read. */
                if !check_pair(&self.src, &self.prevprev, &self.prev, self.file_no, o, st, out) {
                    return if st.fatal { -2 } else { -1 };
                }
                0
            }
            Err(()) => {
                puts(out, "comm: read error\n");
                -1
            }
        }
    }
}

fn open_side<'a>(
    shell: &mut Shell,
    arg: &'a [u8],
    stdin: &mut Stdin,
    spill: &'a mut [u8; SPILL_RAM],
    owned_fd: &mut Option<u64>,
    out: &mut dyn Sink,
) -> Result<Source<'a>, i32> {
    if arg == b"-" {
        if let Some(fd) = stdin.fd() {
            return Ok(Source::Fd(fd));
        }
        let mut n = 0usize;
        while n < spill.len() {
            let r = stdin.read(&mut spill[n..]);
            if r == 0 {
                break;
            }
            n += r;
        }
        return Ok(Source::Mem(&spill[..n]));
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(arg, &mut abs);
    if n == 0 {
        puts(out, "comm: bad path\n");
        return Err(1);
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            puts(out, "comm: ");
            putb(out, arg);
            puts(out, ": Is a directory\n");
            return Err(1);
        }
        None => {
            puts(out, "comm: ");
            putb(out, arg);
            puts(out, ": No such file or directory\n");
            return Err(1);
        }
        Some(_) => {}
    }
    match fs::open(ap, false) {
        Some(fd) => {
            *owned_fd = Some(fd);
            Ok(Source::Fd(fd))
        }
        None => {
            puts(out, "comm: ");
            putb(out, arg);
            puts(out, ": cannot open\n");
            Err(1)
        }
    }
}

pub(super) fn cmd_comm(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = CommOpts::new();
    let mut operands: [&[u8]; 2] = [b""; 2];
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
            let name = if let Some(e) = eq_at { &body[..e] } else { body };
            let val = eq_at.map(|e| &body[e + 1..]);
            let (resolved, matches) = resolve_long(name);
            let which = match resolved {
                Some(w) => w,
                None => {
                    if matches > 1 {
                        puts(out, "comm: option '");
                        putb(out, a);
                        puts(out, "' is ambiguous; possibilities:");
                        for &m in LONG_OPTS.iter() {
                            if name.len() <= m.len() && &m[..name.len()] == name {
                                puts(out, " '--");
                                putb(out, m);
                                puts(out, "'");
                            }
                        }
                        puts(out, "\n");
                    } else {
                        puts(out, "comm: unrecognized option '--");
                        putb(out, body);
                        puts(out, "'\n");
                    }
                    out.write(COMM_TRY);
                    return 1;
                }
            };
            let canon = LONG_OPTS[which];
            match which {
                2 => {
                    /* --output-delimiter */
                    let v = if let Some(v) = val {
                        v
                    } else if i + 1 < cmd.argc {
                        i += 1;
                        cmd.argv[i]
                    } else {
                        return opt_error(out, b"option '--", canon, b"' requires an argument\n");
                    };
                    if o.delim_set && o.delim != v {
                        puts(out, "comm: multiple output delimiters specified\n");
                        return 1;
                    }
                    set_delim(&mut o, v);
                    o.delim_set = true;
                }
                5 => {
                    if val.is_some() {
                        return opt_error(out, b"option '--", canon, b"' doesn't allow an argument\n");
                    }
                    out.write(COMM_HELP_USAGE);
                    return 0;
                }
                6 => {
                    if val.is_some() {
                        return opt_error(out, b"option '--", canon, b"' doesn't allow an argument\n");
                    }
                    puts(out, "comm (Novus OS nsh) 1.0\n");
                    return 0;
                }
                _ => {
                    if val.is_some() {
                        return opt_error(out, b"option '--", canon, b"' doesn't allow an argument\n");
                    }
                    if which == 3 {
                        o.total = true;
                    } else if which == 0 {
                        o.order_mode = 1;
                    } else if which == 1 {
                        o.order_mode = 2;
                    } else {
                        o.term = 0;
                    }
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            while k < a.len() {
                match a[k] {
                    b'1' => o.show1 = false,
                    b'2' => o.show2 = false,
                    b'3' => o.show3 = false,
                    b'z' => o.term = 0,
                    c => {
                        puts(out, "comm: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        out.write(COMM_TRY);
                        return 1;
                    }
                }
                k += 1;
            }
            i += 1;
            continue;
        }
        if nops >= 2 {
            puts(out, "comm: extra operand '");
            putb(out, a);
            puts(out, "'\n");
            out.write(COMM_TRY);
            return 1;
        }
        operands[nops] = a;
        nops += 1;
        i += 1;
    }
    if nops < 2 {
        if nops == 1 {
            puts(out, "comm: missing operand after '");
            putb(out, operands[0]);
            puts(out, "'\n");
        } else {
            puts(out, "comm: missing operand\n");
        }
        out.write(COMM_TRY);
        return 1;
    }
    if operands[0] == b"-" && operands[1] == b"-" {
        puts(out, "comm: both files cannot be standard input\n");
        return 1;
    }

    let mut spill0 = [0u8; SPILL_RAM];
    let mut spill1 = [0u8; SPILL_RAM];
    let mut fd0: Option<u64> = None;
    let mut fd1: Option<u64> = None;

    let src0 = match open_side(shell, operands[0], stdin, &mut spill0, &mut fd0, out) {
        Ok(s) => s,
        Err(rc) => return rc,
    };
    let src1 = match open_side(shell, operands[1], stdin, &mut spill1, &mut fd1, out) {
        Ok(s) => s,
        Err(rc) => {
            if let Some(fd) = fd0 {
                fs::close(fd);
            }
            return rc;
        }
    };
    let mut a = Side::new(src0, 1);
    let mut b = Side::new(src1, 2);
    let mut st = OrderState::new();
    let mut c1: u64 = 0;
    let mut c2: u64 = 0;
    let mut c3: u64 = 0;
    let mut rc = 0i32;

    let mut ra = a.next(&o, &mut st, out);
    let mut rb = if ra < 0 { -1 } else { b.next(&o, &mut st, out) };

    while ra > 0 && rb > 0 {
        let ord = match compare_lines(&a.src, &a.cur, &b.src, &b.cur) {
            Ok(v) => v,
            Err(()) => {
                puts(out, "comm: read error\n");
                rc = 1;
                break;
            }
        };
        if ord < 0 {
            st.seen_unpairable = true;
            c1 += 1;
            if o.show1 {
                if emit_line(&a.src, &a.cur, o.term, out).is_err() {
                    puts(out, "comm: read error\n");
                    rc = 1;
                    break;
                }
            }
            ra = a.next(&o, &mut st, out);
            if ra < 0 {
                rc = 1;
                break;
            }
        } else if ord > 0 {
            st.seen_unpairable = true;
            c2 += 1;
            if o.show2 {
                o.emit_indent_before_second(out);
                if emit_line(&b.src, &b.cur, o.term, out).is_err() {
                    puts(out, "comm: read error\n");
                    rc = 1;
                    break;
                }
            }
            rb = b.next(&o, &mut st, out);
            if rb < 0 {
                rc = 1;
                break;
            }
        } else {
            c3 += 1;
            if o.show3 {
                o.emit_indent_before_third(out);
                if emit_line(&a.src, &a.cur, o.term, out).is_err() {
                    puts(out, "comm: read error\n");
                    rc = 1;
                    break;
                }
            }
            ra = a.next(&o, &mut st, out);
            if ra < 0 {
                rc = 1;
                break;
            }
            /* Both current lines were consumed by the common match. */
            rb = b.next(&o, &mut st, out);
            if rb < 0 {
                rc = 1;
                break;
            }
        }
    }
    while rc == 0 && ra > 0 {
        st.seen_unpairable = true;
        c1 += 1;
        if o.show1 && emit_line(&a.src, &a.cur, o.term, out).is_err() {
            puts(out, "comm: read error\n");
            rc = 1;
            break;
        }
        ra = a.next(&o, &mut st, out);
        if ra < 0 {
            rc = 1;
        }
    }
    while rc == 0 && rb > 0 {
        st.seen_unpairable = true;
        c2 += 1;
        if o.show2 {
            o.emit_indent_before_second(out);
            if emit_line(&b.src, &b.cur, o.term, out).is_err() {
                puts(out, "comm: read error\n");
                rc = 1;
                break;
            }
        }
        rb = b.next(&o, &mut st, out);
        if rb < 0 {
            rc = 1;
        }
    }
    if rc == 0 && o.total {
        /* GNU comm --total always prints all three counts, even when a
         * column is suppressed; every field is followed by the delimiter. */
        put_u64(out, c1);
        o.emit_total_delim(out);
        put_u64(out, c2);
        o.emit_total_delim(out);
        put_u64(out, c3);
        o.emit_total_delim(out);
        puts(out, "total");
        out.write(&[o.term]);
    }
    if st.fatal {
        rc = 1;
    } else if rc == 0 && (st.issued[0] || st.issued[1]) {
        puts(out, "comm: input is not in sorted order\n");
        rc = 1;
    }
    if let Some(fd) = fd0 {
        fs::close(fd);
    }
    if let Some(fd) = fd1 {
        fs::close(fd);
    }
    rc
}
