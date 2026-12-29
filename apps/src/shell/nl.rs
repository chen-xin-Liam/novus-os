//! `nl`: number lines of files (or standard input).
//!
//! nsh had no `nl`, so `nl -ba file`, `cmd | nl -w3 -s': '` and the usual
//! logical-page section delimiters (`\:\:\:` header, `\:\:` body, `\:` footer)
//! all failed with "command not found". Input is processed as a byte stream:
//! only a short probe at the start of each line is buffered (enough to test
//! the delimiter and emptiness), so arbitrarily long lines pass through
//! without a fixed line buffer.
//!
//! Supported options mirror the everyday GNU set: `-b/-h/-f` styles `a`, `t`,
//! `n` and `pBRE`; `-d` two-character section delimiter; `-i` increment; `-l`
//! blank line group size; `-n` formats `ln`, `rn`, `rz`; `-p` keep numbering
//! across logical pages; `-s` separator; `-v` starting number and `-w` field
//! width. The `pBRE` style reuses the shell's allocator-free BRE engine from
//! `sed.rs` and buffers one physical line (up to `LINE_MAX`) for matching.

use super::sed::{compile_re, re_is_match, ReProg};
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;

const PAT_CAP: usize = 512;
const LINE_MAX: usize = 64 * 1024;

/* Three compiled patterns (body/header/footer) and one line buffer for the
 * `pBRE` style. nsh is single-threaded and executes one builtin at a time. */
struct NlStore {
    re: UnsafeCell<[ReProg; 3]>,
    line: UnsafeCell<[u8; LINE_MAX]>,
}
unsafe impl Sync for NlStore {}
static NL: NlStore = NlStore {
    re: UnsafeCell::new([ReProg::blank(false); 3]),
    line: UnsafeCell::new([0u8; LINE_MAX]),
};

fn re_ptr(i: usize) -> *mut ReProg {
    unsafe { (NL.re.get() as *mut ReProg).add(i) }
}
fn line_ptr() -> *mut u8 {
    NL.line.get() as *mut u8
}

const NL_TRY: &[u8] = b"Try 'nl --help' for more information.\n";
const NL_HELP: &[u8] = b"Usage: nl [OPTION]... [FILE]...\nWrite each FILE to standard output, with line numbers added.\n\nWith no FILE, or when FILE is -, read standard input.\n\nMandatory arguments to long options are mandatory for short options too.\n  -b, --body-numbering=STYLE      use STYLE for numbering body lines\n  -d, --section-delimiter=CC      use CC for logical page delimiters\n  -f, --footer-numbering=STYLE    use STYLE for numbering footer lines\n  -h, --header-numbering=STYLE    use STYLE for numbering header lines\n  -i, --line-increment=NUMBER     line number increment at each line\n  -l, --join-blank-lines=NUMBER   group of NUMBER empty lines counted as one\n  -n, --number-format=FORMAT      insert line numbers according to FORMAT\n  -p, --no-renumber               do not reset line numbers for each section\n  -s, --number-separator=STRING   add STRING after (possible) line number\n  -v, --starting-line-number=NUMBER  first line number for each section\n  -w, --number-width=NUMBER       use NUMBER columns for line numbers\n      --help     display this help and exit\n      --version  output version information and exit\n\nDefault options are: -bt -d'\\:' -fn -hn -i1 -l1 -n'rn' -s<TAB> -v1 -w6\n\nCC are two delimiter characters used to construct logical page delimiters;\na missing second character implies ':'.\n\nSTYLE is one of:\n\n  a      number all lines\n  t      number only nonempty lines\n  n      number no lines\n  pBRE   number only lines that contain a match for the basic regular\n         expression, BRE\n\nFORMAT is one of:\n\n  ln     left justified, no leading zeros\n  rn     right justified, no leading zeros\n  rz     right justified, leading zeros\n\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/nl>\nor available locally via: info '(coreutils) nl invocation'\n";

/* GNU nl long option table order (used for ambiguous-prefix diagnostics). */
const NL_LONG: &[(&[u8], u8, bool)] = &[
    (b"header-numbering", b'h', true),
    (b"body-numbering", b'b', true),
    (b"footer-numbering", b'f', true),
    (b"starting-line-number", b'v', true),
    (b"line-increment", b'i', true),
    (b"no-renumber", b'p', false),
    (b"join-blank-lines", b'l', true),
    (b"number-separator", b's', true),
    (b"number-width", b'w', true),
    (b"number-format", b'n', true),
    (b"section-delimiter", b'd', true),
    (b"help", b'?', false),
    (b"version", b'V', false),
];

