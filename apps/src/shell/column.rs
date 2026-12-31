//! `column`: align text into columns, with util-linux style table mode.
//!
//! Supports `-t/--table` for width-aware field alignment, `-s/--separator`
//! for explicit input delimiter characters, `-o/--output-separator`, and
//! `-c/--output-width` + `-x/--fillrows` for columnated output.  Input is
//! buffered in a static 32 KiB arena (no heap), enough for ordinary command
//! output and small tables.

use core::cell::UnsafeCell;
use super::{Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;

const COLUMN_HELP: &str =
    "Usage: column [OPTION]... [FILE]...\nColumnate lists.\n\n  -t, --table                     create a table\n  -s, --separator SEP             possible input item delimiters\n  -o, --output-separator SEP      columns delimiter for table output\n  -c, --output-width WIDTH        width of output in fill mode (default 80)\n  -x, --fillrows                  fill rows before columns\n      --help                      display this help and exit\n      --version                   output version information and exit\n";

const ARENA_CAP: usize = 32768;
const MAX_LINES: usize = 1024;
const MAX_FIELDS: usize = 8192;
const MAX_COLS: usize = 64;

#[derive(Clone, Copy)]
struct Field { start: u32, len: u32 }

#[derive(Clone, Copy)]
struct Line { raw_start: u32, raw_len: u32, fstart: u32, fcount: u32 }

struct State {
    arena: [u8; ARENA_CAP],
    alen: usize,
    fields: [Field; MAX_FIELDS],
    nfields: usize,
    lines: [Line; MAX_LINES],
    nlines: usize,
    widths: [usize; MAX_COLS],
    maxcols: usize,
}

struct StateCell(UnsafeCell<State>);
unsafe impl Sync for StateCell {}

static STATE: StateCell = StateCell(UnsafeCell::new(State {
    arena: [0u8; ARENA_CAP],
    alen: 0,
    fields: [Field { start: 0, len: 0 }; MAX_FIELDS],
    nfields: 0,
    lines: [Line { raw_start: 0, raw_len: 0, fstart: 0, fcount: 0 }; MAX_LINES],
    nlines: 0,
    widths: [0usize; MAX_COLS],
    maxcols: 0,
}));

fn st() -> &'static mut State {
    unsafe { &mut *STATE.0.get() }
}

struct Opts {
    table: bool,
    fillrows: bool,
    sep: [u8; 64],
    sep_len: usize,
    sep_set: bool,
    outsep: [u8; 32],
    outsep_len: usize,
    width: usize,
}

impl Opts {
    fn is_sep(&self, b: u8) -> bool {
        if !self.sep_set {
            return b == b' ' || b == b'\t';
        }
        let mut i = 0usize;
        while i < self.sep_len {
            if self.sep[i] == b { return true; }
            i += 1;
        }
        false
    }
}

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }
fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    if v == 0 { out.write(b"0"); return; }
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    while v > 0 { i -= 1; buf[i] = b'0' + (v % 10) as u8; v /= 10; }
    out.write(&buf[i..]);
}

fn parse_usize(s: &[u8]) -> Option<usize> {
    if s.is_empty() { return None; }
    let mut v = 0usize;
    for &c in s {
        if c < b'0' || c > b'9' { return None; }
        v = v.checked_mul(10)?.checked_add((c - b'0') as usize)?;
    }
    Some(v)
}

fn add_field(s: &mut State, start: usize, end: usize) -> bool {
    if s.nfields >= MAX_FIELDS { return false; }
    s.fields[s.nfields] = Field { start: start as u32, len: (end - start) as u32 };
    s.nfields += 1;
    true
}

