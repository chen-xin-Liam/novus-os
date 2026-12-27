//! `cut`: select byte/character positions or delimiter-separated fields.
//!
//! nsh had no `cut` builtin at all, so the usual
//! `cmd | cut -d: -f2` / `cut -c1-10 file` filters failed with
//! "cut: command not found". The implementation streams descriptors line by
//! line (a line is scanned once to find its length and whether it contains
//! the field delimiter, then replayed from the same offset), so input lines
//! are not limited to a fixed buffer. In-memory pipeline input is sliced
//! directly. `-c` and `-b` both select byte positions, matching GNU cut.

use super::{to_str, Cmd, Sink, Stdin, Shell, PATH_MAX};
use crate::fs;

const CUT_TRY: &[u8] = b"Try 'cut --help' for more information.\n";
/* GNU coreutils 8.32 `cut --help` in the C locale (1847 bytes). */
const CUT_HELP: &[u8] = br#"Usage: cut OPTION... [FILE]...
Print selected parts of lines from each FILE to standard output.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -b, --bytes=LIST        select only these bytes
  -c, --characters=LIST   select only these characters
  -d, --delimiter=DELIM   use DELIM instead of TAB for field delimiter
  -f, --fields=LIST       select only these fields;  also print any line
                            that contains no delimiter character, unless
                            the -s option is specified
  -n                      (ignored)
      --complement        complement the set of selected bytes, characters
                            or fields
  -s, --only-delimited    do not print lines not containing delimiters
      --output-delimiter=STRING  use STRING as the output delimiter
                            the default is to use the input delimiter
  -z, --zero-terminated    line delimiter is NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

Use one, and only one of -b, -c or -f.  Each LIST is made up of one
range, or many ranges separated by commas.  Selected input is written
in the same order that it is read, and is written exactly once.
Each range is one of:

  N     N'th byte, character or field, counted from 1
  N-    from N'th byte, character or field, to end of line
  N-M   from N'th to M'th (included) byte, character or field
  -M    from first to M'th (included) byte, character or field

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/cut>
or available locally via: info '(coreutils) cut invocation'
"#;

/* GNU long option table order (used for ambiguous-prefix diagnostics). */
const CUT_LONG: &[(&[u8], u8)] = &[
    (b"bytes", b'b'),
    (b"characters", b'c'),
    (b"fields", b'f'),
    (b"delimiter", b'd'),
    (b"only-delimited", b's'),
    (b"output-delimiter", b'o'),
    (b"complement", b'm'),
    (b"zero-terminated", b'z'),
    (b"help", b'h'),
    (b"version", b'v'),
];

fn cut_long_resolve(name: &[u8]) -> Result<&'static [u8], i32> {
    let mut found: Option<&'static [u8]> = None;
    let mut count = 0usize;
    for &(n, _) in CUT_LONG {
        if n.starts_with(name) && !name.is_empty() {
            count += 1;
            if found.is_none() {
                found = Some(n);
            }
        }
    }
    if count == 1 {
        return Ok(found.unwrap());
    }
    Err(count as i32)
}
const MAX_RANGES: usize = 32;
const MAX_POS: u64 = u64::MAX;

#[derive(Clone, Copy)]
struct CutRange {
    start: u64,
    end: u64,
}

struct CutOpts<'a> {
    /// 0 = none, b'b'/b'c' = byte positions, b'f' = fields.
    mode: u8,
    ranges: [CutRange; MAX_RANGES],
    nr: usize,
    delim: u8,
    delim_set: bool,
    suppress: bool,
    complement: bool,
    out_delim: Option<&'a [u8]>,
    term: u8,
}

impl<'a> CutOpts<'a> {
    /// Return the sorted range index that selected position `n`, or `None`.
    /// With --complement the result is inverted; every contiguous run of
    /// unselected positions reports slot 0, and separators are inserted only
    /// when a gap actually broke the run.
    fn slot(&self, n: u64) -> Option<usize> {
        let mut hit = None;
        for (idx, r) in self.ranges[..self.nr].iter().enumerate() {
            if n >= r.start && n <= r.end {
                hit = Some(idx);
                break;
            }
        }
        if self.complement {
            if hit.is_none() { Some(0) } else { None }
        } else {
            hit
        }
    }