const MAX_SECTION_DELIM: usize = 64;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

#[derive(Clone, Copy, PartialEq)]
enum Fmt {
    Left,
    Right,
    Zero,
}

struct Opts {
    body: u8,
    header: u8,
    footer: u8,
    delim: [u8; MAX_SECTION_DELIM],
    dlen: usize,
    inc: i64,
    join: usize,
    fmt: Fmt,
    no_renumber: bool,
    sep: [u8; 32],
    sep_len: usize,
    start: i64,
    width: usize,
    pat: [[u8; PAT_CAP]; 3],
    plen: [usize; 3],
    pat_always: [bool; 3],
}

impl Opts {
    fn new() -> Opts {
        let mut o = Opts {
            body: b't',
            header: b'n',
            footer: b'n',
            delim: [0u8; MAX_SECTION_DELIM],
            dlen: 2,
            inc: 1,
            join: 1,
            fmt: Fmt::Right,
            no_renumber: false,
            sep: [0u8; 32],
            sep_len: 1,
            start: 1,
            width: 6,
            pat: [[0u8; PAT_CAP]; 3],
            plen: [0; 3],
            pat_always: [false; 3],
        };
        o.delim[0] = b'\\';
        o.delim[1] = b':';
        o.sep[0] = b'\t';
        o
    }

    fn has_p(&self) -> bool {
        self.body == b'p' || self.header == b'p' || self.footer == b'p'
    }
}

/* Parse a signed decimal integer without overflowing. */
fn parse_i64(v: &[u8]) -> Option<i64> {
    if v.is_empty() {
        return None;
    }
    let (neg, digits) = if v[0] == b'-' {
        (true, &v[1..])
    } else if v[0] == b'+' {
        (false, &v[1..])
    } else {
        (false, v)
    };
    if digits.is_empty() {
        return None;
    }
    let mut n: i64 = 0;
    for &c in digits {
        if !(b'0'..=b'9').contains(&c) {
            return None;
        }
        n = n.checked_mul(10)?.checked_add((c - b'0') as i64)?;
    }
    Some(if neg { -n } else { n })
}

/// 0 = ok, 1 = usage error (prints Try 'nl --help'), 2 = fatal plain error.
fn set_style(o: &mut Opts, which: u8, v: &[u8], out: &mut dyn Sink) -> u8 {
    let idx = match which {
        b'b' => 0usize,
        b'h' => 1,
        _ => 2,
    };
    if !v.is_empty() && v[0] == b'p' {
        /* GNU nl `pBRE`: number lines matching the basic regular expression
         * after the leading `p`.  A bare `p` has an empty regex, which
         * matches every line (including blank ones). */
        let pat = &v[1..];
        if pat.len() > PAT_CAP {
            puts(out, "nl: Invalid regular expression\n");
            return 2;
        }
        o.pat[idx][..pat.len()].copy_from_slice(pat);
        o.plen[idx] = pat.len();
        o.pat_always[idx] = pat.is_empty();
        if !pat.is_empty() {
            if compile_re(pat, false, false, re_ptr(idx)).is_err() {
                puts(out, "nl: Invalid regular expression\n");
                return 2;
            }
        }
        match idx {
            0 => o.body = b'p',
            1 => o.header = b'p',
            _ => o.footer = b'p',
        }
        return 0;
    }
    /* GNU nl inspects only the first byte of the a/t/n styles; trailing
     * characters are accepted and ignored (`-b aZ` behaves like `-b a`). */
    if !v.is_empty() && (v[0] == b'a' || v[0] == b't' || v[0] == b'n') {
        match which {
            b'b' => o.body = v[0],
            b'h' => o.header = v[0],
            _ => o.footer = v[0],
        }
        return 0;
    }
    puts(out, "nl: invalid ");
    match which {
        b'b' => puts(out, "body numbering style: '"),
        b'h' => puts(out, "header numbering style: '"),
        _ => puts(out, "footer numbering style: '"),
    }
    putb(out, v);
    puts(out, "'\n");
    1
}

fn set_fmt(o: &mut Opts, v: &[u8], out: &mut dyn Sink) -> u8 {
    if v == b"ln" {
        o.fmt = Fmt::Left;
    } else if v == b"rn" {
        o.fmt = Fmt::Right;
    } else if v == b"rz" {
        o.fmt = Fmt::Zero;
    } else {
        puts(out, "nl: invalid line numbering format: '");
        putb(out, v);
        puts(out, "'\n");
        return 1;
    }
    0
}