fn finish_line(s: &mut State, line_start: usize, line_end: usize, o: &Opts) -> bool {
    if s.nlines >= MAX_LINES { return false; }
    let fstart = s.nfields;
    let mut fcount = 0usize;
    if line_end > line_start {
        if o.sep_set {
            let mut field_start = line_start;
            let mut i = line_start;
            while i < line_end {
                if o.is_sep(s.arena[i]) {
                    if !add_field(s, field_start, i) { return false; }
                    fcount += 1;
                    field_start = i + 1;
                }
                i += 1;
            }
            if !add_field(s, field_start, line_end) { return false; }
            fcount += 1;
        } else {
            let mut i = line_start;
            while i < line_end {
                while i < line_end && o.is_sep(s.arena[i]) { i += 1; }
                if i >= line_end { break; }
                let st = i;
                while i < line_end && !o.is_sep(s.arena[i]) { i += 1; }
                if !add_field(s, st, i) { return false; }
                fcount += 1;
            }
        }
    }
    s.lines[s.nlines] = Line {
        raw_start: line_start as u32,
        raw_len: (line_end - line_start) as u32,
        fstart: fstart as u32,
        fcount: fcount as u32,
    };
    s.nlines += 1;
    if fcount > s.maxcols { s.maxcols = fcount; }
    true
}

struct Reader<'a> {
    s: &'a mut State,
    line_start: usize,
    too_large: bool,
    too_many: bool,
}

impl<'a> Reader<'a> {
    fn new(s: &'a mut State) -> Self {
        Reader { s, line_start: 0, too_large: false, too_many: false }
    }
    fn feed(&mut self, data: &[u8], o: &Opts) {
        let mut i = 0usize;
        while i < data.len() {
            let b = data[i];
            if b == b'\n' {
                let line_end = self.s.alen;
                if !self.finish(line_end, o) { self.too_many = true; }
                self.line_start = self.s.alen;
            } else if self.s.alen < ARENA_CAP {
                self.s.arena[self.s.alen] = b;
                self.s.alen += 1;
            } else {
                self.too_large = true;
            }
            i += 1;
        }
    }
    fn finish(&mut self, line_end: usize, o: &Opts) -> bool {
        let ls = self.line_start;
        if !finish_line(self.s, ls, line_end, o) { return false; }
        self.line_start = self.s.alen;
        true
    }
    fn eof(&mut self, o: &Opts) -> bool {
        if self.s.alen > self.line_start {
            self.finish(self.s.alen, o)
        } else {
            true
        }
    }
}

fn feed_fd(fd: u64, rd: &mut Reader, o: &Opts) {
    let mut buf = [0u8; 1024];
    loop {
        let n = fs::read(fd, &mut buf);
        if n <= 0 { break; }
        rd.feed(&buf[..n as usize], o);
        if rd.too_large || rd.too_many { break; }
    }
}

fn feed_stdin(stdin: &mut Stdin, rd: &mut Reader, o: &Opts) {
    let mut buf = [0u8; 1024];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 { break; }
        rd.feed(&buf[..n], o);
        if rd.too_large || rd.too_many { break; }
    }
}

fn emit_table(s: &mut State, o: &Opts, out: &mut dyn Sink) {
    let mut i = 0usize;
    while i < s.maxcols {
        s.widths[i] = 0;
        i += 1;
    }
    let mut li = 0usize;
    while li < s.nlines {
        let ln = s.lines[li];
        let mut fi = 0usize;
        while fi < ln.fcount as usize && fi < MAX_COLS {
            let f = s.fields[ln.fstart as usize + fi];
            let l = f.len as usize;
            if l > s.widths[fi] { s.widths[fi] = l; }
            fi += 1;
        }
        li += 1;
    }
    li = 0;
    while li < s.nlines {
        let ln = s.lines[li];
        let mut fi = 0usize;
        while fi < ln.fcount as usize && fi < MAX_COLS {
            let f = s.fields[ln.fstart as usize + fi];
            let start = f.start as usize;
            out.write(&s.arena[start..start + f.len as usize]);
            if fi + 1 < ln.fcount as usize {
                let mut pad = s.widths[fi].saturating_sub(f.len as usize);
                while pad > 0 { out.write(b" "); pad -= 1; }
                out.write(&o.outsep[..o.outsep_len]);
            }
            fi += 1;
        }
        out.write(b"\n");
        li += 1;
    }
}