    fn selected(&self, n: u64) -> bool {
        self.slot(n).is_some()
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

enum ListErr<'a> {
    PosOne,
    EmptyEndpoint,
    Decreasing,
    TooMany,
    BadRange,
    TooLarge(&'a [u8]),
    BadValue(&'a [u8]),
}

/* GNU quote() in the C locale (locale_quoting_style): single quotes with
 * C-style backslash escapes for apostrophes, backslashes and non-printable
 * bytes.  Used by cut's set-fields diagnostics. */
pub(super) fn quote_to(out: &mut dyn Sink, b: &[u8]) {
    out.write(b"'");
    for &c in b {
        match c {
            b'\'' => out.write(b"\\'"),
            b'\\' => out.write(b"\\\\"),
            0x07 => out.write(b"\\a"),
            0x08 => out.write(b"\\b"),
            0x0c => out.write(b"\\f"),
            b'\n' => out.write(b"\\n"),
            b'\r' => out.write(b"\\r"),
            b'\t' => out.write(b"\\t"),
            0x0b => out.write(b"\\v"),
            0x20..=0x7e => out.write(&[c]),
            _ => {
                out.write(b"\\");
                out.write(&[b'0' + (c >> 6), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
            }
        }
    }
    out.write(b"'");
}

/// GNU quotef() (quotearg_n_style_colon with shell_escape_quoting_style) in
/// the C locale: leave ordinary names bare, use shell-escape quoting when a
/// name contains shell syntax (and the colon style also quotes ':'), and use
/// the compact double-quoted form when an apostrophe is the only reason to
/// quote and every byte is C/shell compatible.
pub(super) fn put_filename(out: &mut dyn Sink, name: &[u8]) {
    put_filename_impl(out, name, false);
}

/// GNU quoteaf(): shell_escape_always_quoting_style, using the same shell
/// escaping as quotef() but quoting every name (even safe or empty names).
pub(super) fn put_filename_always(out: &mut dyn Sink, name: &[u8]) {
    put_filename_impl(out, name, true);
}

fn put_filename_impl(out: &mut dyn Sink, name: &[u8], always: bool) {
    let mut force = always || name.is_empty();
    let mut all_compat = true;
    let mut has_squote = false;
    for (i, &c) in name.iter().enumerate() {
        if c == b'\'' {
            has_squote = true;
        }
        let compat = matches!(c,
            b' ' | b'\'' | b'%' | b'+' | b',' | b'-' | b'.' | b'/' | b':' | b'0'..=b'9'
            | b']' | b'_' | b'A'..=b'Z' | b'a'..=b'z' | b'@');
        if !compat {
            all_compat = false;
        }
        let need = match c {
            b'?' | b'\'' | b'\\' | b':' | b'!' | b'"' | b'$' | b'&' | b'(' | b')'
            | b'*' | b';' | b'<' | b'=' | b'>' | b'[' | b'^' | b'`' | b'|' | b' ' => true,
            b'#' | b'~' => i == 0,
            b'{' | b'}' => name.len() == 1,
            0x07..=0x0d => true,
            0x20..=0x7e => false,
            _ => true,
        };
        if need {
            force = true;
        }
    }
    if !force {
        out.write(name);
        return;
    }
    if has_squote && all_compat {
        out.write(b"\"");
        out.write(name);
        out.write(b"\"");
        return;
    }
    /* shell_escape_always_quoting_style: printable runs in '...' and
     * non-printable runs in $'...' with C escapes or three-digit octal. */
    out.write(b"'");
    let mut in_single = true;
    for &c in name {
        if (0x20..=0x7e).contains(&c) {
            if !in_single {
                out.write(b"''");
                in_single = true;
            }
            if c == b'\'' {
                out.write(b"'\\''");
            } else {
                out.write(&[c]);
            }
        } else {
            if in_single {
                out.write(b"'$'");
                in_single = false;
            }
            match c {
                0x07 => out.write(b"\\a"),
                0x08 => out.write(b"\\b"),
                b'\t' => out.write(b"\\t"),
                b'\n' => out.write(b"\\n"),
                0x0b => out.write(b"\\v"),
                0x0c => out.write(b"\\f"),
                b'\r' => out.write(b"\\r"),
                _ => out.write(&[b'\\', b'0' + (c >> 6), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]),
            }
        }
    }
    out.write(b"'");
}

/// Port of GNU coreutils 8.32 set-fields.c's set_fields parser.  It scans
/// bytes left to right (so GNU's exact quirks are preserved: blanks act as
/// separators, a blank after '-' ends an open range, trailing separators
/// produce "numbered from 1", and invalid suffixes are quoted from the first
/// bad byte).  Ranges are then sorted and merged; open ends use u64::MAX.
fn parse_list<'a>(arg: &'a [u8], o: &mut CutOpts<'_>) -> Result<(), ListErr<'a>> {
    let mut n = 0usize;
    let mut i = 0usize;
    let mut value: u64 = 0;
    let mut initial: u64 = 1;
    let mut lhs = false;
    let mut rhs = false;
    let mut dash = false;
    let mut in_digits = false;
    let mut num_start = 0usize;
    loop {
        let c = if i < arg.len() { arg[i] } else { 0 };
        if c == b'-' {
            in_digits = false;
            if dash {
                return Err(ListErr::BadRange);
            }
            dash = true;
            i += 1;
            if lhs && value == 0 {
                return Err(ListErr::PosOne);
            }
            initial = if lhs { value } else { 1 };
            value = 0;
        } else if c == b',' || c == b' ' || c == b'\t' || c == 0 {
            in_digits = false;
            if dash {
                dash = false;
                if !lhs && !rhs {
                    return Err(ListErr::EmptyEndpoint);
                }
                if n >= MAX_RANGES {
                    return Err(ListErr::TooMany);
                }
                if !rhs {
                    o.ranges[n] = CutRange { start: initial, end: MAX_POS };
                } else {
                    if value < initial {
                        return Err(ListErr::Decreasing);
                    }
                    o.ranges[n] = CutRange { start: initial, end: value };
                }
                n += 1;
                value = 0;
            } else {
                if value == 0 {
                    return Err(ListErr::PosOne);
                }
                if n >= MAX_RANGES {
                    return Err(ListErr::TooMany);
                }
                o.ranges[n] = CutRange { start: value, end: value };
                n += 1;
                value = 0;
            }
            if c == 0 {
                break;
            }
            i += 1;
            lhs = false;
            rhs = false;
        } else if c.is_ascii_digit() {
            if !in_digits {
                num_start = i;
            }
            in_digits = true;
            if dash {
                rhs = true;
            } else {
                lhs = true;
            }
            let d = (c - b'0') as u64;
            let overflow = value > (u64::MAX - d) / 10;
            if !overflow {
                value = value * 10 + d;
            }
            if overflow || value == u64::MAX {
                let mut len = 0usize;
                while num_start + len < arg.len() && arg[num_start + len].is_ascii_digit() {
                    len += 1;
                }
                return Err(ListErr::TooLarge(&arg[num_start..num_start + len]));
            }
            i += 1;
        } else {
            return Err(ListErr::BadValue(&arg[i..]));
        }
    }
    if n == 0 {
        return Err(ListErr::PosOne);
    }
    /* Insertion sort by start, then coalesce overlapping/adjacent spans. */
    for a in 1..n {
        let cur = o.ranges[a];
        let mut b = a;
        while b > 0 && o.ranges[b - 1].start > cur.start {
            o.ranges[b] = o.ranges[b - 1];
            b -= 1;
        }
        o.ranges[b] = cur;
    }
    let mut outn = 0usize;
    for k in 0..n {
        let r = o.ranges[k];
        if outn > 0 {
            let last = &mut o.ranges[outn - 1];
            if r.start <= last.end {
                if r.end > last.end {
                    last.end = r.end;
                }
                continue;
            }
        }
        o.ranges[outn] = r;
        outn += 1;
    }
    o.nr = outn;
    Ok(())
}

fn report_range_error(out: &mut dyn Sink, o: &CutOpts<'_>, e: ListErr<'_>) -> i32 {
    puts(out, "cut: ");
    match e {
        ListErr::PosOne => {
            if o.mode == b'f' {
                puts(out, "fields are numbered from 1\n");
            } else {
                puts(out, "byte/character positions are numbered from 1\n");
            }
        }
        ListErr::EmptyEndpoint => {
            puts(out, "invalid range with no endpoint: -\n");
        }
        ListErr::Decreasing => puts(out, "invalid decreasing range\n"),
        ListErr::TooMany => puts(out, "too many ranges\n"),
        ListErr::BadRange => {
            if o.mode == b'f' {
                puts(out, "invalid field range\n");
            } else {
                puts(out, "invalid byte or character range\n");
            }
        }
        ListErr::TooLarge(tok) => {
            if o.mode == b'f' {
                puts(out, "field number ");
            } else {
                puts(out, "byte/character offset ");
            }
            quote_to(out, tok);
            puts(out, " is too large\n");
        }
        ListErr::BadValue(tok) => {
            if o.mode == b'f' {
                puts(out, "invalid field value ");
            } else {
                puts(out, "invalid byte/character position ");
            }
            quote_to(out, tok);
            puts(out, "\n");
        }
    }
    out.write(CUT_TRY);
    1
}

struct CutLine<'o, 'a> {
    o: &'o CutOpts<'a>,
    has_nl: bool,
    delim_seen: bool,
    delim_count: u64,
    pos: u64,
    field: u64,
    emitted_any: bool,
    at_field_start: bool,
    prev_sel: bool,
    prev_slot: Option<usize>,
}

impl<'o, 'a> CutLine<'o, 'a> {
    fn new(o: &'o CutOpts<'a>, has_nl: bool, delim_seen: bool) -> CutLine<'o, 'a> {
        CutLine {
            o,
            has_nl,
            delim_seen,
            delim_count: 0,
            pos: 1,
            field: 1,
            emitted_any: false,
            at_field_start: true,
            prev_sel: false,
            prev_slot: None,
        }
    }

    fn write_field_sep(&self, out: &mut dyn Sink) {
        if let Some(sep) = self.o.out_delim {
            out.write(sep);
        } else {
            out.write(&[self.o.delim]);
        }
    }

    fn feed(&mut self, data: &[u8], out: &mut dyn Sink) {
        match self.o.mode {
            b'b' | b'c' => {
                for &b in data.iter() {
                    let slot = self.o.slot(self.pos);
                    if slot.is_some() {
                        if let Some(sep) = self.o.out_delim {
                            if self.emitted_any && (!self.prev_sel || self.prev_slot != slot) {
                                out.write(sep);
                            }
                        }
                        out.write(&[b]);
                        self.emitted_any = true;
                    }
                    self.prev_sel = slot.is_some();
                    self.prev_slot = slot;
                    self.pos = self.pos.saturating_add(1);
                }
            }
            b'f' => {
                if !self.delim_seen {
                    if !self.o.suppress {
                        out.write(data);
                    }
                    return;
                }
                for &b in data.iter() {
                    if self.at_field_start {
                        if self.o.selected(self.field) {
                            if self.emitted_any {
                                self.write_field_sep(out);
                            }
                            self.emitted_any = true;
                        }
                        self.at_field_start = false;
                    }
                    if b == self.o.delim {
                        self.delim_count = self.delim_count.saturating_add(1);
                        self.field = self.field.saturating_add(1);
                        self.at_field_start = true;
                    } else if self.o.selected(self.field) {
                        out.write(&[b]);
                    }
                }
            }
            _ => {}
        }
    }

    fn finish(&mut self, out: &mut dyn Sink) {
        match self.o.mode {
            b'b' | b'c' => {
                if self.has_nl || self.pos > 1 {
                    out.write(&[self.o.term]);
                }
            }
            b'f' => {
                if !self.delim_seen {
                    if !self.o.suppress {
                        out.write(&[self.o.term]);
                    }
                    return;
                }
                /* A trailing delimiter starts one more (possibly empty) field;
                 * emit it when selected just like any other field. */
                if self.at_field_start && self.o.selected(self.field) {
                    if self.emitted_any {
                        self.write_field_sep(out);
                    }
                }
                /* GNU cut_fields suppresses the EOF record terminator when
                 * the delimiter terminates the final (unterminated) record
                 * and the buffered first field leaves `prev_c == line_delim`
                 * (only possible with NUL record terminators). */
                let eof_suppress = self.o.term == 0
                    && self.o.delim != self.o.term
                    && !self.has_nl
                    && self.at_field_start
                    && self.delim_count == 1
                    && (self.o.suppress ^ !self.o.selected(1));
                if !eof_suppress {
                    out.write(&[self.o.term]);
                }
            }
            _ => {}
        }
    }
}

/// Byte source with a one-byte pushback and random replay for the special
/// GNU cut_fields path where the input delimiter equals the line delimiter.
/// Memory slices are replayable directly; file descriptors use lseek (as the
/// regular field path already does) to copy an earlier field range.
struct CutByteSrc<'a> {
    mem: Option<&'a [u8]>,
    mpos: usize,
    fd: u64,
    buf: [u8; fs::IO_MAX],
    bpos: usize,
    blen: usize,
    push: Option<u8>,
    eof: bool,
    err: bool,
}

impl<'a> CutByteSrc<'a> {
    fn new_mem(data: &'a [u8]) -> CutByteSrc<'a> {
        CutByteSrc {
            mem: Some(data), mpos: 0, fd: 0, buf: [0u8; fs::IO_MAX], bpos: 0, blen: 0,
            push: None, eof: false, err: false,
        }
    }

    fn new_fd(fd: u64) -> CutByteSrc<'a> {
        CutByteSrc {
            mem: None, mpos: 0, fd, buf: [0u8; fs::IO_MAX], bpos: 0, blen: 0,
            push: None, eof: false, err: false,
        }
    }

    fn get(&mut self) -> Option<u8> {
        if let Some(b) = self.push.take() {
            return Some(b);
        }
        if let Some(m) = self.mem {
            if self.mpos >= m.len() {
                return None;
            }
            let b = m[self.mpos];
            self.mpos += 1;
            Some(b)
        } else {
            if self.bpos >= self.blen {
                if self.eof {
                    return None;
                }
                let r = fs::read(self.fd, &mut self.buf);
                if r < 0 {
                    self.err = true;
                    self.eof = true;
                    return None;
                }
                if r == 0 {
                    self.eof = true;
                    return None;
                }
                self.blen = r as usize;
                self.bpos = 0;
            }
            let b = self.buf[self.bpos];
            self.bpos += 1;
            Some(b)
        }
    }

    fn peek(&mut self) -> Option<u8> {
        if self.push.is_none() {
            self.push = self.get();
        }
        self.push
    }

    fn pos(&self) -> u64 {
        if self.mem.is_some() {
            (self.mpos - if self.push.is_some() { 1 } else { 0 }) as u64
        } else {
            let kernel = fs::lseek(self.fd, 0, fs::SEEK_CUR);
            let rem = (self.blen - self.bpos) as i64;
            let p = kernel - rem - if self.push.is_some() { 1 } else { 0 };
            if p < 0 { 0 } else { p as u64 }
        }
    }

    fn copy_to(&mut self, start: u64, len: u64, out: &mut dyn Sink) -> bool {
        if let Some(m) = self.mem {
            let s = start as usize;
            let e = (start + len) as usize;
            if e <= m.len() {
                out.write(&m[s..e]);
                return true;
            }
            return false;
        }
        let cur = self.pos();
        if fs::lseek(self.fd, start as i64, fs::SEEK_SET) < 0 {
            self.err = true;
            return false;
        }
        let mut tmp = [0u8; fs::IO_MAX];
        let mut left = len;
        while left > 0 {
            let want = left.min(tmp.len() as u64) as usize;
            let r = fs::read(self.fd, &mut tmp[..want]);
            if r <= 0 {
                self.err = true;
                break;
            }
            out.write(&tmp[..r as usize]);
            left -= r as u64;
        }
        self.blen = 0;
        self.bpos = 0;
        self.eof = false;
        self.push = None;
        if fs::lseek(self.fd, cur as i64, fs::SEEK_SET) < 0 {
            self.err = true;
        }
        left == 0
    }
}

/// GNU cut_fields when the field delimiter equals the line delimiter (e.g.
/// `cut -d $'\n' -f2`).  GNU treats every newline as a delimiter except the
/// final newline before EOF, and its buffered-first-field path decides
/// whether an empty trailing field exists; this is a direct port of that
/// algorithm so those behaviours match byte for byte.
fn cut_fields_same_delim(src: &mut CutByteSrc<'_>, o: &CutOpts<'_>, out: &mut dyn Sink) {
    let delim = o.delim;
    let term = o.term;
    if src.peek().is_none() {
        return;
    }
    let mut field_idx: u64 = 1;
    let mut found_any = false;
    let mut c: Option<u8> = None;
    let buffer_first = o.suppress ^ !o.selected(1);
    if buffer_first {
        let mark = src.pos();
        let mut field_len: u64 = 0;
        let mut ended = false;
        loop {
            match src.get() {
                None => break,
                Some(b) if b == delim => {
                    ended = true;
                    break;
                }
                Some(_) => field_len += 1,
            }
        }
        if !ended {
            if !o.suppress {
                if !src.copy_to(mark, field_len, out) {
                    return;
                }
                out.write(&[term]);
            }
            return;
        }
        if o.selected(1) {
            if !src.copy_to(mark, field_len, out) {
                return;
            }
            if delim == term {
                if src.peek().is_some() {
                    found_any = true;
                }
            } else {
                found_any = true;
            }
        }
        field_idx += 1;
        c = None;
    }
    loop {
        let prev_c = c;
        let want = o.selected(field_idx);
        if want {
            if found_any {
                if let Some(sep) = o.out_delim {
                    out.write(sep);
                } else {
                    out.write(&[delim]);
                }
            }
            found_any = true;
        }
        loop {
            match src.get() {
                None => {
                    c = None;
                    break;
                }
                Some(b) if b == delim => {
                    c = Some(b);
                    break;
                }
                Some(b) => {
                    if want {
                        out.write(&[b]);
                    }
                }
            }
        }
        if c == Some(delim) && src.peek().is_none() {
            c = None;
        }
        if c == Some(delim) {
            field_idx = field_idx.saturating_add(1);
            continue;
        }
        if found_any || !(o.suppress && field_idx == 1) {
            if c == Some(term) || prev_c != Some(term) || delim == term {
                out.write(&[term]);
            }
        }
        if c.is_none() {
            break;
        }
        field_idx = 1;
        found_any = false;
    }
}

fn err_read(out: &mut dyn Sink, name: &[u8]) -> i32 {
    puts(out, "cut: ");
    putb(out, name);
    puts(out, ": read error\n");
    1
}

fn file_error(out: &mut dyn Sink, name: &[u8], msg: &str) -> i32 {
    puts(out, "cut: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
    1
}

/// Feed one memory buffer through the same line state machine as descriptors.
fn cut_mem(data: &[u8], o: &CutOpts<'_>, out: &mut dyn Sink) -> i32 {
    if o.mode == b'f' && o.delim == o.term {
        let mut src = CutByteSrc::new_mem(data);
        cut_fields_same_delim(&mut src, o, out);
        return 0;
    }
    let mut start = 0usize;
    while start < data.len() {
        let mut end = start;
        while end < data.len() && data[end] != o.term {
            end += 1;
        }
        let has_nl = end < data.len();
        let line = &data[start..end];
        let delim_seen = o.mode == b'f' && line.contains(&o.delim);
        let mut cl = CutLine::new(o, has_nl, delim_seen);
        cl.feed(line, out);
        cl.finish(out);
        if !has_nl {
            break;
        }
        start = end + 1;
    }
    0
}

/// Cut a seekable descriptor without a fixed line buffer: scan to the next
/// newline to learn the line length and whether the field delimiter occurs,
/// rewind to the line start, replay exactly that many bytes, then skip the
/// newline. Empty input produces no output; an empty line still produces the
/// newline.
fn cut_fd(fd: u64, o: &CutOpts<'_>, out: &mut dyn Sink, label: &[u8]) -> i32 {
    if o.mode == b'f' && o.delim == o.term {
        let mut src = CutByteSrc::new_fd(fd);
        cut_fields_same_delim(&mut src, o, out);
        return if src.err { err_read(out, label) } else { 0 };
    }
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let start = match fs::lseek(fd, 0, fs::SEEK_CUR) {
            v if v >= 0 => v,
            _ => {
                puts(out, "cut: seek error\n");
                return 1;
            }
        };
        let mut len: u64 = 0;
        let mut has_nl = false;
        let mut delim_seen = false;
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                return err_read(out, label);
            }
            if r == 0 {
                break;
            }
            let n = r as usize;
            let mut hit = None;
            for k in 0..n {
                let b = buf[k];
                if b == o.term {
                    hit = Some(k);
                    has_nl = true;
                    break;
                }
                if o.mode == b'f' && b == o.delim {
                    delim_seen = true;
                }
            }
            if let Some(k) = hit {
                len += k as u64;
                break;
            }
            len += n as u64;
        }
        if len == 0 && !has_nl {
            return 0;
        }
        if fs::lseek(fd, start, fs::SEEK_SET) < 0 {
            puts(out, "cut: seek error\n");
            return 1;
        }
        let mut cl = CutLine::new(o, has_nl, delim_seen);
        let mut left = len;
        while left > 0 {
            let want = left.min(buf.len() as u64) as usize;
            let r = fs::read(fd, &mut buf[..want]);
            if r <= 0 {
                return err_read(out, label);
            }
            cl.feed(&buf[..r as usize], out);
            left -= r as u64;
        }
        cl.finish(out);
        if has_nl {
            if fs::lseek(fd, start + len as i64 + 1, fs::SEEK_SET) < 0 {
                puts(out, "cut: seek error\n");
                return 1;
            }
        } else {
            return 0;
        }
    }
}

fn cut_stdin(stdin: &mut Stdin, o: &CutOpts<'_>, out: &mut dyn Sink) -> i32 {
    if let Some(fd) = stdin.fd() {
        return cut_fd(fd, o, out, b"-");
    }
    let mut buf = [0u8; super::SPILL_RAM];
    let mut n = 0usize;
    while n < buf.len() {
        let r = stdin.read(&mut buf[n..]);
        if r == 0 {
            break;
        }
        n += r;
    }
    cut_mem(&buf[..n], o, out)
}

pub(super) fn cmd_cut(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = CutOpts {
        mode: 0,
        ranges: [CutRange { start: 0, end: 0 }; MAX_RANGES],
        nr: 0,
        delim: b'\t',
        delim_set: false,
        suppress: false,
        complement: false,
        out_delim: None,
        term: b'\n',
    };
    let mut mask = 0u64;
    let mut list_val: Option<&[u8]> = None;
    let mut i = 1usize;
    while i < cmd.argc.min(64) {
        let opt_i = i;
        let a = cmd.argv[i];
        if a == b"--" {
            mask |= 1u64 << i;
            break;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at = None;
            for k in 0..body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
            }
            let name: &[u8] = match eq_at {
                Some(k) => &body[..k],
                None => body,
            };
            let eq: Option<&[u8]> = match eq_at {
                Some(k) => Some(&body[k + 1..]),
                None => None,
            };
            let canonical = match cut_long_resolve(name) {
                Ok(c) => c,
                Err(0) => {
                    puts(out, "cut: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(CUT_TRY);
                    return 1;
                }
                Err(_) => {
                    puts(out, "cut: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities:");
                    for &(n, _) in CUT_LONG {
                        if n.starts_with(name) {
                            puts(out, " '--");
                            putb(out, n);
                            puts(out, "'");
                        }
                    }
                    puts(out, "\n");
                    out.write(CUT_TRY);
                    return 1;
                }
            };
            let mut opt = 0u8;
            let mut needs_arg = false;
            for &(n, ch) in CUT_LONG {
                if n == canonical {
                    opt = ch;
                    needs_arg = matches!(ch, b'b' | b'c' | b'f' | b'd' | b'o');
                }
            }
            if !needs_arg && eq.is_some() {
                puts(out, "cut: option '--");
                putb(out, canonical);
                puts(out, "' doesn't allow an argument\n");
                out.write(CUT_TRY);
                return 1;
            }
            let val: &[u8] = if needs_arg {
                if let Some(v) = eq {
                    v
                } else if i + 1 < cmd.argc {
                    i += 1;
                    if i < 64 {
                        mask |= 1u64 << i;
                    }
                    cmd.argv[i]
                } else {
                    puts(out, "cut: option '--");
                    putb(out, canonical);
                    puts(out, "' requires an argument\n");
                    out.write(CUT_TRY);
                    return 1;
                }
            } else {
                b""
            };
            match opt {
                b'h' => {
                    out.write(CUT_HELP);
                    return 0;
                }
                b'v' => {
                    puts(out, "cut (Novus OS nsh) 1.0\n");
                    return 0;
                }
                b'm' => o.complement = true,
                b's' => o.suppress = true,
                b'z' => o.term = 0,
                b'o' => {
                    /* GNU treats --output-delimiter='' as a single NUL. */
                    o.out_delim = Some(if val.is_empty() { b"\0" } else { val });
                }
                b'd' => {
                    if val.len() > 1 {
                        puts(out, "cut: the delimiter must be a single character\n");
                        out.write(CUT_TRY);
                        return 1;
                    }
                    /* GNU treats -d '' as the NUL byte. */
                    o.delim = if val.is_empty() { 0 } else { val[0] };
                    o.delim_set = true;
                }
                _ => {
                    if o.mode != 0 {
                        puts(out, "cut: only one type of list may be specified\n");
                        out.write(CUT_TRY);
                        return 1;
                    }
                    o.mode = opt;
                    list_val = Some(val);
                }
            }
            mask |= 1u64 << opt_i;
            if i != opt_i && i < 64 {
                mask |= 1u64 << i;
            }
            i += 1;
            continue;
        }
        if a.len() < 2 || a[0] != b'-' {
            i += 1;
            continue;
        }
        let mut j = 1usize;
        while j < a.len() {
            let ch = a[j];
            match ch {
                b's' => {
                    o.suppress = true;
                    j += 1;
                }
                b'z' => {
                    o.term = 0;
                    j += 1;
                }
                b'n' => {
                    /* Obsolete GNU option: accepted and ignored. */
                    j += 1;
                }
                b'd' | b'f' | b'b' | b'c' => {
                    let val: &[u8];
                    if j + 1 < a.len() {
                        val = &a[j + 1..];
                    } else if i + 1 < cmd.argc {
                        i += 1;
                        if i < 64 {
                            mask |= 1u64 << i;
                        }
                        val = cmd.argv[i];
                    } else {
                        puts(out, "cut: option requires an argument -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(CUT_TRY);
                        return 1;
                    }
                    if ch == b'd' {
                        if val.len() > 1 {
                            puts(out, "cut: the delimiter must be a single character\n");
                            out.write(CUT_TRY);
                            return 1;
                        }
                        o.delim = if val.is_empty() { 0 } else { val[0] };
                        o.delim_set = true;
                    } else {
                        if o.mode != 0 {
                            puts(out, "cut: only one type of list may be specified\n");
                            out.write(CUT_TRY);
                            return 1;
                        }
                        o.mode = ch;
                        list_val = Some(val);
                    }
                    j = a.len();
                }
                _ => {
                    puts(out, "cut: invalid option -- '");
                    out.write(&[ch]);
                    puts(out, "'\n");
                    out.write(CUT_TRY);
                    return 1;
                }
            }
        }
        mask |= 1u64 << opt_i;
        if i != opt_i && i < 64 {
            mask |= 1u64 << i;
        }
        i += 1;
    }

    if o.mode == 0 {
        puts(out, "cut: you must specify a list of bytes, characters, or fields\n");
        out.write(CUT_TRY);
        return 1;
    }
    if o.delim_set && o.mode != b'f' {
        puts(out, "cut: an input delimiter may be specified only when operating on fields\n");
        out.write(CUT_TRY);
        return 1;
    }
    if o.suppress && o.mode != b'f' {
        puts(out, "cut: suppressing non-delimited lines makes sense\n\tonly when operating on fields\n");
        out.write(CUT_TRY);
        return 1;
    }
    if let Some(val) = list_val {
        if let Err(e) = parse_list(val, &mut o) {
            return report_range_error(out, &o, e);
        }
    }

    let mut any_file = false;
    for k in 1..cmd.argc {
        if !(k < 64 && mask & (1u64 << k) != 0) {
            any_file = true;
            break;
        }
    }
    if !any_file {
        return cut_stdin(stdin, &o, out);
    }

    let mut status = 0;
    for k in 1..cmd.argc {
        if k < 64 && mask & (1u64 << k) != 0 {
            continue;
        }
        let a = cmd.argv[k];
        if a == b"-" {
            status |= cut_stdin(stdin, &o, out);
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        if n == 0 {
            puts(out, "cut: bad path\n");
            status = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                status = file_error(out, a, "Is a directory");
                continue;
            }
            None => {
                status = file_error(out, a, "No such file or directory");
                continue;
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                status = file_error(out, a, "No such file or directory");
                continue;
            }
        };
        status |= cut_fd(fd, &o, out, a);
        fs::close(fd);
    }
    status
}