fn num_field_name(which: u8) -> &'static str {
    match which {
        b'i' => "invalid line number increment",
        b'v' => "invalid starting line number",
        b'l' => "invalid line number of blank lines",
        _ => "invalid line number field width",
    }
}

fn set_num(o: &mut Opts, which: u8, v: &[u8], out: &mut dyn Sink) -> u8 {
    let parsed = parse_i64(v);
    if parsed.is_none() {
        puts(out, "nl: ");
        puts(out, num_field_name(which));
        puts(out, ": '");
        putb(out, v);
        puts(out, "'");
        /* Syntactically valid digits that overflow get GNU's range suffix;
           non-numeric text does not. */
        let mut k = 0usize;
        if k < v.len() && (v[k] == b'-' || v[k] == b'+') {
            k += 1;
        }
        let digits = k < v.len() && v[k..].iter().all(|c| c.is_ascii_digit());
        if digits {
            puts(out, ": Numerical result out of range");
        }
        puts(out, "\n");
        return 2;
    }
    let n = parsed.unwrap();
    match which {
        b'i' => {
            if n <= 0 {
                puts(out, "nl: invalid line number increment: '");
                putb(out, v);
                puts(out, "': Numerical result out of range\n");
                return 2;
            }
            o.inc = n;
        }
        b'v' => o.start = n,
        b'l' => {
            if n <= 0 {
                puts(out, "nl: invalid line number of blank lines: '");
                putb(out, v);
                puts(out, "': Numerical result out of range\n");
                return 2;
            }
            o.join = n as usize;
        }
        _ => {
            if n <= 0 {
                puts(out, "nl: invalid line number field width: '");
                putb(out, v);
                puts(out, "': Numerical result out of range\n");
                return 2;
            }
            o.width = n as usize;
        }
    }
    0
}

fn set_sep(o: &mut Opts, v: &[u8]) {
    let n = v.len().min(o.sep.len());
    o.sep[..n].copy_from_slice(&v[..n]);
    o.sep_len = n;
}

fn set_delim(o: &mut Opts, v: &[u8]) {
    /* GNU check_section compares at least two bytes against section_del
       before recognizing a delimiter; an empty or one-byte value therefore
       disables section delimiters entirely. Longer values are repeated
       3/2/1 times as header/body/footer delimiters. */
    if v.len() < 2 {
        o.dlen = 0;
        return;
    }
    let n = v.len().min(MAX_SECTION_DELIM);
    o.delim[..n].copy_from_slice(&v[..n]);
    o.dlen = n;
}

fn emit_spaces(out: &mut dyn Sink, n: usize) {
    let sp = [b' '; 64];
    let mut left = n;
    while left > 0 {
        let k = left.min(sp.len());
        out.write(&sp[..k]);
        left -= k;
    }
}

fn emit_number(out: &mut dyn Sink, v: i64, width: usize, fmt: Fmt) {
    let mut tmp = [0u8; 24];
    let neg = v < 0;
    /* Work in u64 so i64::MIN does not overflow on negation. */
    let mut mag: u64 = if neg { (v as i128).unsigned_abs() as u64 } else { v as u64 };
    let mut n = 0usize;
    if mag == 0 {
        tmp[0] = b'0';
        n = 1;
    } else {
        while mag > 0 && n < tmp.len() {
            tmp[n] = b'0' + (mag % 10) as u8;
            mag /= 10;
            n += 1;
        }
    }
    let body = n + if neg { 1 } else { 0 };
    let pad = if width > body { width - body } else { 0 };
    match fmt {
        Fmt::Right => emit_spaces(out, pad),
        Fmt::Left => {}
        Fmt::Zero => {
            if neg {
                out.write(b"-");
            }
            let z = [b'0'; 24];
            let mut left = pad;
            while left > 0 {
                let k = left.min(z.len());
                out.write(&z[..k]);
                left -= k;
            }
            for k in (0..n).rev() {
                out.write(&[tmp[k]]);
            }
            return;
        }
    }
    if neg {
        out.write(b"-");
    }
    for k in (0..n).rev() {
        out.write(&[tmp[k]]);
    }
    if fmt == Fmt::Left {
        emit_spaces(out, pad);
    }
}

/// Section kinds: 0 body, 1 header, 2 footer.
struct Counter {
    next: i64,
    section: u8,
    blank_run: usize,
}