fn emit_fill(s: &State, o: &Opts, out: &mut dyn Sink) {
    if s.nlines == 0 { return; }
    let mut maxw = 0usize;
    let mut i = 0usize;
    while i < s.nlines {
        let l = s.lines[i].raw_len as usize;
        if l > maxw { maxw = l; }
        i += 1;
    }
    let gap = o.outsep_len;
    let unit = maxw + gap;
    let mut ncols = if unit == 0 { 1 } else { (o.width + gap) / unit };
    if ncols < 1 { ncols = 1; }
    if ncols > s.nlines { ncols = s.nlines; }
    let nrows = (s.nlines + ncols - 1) / ncols;
    let mut row = 0usize;
    while row < nrows {
        let mut col = 0usize;
        let mut first = true;
        let mut any = false;
        while col < ncols {
            let idx = if o.fillrows { row * ncols + col } else { col * nrows + row };
            if idx >= s.nlines {
                if o.fillrows { break; }
                col += 1;
                continue;
            }
            any = true;
            if !first { out.write(&o.outsep[..o.outsep_len]); }
            first = false;
            let ln = s.lines[idx];
            let start = ln.raw_start as usize;
            let len = ln.raw_len as usize;
            out.write(&s.arena[start..start + len]);
            /* Pad unless this is the last item in the row. */
            let next_exists = if o.fillrows {
                col + 1 < ncols && idx + 1 < s.nlines
            } else {
                let mut c2 = col + 1;
                let mut found = false;
                while c2 < ncols {
                    if c2 * nrows + row < s.nlines { found = true; break; }
                    c2 += 1;
                }
                found
            };
            if next_exists {
                let mut pad = maxw.saturating_sub(len);
                while pad > 0 { out.write(b" "); pad -= 1; }
            }
            col += 1;
        }
        if any || o.fillrows {
            out.write(b"\n");
        } else {
            out.write(b"\n");
        }
        row += 1;
    }
}

fn option_err(out: &mut dyn Sink, msg: &str) -> i32 {
    puts(out, "column: ");
    puts(out, msg);
    puts(out, "\n");
    1
}