struct LineState {
    /* Probe of the current line while its classification is pending. */
    probe: [u8; 3 * MAX_SECTION_DELIM],
    plen: usize,
    /* True once the line prefix has been written and bytes stream through. */
    emitting: bool,
    in_line: bool,
}

impl LineState {
    fn new() -> LineState {
        LineState { probe: [0u8; 3 * MAX_SECTION_DELIM], plen: 0, emitting: false, in_line: false }
    }

    fn reset(&mut self) {
        self.plen = 0;
        self.emitting = false;
        self.in_line = false;
    }
}

fn reset_line(o: &Opts, c: &mut Counter) {
    if !o.no_renumber {
        c.next = o.start;
    }
    c.blank_run = 0;
}

fn is_delim(probe: &[u8], d: &[u8], dlen: usize, copies: usize) -> bool {
    if dlen < 2 {
        return false;
    }
    let need = dlen * copies;
    if probe.len() != need {
        return false;
    }
    for (k, &b) in probe.iter().enumerate() {
        if b != d[k % dlen] {
            return false;
        }
    }
    true
}

/// Classify and emit one line (a section delimiter or a numbered/unnumbered
/// source line). Returns true when the caller should reset its line state
/// (delimiter or completed line with newline), false when content is an
/// early flush and the rest of the line still streams through.
fn emit_content(o: &Opts, c: &mut Counter, content: &[u8], complete: bool,
                add_nl: bool, out: &mut dyn Sink) -> bool {
    let mut delim_kind: Option<u8> = None;
    if complete && o.dlen >= 2 {
        if is_delim(content, &o.delim[..o.dlen], o.dlen, 3) {
            delim_kind = Some(1);
        } else if is_delim(content, &o.delim[..o.dlen], o.dlen, 2) {
            delim_kind = Some(0);
        } else if is_delim(content, &o.delim[..o.dlen], o.dlen, 1) {
            delim_kind = Some(2);
        }
    }
    if let Some(kind) = delim_kind {
        /* Logical page delimiters are shown as an empty line, not numbered.
         * Without -p any delimiter starts a fresh logical page and resets the
         * line counter to the starting value. */
        out.write(b"\n");
        c.section = kind;
        reset_line(o, c);
        return true;
    }
    let (style, si) = match c.section {
        1 => (o.header, 1usize),
        2 => (o.footer, 2),
        _ => (o.body, 0),
    };
    let blank = content.is_empty();
    let mut numbered = false;
    match style {
        b'a' => {
            if blank {
                c.blank_run += 1;
                numbered = c.blank_run % o.join == 0;
            } else {
                c.blank_run = 0;
                numbered = true;
            }
        }
        b't' => {
            c.blank_run = 0;
            numbered = !blank;
        }
        b'p' => {
            c.blank_run = 0;
            let prog = unsafe { &*re_ptr(si) };
            numbered = o.pat_always[si] || re_is_match(prog, content);
        }
        _ => {
            c.blank_run = 0;
        }
    }
    if numbered {
        emit_number(out, c.next, o.width, o.fmt);
        c.next = c.next.wrapping_add(o.inc);
        out.write(&o.sep[..o.sep_len]);
    } else {
        /* GNU nl pads an unnumbered line with width + separator bytes. */
        emit_spaces(out, o.width + o.sep_len);
    }
    out.write(content);
    if complete && add_nl {
        out.write(b"\n");
        return true;
    }
    false
}

/// Classify a completed pending line and either print it as a section
/// delimiter or as a numbered/unnumbered source line.
fn finish_pending(o: &Opts, c: &mut Counter, st: &mut LineState, complete: bool,
                  add_nl: bool, out: &mut dyn Sink) {
    let reset = emit_content(o, c, &st.probe[..st.plen], complete, add_nl, out);
    if reset {
        st.reset();
    } else {
        /* Content flushed early (line longer than any delimiter): keep the
         * line active so the rest streams through without a break. */
        st.plen = 0;
    }
}

fn feed_pending_byte(o: &Opts, c: &mut Counter, st: &mut LineState, b: u8,
                     out: &mut dyn Sink) {
    if b == b'\n' {
        st.in_line = true;
        finish_pending(o, c, st, true, true, out);
        return;
    }
    st.in_line = true;
    let limit = if o.dlen < 2 { 1 } else { 3 * o.dlen };
    if st.plen < limit {
        st.probe[st.plen] = b;
        st.plen += 1;
    } else {
        /* Longer than any delimiter line: flush as ordinary content. */
        finish_pending(o, c, st, false, false, out);
        st.emitting = true;
        st.in_line = true;
        out.write(&[b]);
    }
}

fn process_stream(
    o: &Opts,
    c: &mut Counter,
    st: &mut LineState,
    mut stdin: Option<&mut Stdin>,
    fd: Option<u64>,
    out: &mut dyn Sink,
) -> Result<(), ()> {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = match stdin.as_deref_mut() {
            Some(s) => s.read(&mut buf),
            None => {
                let r = fs::read(fd.unwrap(), &mut buf);
                if r < 0 {
                    return Err(());
                }
                r as usize
            }
        };
        if n == 0 {
            break;
        }
        for &b in &buf[..n] {
            if st.emitting {
                out.write(&[b]);
                if b == b'\n' {
                    st.reset();
                }
            } else {
                feed_pending_byte(o, c, st, b, out);
            }
        }
    }
    Ok(())
}

/// End-of-file handling: a final line without newline is still emitted.
fn finish_file(o: &Opts, c: &mut Counter, st: &mut LineState, out: &mut dyn Sink) {
    if st.in_line && !st.emitting {
        /* EOF without a trailing newline: GNU nl completes the line. */
        finish_pending(o, c, st, true, true, out);
    } else if st.in_line && st.emitting {
        out.write(b"\n");
        st.reset();
    } else {
        st.reset();
    }
}

/// Buffered line reader used when any section uses `pBRE`, because regex
/// matching needs the full line (the streaming path only keeps a 6-byte
/// delimiter probe). A line longer than LINE_MAX is reported explicitly
/// instead of being matched against a truncated buffer.
fn process_stream_buffered(
    o: &Opts,
    c: &mut Counter,
    mut stdin: Option<&mut Stdin>,
    fd: Option<u64>,
    out: &mut dyn Sink,
) -> Result<(), u8> {
    let lp = line_ptr();
    let mut len = 0usize;
    let mut buf = [0u8; fs::IO_MAX];
    let mut read_err = false;
    loop {
        let n = match stdin.as_deref_mut() {
            Some(s) => s.read(&mut buf),
            None => {
                let r = fs::read(fd.unwrap(), &mut buf);
                if r < 0 {
                    read_err = true;
                    0
                } else {
                    r as usize
                }
            }
        };
        if n == 0 {
            break;
        }
        for &b in &buf[..n] {
            if b == b'\n' {
                let content = unsafe { core::slice::from_raw_parts(lp, len) };
                emit_content(o, c, content, true, true, out);
                len = 0;
            } else if len < LINE_MAX {
                unsafe {
                    *lp.add(len) = b;
                }
                len += 1;
            } else {
                return Err(2);
            }
        }
    }
    if len > 0 {
        let content = unsafe { core::slice::from_raw_parts(lp, len) };
        emit_content(o, c, content, true, true, out);
    }
    if read_err {
        Err(1)
    } else {
        Ok(())
    }
}

/// Run one input stream through the right parser and finish its final line.
/// Returns 0 on success or 1 after printing a diagnostic.
fn process_and_finish(
    o: &Opts,
    c: &mut Counter,
    st: &mut LineState,
    stdin: Option<&mut Stdin>,
    fd: Option<u64>,
    out: &mut dyn Sink,
) -> i32 {
    if o.has_p() {
        match process_stream_buffered(o, c, stdin, fd, out) {
            Ok(()) => 0,
            Err(2) => {
                puts(out, "nl: line too long (limit 65536 bytes)\n");
                1
            }
            Err(_) => {
                puts(out, "nl: read error\n");
                1
            }
        }
    } else {
        let r = process_stream(o, c, st, stdin, fd, out);
        let mut rc = 0;
        if r.is_err() {
            puts(out, "nl: read error\n");
            rc = 1;
        }
        finish_file(o, c, st, out);
        rc
    }
}