fn file_err(out: &mut dyn Sink, name: &[u8], msg: &str) -> i32 {
    puts(out, "column: ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
    1
}

pub(super) fn cmd_column(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = Opts {
        table: false,
        fillrows: false,
        sep: [0u8; 64],
        sep_len: 0,
        sep_set: false,
        outsep: [b' '; 32],
        outsep_len: 2,
        width: 80,
    };
    o.outsep[0] = b' ';
    o.outsep[1] = b' ';
    let mut operands: [usize; 40] = [0; 40];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut end_opts = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if end_opts || a.len() < 2 || a[0] != b'-' {
            if nops < operands.len() { operands[nops] = i; nops += 1; }
            else { return option_err(out, "too many operands"); }
            i += 1;
            continue;
        }
        if a == b"--" {
            end_opts = true;
            i += 1;
            continue;
        }
        if a == b"--help" {
            puts(out, COLUMN_HELP);
            return 0;
        }
        if a == b"--version" {
            puts(out, "column (Novus OS nsh) 1.0\n");
            return 0;
        }
        if a.starts_with(b"--") {
            /* Long options with optional =VALUE or separate VALUE. */
            let mut name_end = 2usize;
            while name_end < a.len() && a[name_end] != b'=' { name_end += 1; }
            let name = &a[..name_end];
            let has_eq = name_end < a.len();
            let val_attached = if has_eq { Some(&a[name_end + 1..]) } else { None };
            let needs_val = name == b"--separator" || name == b"--output-separator" || name == b"--output-width";
            let mut val: Option<&[u8]> = val_attached;
            if needs_val && val.is_none() {
                i += 1;
                if i >= cmd.argc {
                    puts(out, "column: option requires an argument: '");
                    putb(out, name);
                    puts(out, "'\n");
                    return 1;
                }
                val = Some(cmd.argv[i]);
            }
            if name == b"--table" {
                if has_eq { return option_err(out, "option '--table' doesn't allow an argument"); }
                o.table = true;
            } else if name == b"--fillrows" {
                if has_eq { return option_err(out, "option '--fillrows' doesn't allow an argument"); }
                o.fillrows = true;
            } else if name == b"--separator" {
                let v = val.unwrap();
                if v.is_empty() { return option_err(out, "separator cannot be empty"); }
                if v.len() > o.sep.len() { return option_err(out, "separator too long"); }
                o.sep[..v.len()].copy_from_slice(v);
                o.sep_len = v.len();
                o.sep_set = true;
            } else if name == b"--output-separator" {
                let v = val.unwrap();
                if v.len() > o.outsep.len() { return option_err(out, "output separator too long"); }
                o.outsep[..v.len()].copy_from_slice(v);
                o.outsep_len = v.len();
            } else if name == b"--output-width" {
                match parse_usize(val.unwrap()) {
                    Some(w) if w > 0 => o.width = w,
                    _ => return option_err(out, "invalid --output-width value"),
                }
            } else {
                puts(out, "column: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            i += 1;
            continue;
        }
        /* Short options, including clusters like -tx and attached values. */
        let mut k = 1usize;
        while k < a.len() {
            let c = a[k];
            if c == b't' { o.table = true; k += 1; }
            else if c == b'x' { o.fillrows = true; k += 1; }
            else if c == b's' || c == b'o' || c == b'c' {
                let val: &[u8];
                if k + 1 < a.len() {
                    val = &a[k + 1..];
                    k = a.len();
                } else {
                    i += 1;
                    if i >= cmd.argc {
                        puts(out, "column: option requires an argument: '-");
                        out.write(&[c]);
                        puts(out, "'\n");
                        return 1;
                    }
                    val = cmd.argv[i];
                    k = a.len();
                }
                if c == b's' {
                    if val.is_empty() { return option_err(out, "separator cannot be empty"); }
                    if val.len() > o.sep.len() { return option_err(out, "separator too long"); }
                    o.sep[..val.len()].copy_from_slice(val);
                    o.sep_len = val.len();
                    o.sep_set = true;
                } else if c == b'o' {
                    if val.len() > o.outsep.len() { return option_err(out, "output separator too long"); }
                    o.outsep[..val.len()].copy_from_slice(val);
                    o.outsep_len = val.len();
                } else {
                    match parse_usize(val) {
                        Some(w) if w > 0 => o.width = w,
                        _ => return option_err(out, "invalid output width value"),
                    }
                }
            } else {
                puts(out, "column: invalid option -- '");
                out.write(&[c]);
                puts(out, "'\n");
                return 1;
            }
        }
        i += 1;
    }
    let s = st();
    s.alen = 0;
    s.nfields = 0;
    s.nlines = 0;
    s.maxcols = 0;
    {
        let mut rd = Reader::new(s);
        if nops == 0 {
            feed_stdin(stdin, &mut rd, &o);
        } else {
            let mut k = 0usize;
            while k < nops {
                let name = cmd.argv[operands[k]];
                if name == b"-" {
                    feed_stdin(stdin, &mut rd, &o);
                } else {
                    let mut abs = [0u8; PATH_MAX];
                    let an = shell.abs_path(name, &mut abs);
                    if an == 0 {
                        return file_err(out, name, "Invalid argument");
                    }
                    let ap = crate::shell::to_str(&abs[..an]);
                    match fs::stat(ap) {
                        None => return file_err(out, name, "No such file or directory"),
                        Some(v) if v.mode == fs::MODE_DIR => return file_err(out, name, "Is a directory"),
                        Some(_) => {}
                    }
                    let fd = match fs::open(ap, false) {
                        Some(f) => f,
                        None => return file_err(out, name, "Permission denied"),
                    };
                    feed_fd(fd, &mut rd, &o);
                    fs::close(fd);
                }
                if rd.too_large || rd.too_many { break; }
                k += 1;
            }
        }
        let _ = rd.eof(&o);
        if rd.too_large {
            return option_err(out, "input too large (limit 32768 bytes)");
        }
        if rd.too_many {
            return option_err(out, "too many lines or fields");
        }
    }
    if o.table {
        emit_table(s, &o, out);
    } else {
        emit_fill(s, &o, out);
    }
    0
}