pub(super) fn cmd_nl(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = Opts::new();
    let mut files: [&[u8]; 16] = [b""; 16];
    let mut nfiles = 0usize;
    let mut only_operands = false;
    let mut parse_err = false;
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
            let eq = eq_at.map(|k| &body[k + 1..]);
            let mut found: Option<(&[u8], u8, bool)> = None;
            let mut count = 0usize;
            for &(n, ch, needs) in NL_LONG {
                if n.starts_with(name) {
                    count += 1;
                    if found.is_none() {
                        found = Some((n, ch, needs));
                    }
                }
            }
            if count == 0 {
                puts(out, "nl: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                parse_err = true;
                i += 1;
                continue;
            }
            if count > 1 {
                puts(out, "nl: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(n, _, _) in NL_LONG {
                    if n.starts_with(name) {
                        puts(out, " '--");
                        putb(out, n);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                parse_err = true;
                i += 1;
                continue;
            }
            let (canonical, which, needs_val) = found.unwrap();
            if !needs_val && eq.is_some() {
                puts(out, "nl: option '--");
                putb(out, canonical);
                puts(out, "' doesn't allow an argument\n");
                parse_err = true;
                i += 1;
                continue;
            }
            if which == b'?' {
                out.write(NL_HELP);
                return 0;
            }
            if which == b'V' {
                puts(out, "nl (Novus OS nsh) 1.0\n");
                return 0;
            }
            if needs_val {
                let val: &[u8] = match eq {
                    Some(v) => v,
                    None => {
                        if i + 1 >= cmd.argc {
                            puts(out, "nl: option '--");
                            putb(out, canonical);
                            puts(out, "' requires an argument\n");
                            parse_err = true;
                            break;
                        }
                        i += 1;
                        cmd.argv[i]
                    }
                };
                match apply_opt(&mut o, which, val, out) {
                    0 => {}
                    1 => parse_err = true,
                    _ => return 1,
                }
            } else {
                o.no_renumber = true;
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                let ch = a[j];
                match ch {
                    b'p' => {
                        o.no_renumber = true;
                        j += 1;
                    }
                    b'b' | b'h' | b'f' | b'd' | b'i' | b'l' | b'n' | b's' | b'v' | b'w' => {
                        let val: &[u8] = if j + 1 < a.len() {
                            &a[j + 1..]
                        } else {
                            if i + 1 >= cmd.argc {
                                puts(out, "nl: option requires an argument -- '");
                                out.write(&[ch]);
                                puts(out, "'\n");
                                parse_err = true;
                                break;
                            }
                            i += 1;
                            cmd.argv[i]
                        };
                        match apply_opt(&mut o, ch, val, out) {
                            0 => {}
                            1 => parse_err = true,
                            _ => return 1,
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "nl: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        parse_err = true;
                        j += 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nfiles >= files.len() {
            puts(out, "nl: too many files\n");
            return 1;
        }
        files[nfiles] = a;
        nfiles += 1;
        i += 1;
    }

    if parse_err {
        out.write(NL_TRY);
        return 1;
    }

    let mut c = Counter { next: o.start, section: 0, blank_run: 0 };
    let mut st = LineState::new();
    let mut rc = 0i32;

    if nfiles == 0 {
        if process_and_finish(&o, &mut c, &mut st, Some(stdin), None, out) != 0 {
            rc = 1;
        }
        return rc;
    }

    let mut k = 0usize;
    while k < nfiles {
        let arg = files[k];
        if arg == b"-" {
            if process_and_finish(&o, &mut c, &mut st, Some(stdin), None, out) != 0 {
                rc = 1;
            }
            k += 1;
            continue;
        }
        if arg.is_empty() {
            puts(out, "nl: '': No such file or directory\n");
            rc = 1;
            k += 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(arg, &mut abs);
        if n == 0 {
            puts(out, "nl: bad path\n");
            rc = 1;
            k += 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(s) if s.mode == fs::MODE_DIR => {
                puts(out, "nl: ");
                putb(out, arg);
                puts(out, ": Is a directory\n");
                rc = 1;
                k += 1;
                continue;
            }
            None => {
                puts(out, "nl: ");
                putb(out, arg);
                puts(out, ": No such file or directory\n");
                rc = 1;
                k += 1;
                continue;
            }
            Some(_) => {}
        }
        match fs::open(ap, false) {
            Some(fd) => {
                if process_and_finish(&o, &mut c, &mut st, None, Some(fd), out) != 0 {
                    rc = 1;
                }
                fs::close(fd);
            }
            None => {
                puts(out, "nl: ");
                putb(out, arg);
                puts(out, ": cannot open\n");
                rc = 1;
            }
        }
        k += 1;
    }
    rc
}

fn apply_opt(o: &mut Opts, which: u8, val: &[u8], out: &mut dyn Sink) -> u8 {
    match which {
        b'b' | b'h' | b'f' => set_style(o, which, val, out),
        b'd' => {
            set_delim(o, val);
            0
        }
        b'i' | b'l' | b'v' | b'w' => set_num(o, which, val, out),
        b'n' => set_fmt(o, val, out),
        b's' => {
            set_sep(o, val);
            0
        }
        _ => 0,
    }
}