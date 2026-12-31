//! `fmt`: GNU-compatible paragraph reflow for text files.
//!
//! Reads lines from FILE operands (or standard input), joins consecutive
//! non-blank lines of the same indentation into paragraphs, and chooses line
//! breaks with the same dynamic-programming cost model as GNU coreutils fmt
//! (goal width, raggedness, widow/orphan and sentence costs).  Supports
//! `-c/--crown-margin`, `-s/--split-only`, `-t/--tagged-paragraph`,
//! `-u/--uniform-spacing`, `-w/--width`, `-g/--goal`,
//! `-p/--prefix=STRING`, the abbreviated `-WIDTH` form, `--help` and
//! `--version`.  All storage is static (no heap).

use core::cell::UnsafeCell;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const FMT_HELP: &str = r#"Usage: fmt [-WIDTH] [OPTION]... [FILE]...
Reformat each paragraph in the FILE(s), writing to standard output.
The option -WIDTH is an abbreviated form of --width=DIGITS.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -c, --crown-margin        preserve indentation of first two lines
  -p, --prefix=STRING       reformat only lines beginning with STRING,
                              reattaching the prefix to reformatted lines
  -s, --split-only          split long lines, but do not refill
  -t, --tagged-paragraph    indentation of first line different from second
  -u, --uniform-spacing     one space between words, two after sentences
  -w, --width=WIDTH         maximum line width (default of 75 columns)
  -g, --goal=WIDTH          goal width (default of 93% of width)
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/fmt>
or available locally via: info '(coreutils) fmt invocation'
"#;

const PARA_CAP: usize = 64 * 1024;
const MAX_WORDS: usize = 2048;
const TABWIDTH: i32 = 8;
const MAX_WIDTH_LIMIT: usize = 2500; /* GNU fmt: MAXCHARS / 2 */

/* Cost model constants, identical to GNU fmt. */
const LINE_COST: i64 = 70 * 70;
const SENTENCE_BONUS: i64 = 50 * 50;
const NOBREAK_COST: i64 = 600 * 600;
const PAREN_BONUS: i64 = 40 * 40;
const PUNCT_BONUS: i64 = 40 * 40;
const MAXCOST: i64 = i64::MAX / 4;

const FLAG_PAREN: u8 = 1;
const FLAG_PERIOD: u8 = 2;
const FLAG_PUNCT: u8 = 4;
const FLAG_FINAL: u8 = 8;

#[derive(Clone, Copy)]
struct Word {
    start: u32,
    length: i32,
    space: i32,
    flags: u8,
    line_length: i32,
    best_cost: i64,
    next_break: u32,
}

impl Word {
    const fn blank() -> Word {
        Word {
            start: 0,
            length: 0,
            space: 0,
            flags: 0,
            line_length: 0,
            best_cost: 0,
            next_break: 0,
        }
    }
}

struct Buffers {
    para: [u8; PARA_CAP],
    words: [Word; MAX_WORDS + 2],
}

unsafe impl Sync for Buffers {}

struct BuffersCell(UnsafeCell<Buffers>);
unsafe impl Sync for BuffersCell {}

static BUFS: BuffersCell = BuffersCell(UnsafeCell::new(Buffers {
    para: [0u8; PARA_CAP],
    words: [Word::blank(); MAX_WORDS + 2],
}));

fn bufs() -> &'static mut Buffers {
    unsafe { &mut *BUFS.0.get() }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "fmt: ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'fmt --help' for more information.\n");
}

#[derive(Clone, Copy)]
struct Cfg<'a> {
    max_width: i32,
    goal_width: i32,
    split: bool,
    uniform: bool,
    crown: bool,
    tagged: bool,
    prefix: &'a [u8],
    prefix_full: &'a [u8],
    prefix_len: i32,
    prefix_full_len: i32,
    prefix_lead_space: i32,
}

fn is_c_space(c: i32) -> bool {
    if c < 0 {
        return false;
    }
    matches!(c as u8, b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r')
}

fn short_cost(n: i64) -> i64 {
    let x = n * 10;
    x * x
}

fn ragged_cost(n: i64) -> i64 {
    short_cost(n) / 2
}

fn widow_cost(len: i64) -> i64 {
    200 * 200 / (len + 2)
}

fn orphan_cost(len: i64) -> i64 {
    150 * 150 / (len + 2)
}

fn is_open(b: u8) -> bool {
    matches!(b, b'(' | b'[' | b'\'' | b'`' | b'"')
}

fn is_close(b: u8) -> bool {
    matches!(b, b')' | b']' | b'\'' | b'"')
}

fn is_period(b: u8) -> bool {
    matches!(b, b'.' | b'?' | b'!')
}

fn base_cost(words: &[Word], this: usize) -> i64 {
    let mut cost = LINE_COST;
    if this > 0 {
        let prev = words[this - 1];
        if prev.flags & FLAG_PERIOD != 0 {
            if prev.flags & FLAG_FINAL != 0 {
                cost -= SENTENCE_BONUS;
            } else {
                cost += NOBREAK_COST;
            }
        } else if prev.flags & FLAG_PUNCT != 0 {
            cost -= PUNCT_BONUS;
        } else if this > 1 && words[this - 2].flags & FLAG_FINAL != 0 {
            cost += widow_cost(prev.length as i64);
        }
    }
    if words[this].flags & FLAG_PAREN != 0 {
        cost -= PAREN_BONUS;
    } else if words[this].flags & FLAG_FINAL != 0 {
        cost += orphan_cost(words[this].length as i64);
    }
    cost
}

fn line_cost(words: &[Word], word_limit: usize, next: usize, len: i32, goal: i32) -> i64 {
    if next == word_limit {
        return 0;
    }
    let n = goal - len;
    let mut cost = short_cost(n as i64);
    if words[next].next_break as usize != word_limit {
        let n2 = len - words[next].line_length;
        cost += ragged_cost(n2 as i64);
    }
    cost
}

/* Streaming byte reader used for both files and stdin. */
struct Reader<'a> {
    fd: Option<u64>,
    stdin: &'a mut Stdin,
    buf: [u8; 4096],
    pos: usize,
    len: usize,
    eof: bool,
    err: bool,
}

impl<'a> Reader<'a> {
    fn new(fd: Option<u64>, stdin: &'a mut Stdin) -> Reader<'a> {
        Reader {
            fd,
            stdin,
            buf: [0u8; 4096],
            pos: 0,
            len: 0,
            eof: false,
            err: false,
        }
    }

    fn getc(&mut self) -> i32 {
        if self.pos >= self.len {
            if self.eof || self.err {
                return -1;
            }
            let n = match self.fd {
                Some(f) => {
                    let x = fs::read(f, &mut self.buf);
                    if x < 0 {
                        self.err = true;
                        return -1;
                    }
                    x as usize
                }
                None => self.stdin.read(&mut self.buf),
            };
            if n == 0 {
                self.eof = true;
                self.pos = 0;
                self.len = 0;
                return -1;
            }
            self.pos = 0;
            self.len = n;
        }
        let b = self.buf[self.pos];
        self.pos += 1;
        b as i32
    }
}

struct Run<'a, 'b> {
    reader: &'a mut Reader<'b>,
    out: &'a mut dyn Sink,
    cfg: Cfg<'a>,
    tabs: bool,
    in_col: i32,
    out_col: i32,
    next_char: i32,
    next_prefix_indent: i32,
    prefix_indent: i32,
    first_indent: i32,
    other_indent: i32,
    last_line_length: i32,
    wptr: usize,
    word_limit: usize,
}

impl<'a, 'b> Run<'a, 'b> {
    fn getc(&mut self) -> i32 {
        self.reader.getc()
    }

    fn get_space(&mut self, mut c: i32) -> i32 {
        loop {
            if c == b' ' as i32 {
                self.in_col += 1;
                c = self.getc();
            } else if c == b'\t' as i32 {
                self.tabs = true;
                self.in_col = (self.in_col / TABWIDTH + 1) * TABWIDTH;
                c = self.getc();
            } else {
                return c;
            }
        }
    }

    fn get_prefix(&mut self) -> i32 {
        self.in_col = 0;
        let c0 = self.getc();
        let mut c = self.get_space(c0);
        if self.cfg.prefix_len == 0 {
            self.next_prefix_indent = if self.cfg.prefix_lead_space < self.in_col {
                self.cfg.prefix_lead_space
            } else {
                self.in_col
            };
        } else {
            self.next_prefix_indent = self.in_col;
            let full = self.cfg.prefix_full;
            let full_len = self.cfg.prefix_full_len as usize;
            let mut k = 0usize;
            while k < full_len {
                if c != full[k] as i32 {
                    return c;
                }
                self.in_col += 1;
                c = self.getc();
                k += 1;
            }
            c = self.get_space(c);
        }
        c
    }

    fn copy_rest(&mut self, mut c: i32) -> i32 {
        self.out_col = 0;
        if self.in_col > self.next_prefix_indent || (c != b'\n' as i32 && c != -1) {
            self.put_space(self.next_prefix_indent);
            let pref = self.cfg.prefix;
            let mut k = 0usize;
            while k < pref.len() && self.out_col != self.in_col {
                self.out.write(&[pref[k]]);
                self.out_col += 1;
                k += 1;
            }
            if c != b'\n' as i32 && c != -1 {
                self.put_space(self.in_col - self.out_col);
            }
            if c == -1 && self.in_col >= self.next_prefix_indent + self.cfg.prefix_len {
                self.out.write(b"\n");
            }
        }
        while c != b'\n' as i32 && c != -1 {
            self.out.write(&[c as u8]);
            c = self.getc();
        }
        c
    }

    fn same_para(&self, c: i32) -> bool {
        self.next_prefix_indent == self.prefix_indent
            && self.in_col >= self.next_prefix_indent + self.cfg.prefix_full_len
            && c != b'\n' as i32
            && c != -1
    }

    fn set_other_indent(&mut self, same_paragraph: bool) {
        if self.cfg.split {
            self.other_indent = self.first_indent;
        } else if self.cfg.crown {
            self.other_indent = if same_paragraph {
                self.in_col
            } else {
                self.first_indent
            };
        } else if self.cfg.tagged {
            if same_paragraph && self.in_col != self.first_indent {
                self.other_indent = self.in_col;
            } else if self.other_indent == self.first_indent {
                self.other_indent = if self.first_indent == 0 { 3 } else { 0 };
            }
        } else {
            self.other_indent = self.first_indent;
        }
    }

    fn check_punctuation(&mut self, idx: usize) {
        let flags;
        {
            let b = bufs();
            let w = b.words[idx];
            let start = w.start as usize;
            let len = w.length as usize;
            let txt = &b.para[start..start + len];
            let mut f = 0u8;
            if is_open(txt[0]) {
                f |= FLAG_PAREN;
            }
            let last = txt[len - 1];
            if last.is_ascii_punctuation() {
                f |= FLAG_PUNCT;
            }
            let mut finish = len - 1;
            while finish > 0 && is_close(txt[finish]) {
                finish -= 1;
            }
            if is_period(txt[finish]) {
                f |= FLAG_PERIOD;
            }
            flags = f;
        }
        bufs().words[idx].flags = flags;
    }

    fn get_line(&mut self, mut c: i32) -> Result<i32, &'static str> {
        loop {
            if self.word_limit >= MAX_WORDS {
                return Err("paragraph too long");
            }
            let start = self.wptr;
            {
                let b = bufs();
                b.words[self.word_limit] = Word::blank();
                b.words[self.word_limit].start = start as u32;
            }
            loop {
                if c == -1 || is_c_space(c) {
                    break;
                }
                if self.wptr >= PARA_CAP {
                    return Err("paragraph too long");
                }
                let b = bufs();
                b.para[self.wptr] = c as u8;
                self.wptr += 1;
                c = self.getc();
            }
            let len = (self.wptr - start) as i32;
            self.in_col += len;
            bufs().words[self.word_limit].length = len;
            let idx = self.word_limit;
            self.check_punctuation(idx);
            let space_start = self.in_col;
            c = self.get_space(c);
            let space = self.in_col - space_start;
            let period = bufs().words[idx].flags & FLAG_PERIOD != 0;
            let final_flag = c == -1 || (period && (c == b'\n' as i32 || space > 1));
            let mut sp = space;
            if c == b'\n' as i32 || c == -1 || self.cfg.uniform {
                sp = if final_flag { 2 } else { 1 };
            }
            {
                let b = bufs();
                let w = &mut b.words[idx];
                w.space = sp;
                if final_flag {
                    w.flags |= FLAG_FINAL;
                }
            }
            self.word_limit += 1;
            if c == b'\n' as i32 || c == -1 {
                break;
            }
        }
        Ok(self.get_prefix())
    }

    fn fmt_paragraph(&mut self) {
        let wl = self.word_limit;
        let b = bufs();
        b.words[wl].best_cost = 0;
        let saved_length = b.words[wl].length;
        b.words[wl].length = self.cfg.max_width;

        let mut start = wl;
        while start > 0 {
            start -= 1;
            let mut best = MAXCOST;
            let mut len = if start == 0 {
                self.first_indent
            } else {
                self.other_indent
            };
            len += b.words[start].length;
            let mut w = start;
            loop {
                w += 1;
                let mut wcost = line_cost(&b.words, wl, w, len, self.cfg.goal_width)
                    + b.words[w].best_cost;
                if start == 0 && self.last_line_length > 0 {
                    wcost += ragged_cost((len - self.last_line_length) as i64);
                }
                if wcost < best {
                    best = wcost;
                    b.words[start].next_break = w as u32;
                    b.words[start].line_length = len;
                }
                if w == wl {
                    break;
                }
                len += b.words[w - 1].space + b.words[w].length;
                if len >= self.cfg.max_width {
                    break;
                }
            }
            let bc = base_cost(&b.words, start);
            b.words[start].best_cost = best + bc;
        }
        b.words[wl].length = saved_length;
    }

    fn put_space(&mut self, space: i32) {
        let space_target = self.out_col + space;
        if self.tabs {
            let tab_target = space_target / TABWIDTH * TABWIDTH;
            if self.out_col + 1 < tab_target {
                while self.out_col < tab_target {
                    self.out.write(b"\t");
                    self.out_col = (self.out_col / TABWIDTH + 1) * TABWIDTH;
                }
            }
        }
        while self.out_col < space_target {
            self.out.write(b" ");
            self.out_col += 1;
        }
    }

    fn put_word(&mut self, idx: usize) {
        let (start, len) = {
            let b = bufs();
            (b.words[idx].start as usize, b.words[idx].length as usize)
        };
        let mut off = 0usize;
        while off < len {
            let n = core::cmp::min(256, len - off);
            let mut tmp = [0u8; 256];
            {
                let b = bufs();
                tmp[..n].copy_from_slice(&b.para[start + off..start + off + n]);
            }
            self.out.write(&tmp[..n]);
            off += n;
        }
        self.out_col += len as i32;
    }

    fn put_line(&mut self, w: usize, indent: i32) {
        self.out_col = 0;
        self.put_space(self.prefix_indent);
        let pref = self.cfg.prefix;
        self.out.write(pref);
        self.out_col += self.cfg.prefix_len;
        self.put_space(indent - self.out_col);
        let endline = {
            let b = bufs();
            (b.words[w].next_break as usize) - 1
        };
        let mut cur = w;
        while cur != endline {
            self.put_word(cur);
            let sp = bufs().words[cur].space;
            self.put_space(sp);
            cur += 1;
        }
        self.put_word(cur);
        self.last_line_length = self.out_col;
        self.out.write(b"\n");
    }

    fn put_paragraph(&mut self, finish: usize) {
        self.put_line(0, self.first_indent);
        let mut w = bufs().words[0].next_break as usize;
        while w != finish {
            self.put_line(w, self.other_indent);
            w = bufs().words[w].next_break as usize;
        }
    }

    fn get_paragraph(&mut self) -> Result<bool, &'static str> {
        self.last_line_length = 0;
        let mut c = self.next_char;
        while c == b'\n' as i32
            || c == -1
            || self.next_prefix_indent < self.cfg.prefix_lead_space
            || self.in_col < self.next_prefix_indent + self.cfg.prefix_full_len
        {
            c = self.copy_rest(c);
            if c == -1 {
                self.next_char = -1;
                return Ok(false);
            }
            self.out.write(b"\n");
            c = self.get_prefix();
        }
        self.prefix_indent = self.next_prefix_indent;
        self.first_indent = self.in_col;
        self.wptr = 0;
        self.word_limit = 0;
        c = self.get_line(c)?;
        let sp = self.same_para(c);
        self.set_other_indent(sp);

        if self.cfg.split {
            /* One input line per output line. */
        } else if self.cfg.crown {
            if self.same_para(c) {
                loop {
                    c = self.get_line(c)?;
                    if !(self.same_para(c) && self.in_col == self.other_indent) {
                        break;
                    }
                }
            }
        } else if self.cfg.tagged {
            if self.same_para(c) && self.in_col != self.first_indent {
                loop {
                    c = self.get_line(c)?;
                    if !(self.same_para(c) && self.in_col == self.other_indent) {
                        break;
                    }
                }
            }
        } else {
            while self.same_para(c) && self.in_col == self.other_indent {
                c = self.get_line(c)?;
            }
        }
        if self.word_limit == 0 {
            /* Should not happen for a non-blank input line, but keep safe. */
            self.next_char = c;
            return Ok(false);
        }
        {
            let b = bufs();
            b.words[self.word_limit - 1].flags |= FLAG_PERIOD | FLAG_FINAL;
        }
        self.next_char = c;
        Ok(true)
    }
}

fn format_stream(
    fd: Option<u64>,
    stdin: &mut Stdin,
    cfg: &Cfg,
    out: &mut dyn Sink,
) -> Result<(), &'static str> {
    let mut reader = Reader::new(fd, stdin);
    let mut run = Run {
        reader: &mut reader,
        out,
        cfg: *cfg,
        tabs: false,
        in_col: 0,
        out_col: 0,
        next_char: 0,
        next_prefix_indent: 0,
        prefix_indent: 0,
        first_indent: 0,
        other_indent: 0,
        last_line_length: 0,
        wptr: 0,
        word_limit: 0,
    };
    run.next_char = run.get_prefix();
    while run.get_paragraph()? {
        run.fmt_paragraph();
        run.put_paragraph(run.word_limit);
    }
    if run.reader.err {
        return Err("read error");
    }
    Ok(())
}

fn process_stream(
    fd: Option<u64>,
    stdin: &mut Stdin,
    cfg: &Cfg,
    out: &mut dyn Sink,
) -> Result<(), &'static str> {
    format_stream(fd, stdin, cfg, out)
}

enum OpenedInput {
    Fd(u64),
    Empty,
    Failed,
}

const INT_MAX_HALF: u64 = 2_147_483_647 / 2;

#[derive(Clone, Copy)]
enum FmtNumErr {
    Invalid,
    OutOfRange,
    TooLarge,
}

fn put_quote_arg(out: &mut dyn Sink, b: &[u8]) {
    puts(out, "'");
    for &c in b {
        match c {
            b'\\' => puts(out, "\\\\"),
            b'\'' => puts(out, "\\'"),
            b'\t' => puts(out, "\\t"),
            b'\n' => puts(out, "\\n"),
            b'\r' => puts(out, "\\r"),
            0x0b => puts(out, "\\v"),
            0x0c => puts(out, "\\f"),
            0x07 => puts(out, "\\a"),
            0x08 => puts(out, "\\b"),
            0x00..=0x1f | 0x7f => {
                let oct = [b'\\', b'0' + ((c >> 6) & 7), b'0' + ((c >> 3) & 7), b'0' + (c & 7)];
                out.write(&oct);
            }
            _ => out.write(&[c]),
        }
    }
    puts(out, "'");
}

fn num_diag(out: &mut dyn Sink, arg: &[u8], err: FmtNumErr) {
    puts(out, "fmt: invalid width: ");
    put_quote_arg(out, arg);
    match err {
        FmtNumErr::Invalid => puts(out, "\n"),
        FmtNumErr::OutOfRange => puts(out, ": Numerical result out of range\n"),
        FmtNumErr::TooLarge => puts(out, ": Value too large for defined data type\n"),
    }
}

fn parse_fmt_num(s: &[u8], max: u64) -> Result<u64, FmtNumErr> {
    let mut i = 0usize;
    while i < s.len()
        && matches!(s[i], b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r')
    {
        i += 1;
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    if i >= s.len() {
        return Err(FmtNumErr::Invalid);
    }
    let mut v: u64 = 0;
    while i < s.len() {
        let c = s[i];
        if !c.is_ascii_digit() {
            return Err(FmtNumErr::Invalid);
        }
        v = v.checked_mul(10).ok_or(FmtNumErr::TooLarge)?;
        v = v.checked_add((c - b'0') as u64).ok_or(FmtNumErr::TooLarge)?;
        i += 1;
    }
    if v > max {
        if v > INT_MAX_HALF {
            Err(FmtNumErr::TooLarge)
        } else {
            Err(FmtNumErr::OutOfRange)
        }
    } else {
        Ok(v)
    }
}

fn put_quoteaf(out: &mut dyn Sink, name: &[u8]) {
    let has_sq = name.contains(&b'\'');
    let has_dq = name.contains(&b'"');
    if !has_sq {
        puts(out, "'");
        putb(out, name);
        puts(out, "'");
    } else if !has_dq {
        puts(out, "\"");
        putb(out, name);
        puts(out, "\"");
    } else {
        puts(out, "'");
        for &c in name {
            if c == b'\'' {
                puts(out, "'\\''");
            } else {
                out.write(&[c]);
            }
        }
        puts(out, "'");
    }
}

fn open_error(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "fmt: cannot open ");
    put_quoteaf(out, name);
    puts(out, " for reading: ");
    puts(out, msg);
    puts(out, "\n");
}

fn open_input(shell: &Shell, name: &[u8], out: &mut dyn Sink) -> OpenedInput {
    if name.is_empty() {
        open_error(out, name, "No such file or directory");
        return OpenedInput::Failed;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        open_error(out, name, "No such file or directory");
        return OpenedInput::Failed;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            open_error(out, name, "No such file or directory");
            OpenedInput::Failed
        }
        Some(st) if st.mode == fs::MODE_DIR => OpenedInput::Empty,
        Some(_) => match fs::open(ap, false) {
            Some(fd) => OpenedInput::Fd(fd),
            None => {
                open_error(out, name, "Permission denied");
                OpenedInput::Failed
            }
        },
    }
}

const LONG_OPTS: [(&[u8], u8, u8); 9] = [
    (b"crown-margin", 0, b'c'),
    (b"prefix", 1, b'p'),
    (b"split-only", 0, b's'),
    (b"tagged-paragraph", 0, b't'),
    (b"uniform-spacing", 0, b'u'),
    (b"width", 1, b'w'),
    (b"goal", 1, b'g'),
    (b"help", 0, b'h'),
    (b"version", 0, b'v'),
];
pub(super) fn cmd_fmt(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut width_raw: Option<&[u8]> = None;
    let mut goal_raw: Option<&[u8]> = None;
    let mut split_only = false;
    let mut uniform = false;
    let mut crown = false;
    let mut tagged = false;
    let mut prefix_arg: Option<&[u8]> = None;
    let mut ops = [0usize; MAX_ARGS];
    let mut nops = 0usize;
    let mut only = false;
    let mut i = 1usize;
    /* GNU fmt recognizes -WIDTH only when it is the first argument. */
    if cmd.argc > 1 {
        let first = cmd.argv[1];
        if first.len() > 1 && first[0] == b'-' && first[1].is_ascii_digit() {
            width_raw = Some(&first[1..]);
            i = 2;
        }
    }
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq: Option<usize> = None;
            let mut q = 0usize;
            while q < body.len() {
                if body[q] == b'=' {
                    eq = Some(q);
                    break;
                }
                q += 1;
            }
            let name = match eq {
                Some(q) => &body[..q],
                None => body,
            };
            let val_opt = match eq {
                Some(q) => Some(&body[q + 1..]),
                None => None,
            };
            let mut hit = 0usize;
            let mut nmatches = 0usize;
            for (idx, &(optname, _, _)) in LONG_OPTS.iter().enumerate() {
                if optname.starts_with(name) {
                    nmatches += 1;
                    hit = idx;
                }
            }
            if nmatches == 0 {
                puts(out, "fmt: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                try_help(out);
                return 1;
            }
            if nmatches > 1 {
                puts(out, "fmt: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(optname, _, _) in LONG_OPTS.iter() {
                    if optname.starts_with(name) {
                        puts(out, " '--");
                        putb(out, optname);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                try_help(out);
                return 1;
            }
            let (optname, argkind, code) = LONG_OPTS[hit];
            if argkind == 0 && val_opt.is_some() {
                puts(out, "fmt: option '--");
                putb(out, optname);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            let value: Option<&[u8]> = if argkind == 1 {
                match val_opt {
                    Some(v) => Some(v),
                    None => {
                        if i + 1 >= cmd.argc {
                            puts(out, "fmt: option '--");
                            putb(out, optname);
                            puts(out, "' requires an argument\n");
                            try_help(out);
                            return 1;
                        }
                        i += 1;
                        Some(cmd.argv[i])
                    }
                }
            } else {
                None
            };
            match code {
                b'c' => crown = true,
                b's' => split_only = true,
                b't' => tagged = true,
                b'u' => uniform = true,
                b'p' => prefix_arg = value,
                b'w' => width_raw = value,
                b'g' => goal_raw = value,
                b'h' => {
                    puts(out, FMT_HELP);
                    return 0;
                }
                _ => {
                    puts(out, "fmt (Novus OS nsh) 1.0\n");
                    return 0;
                }
            }
            i += 1;
            continue;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            let mut k = 1usize;
            let mut consumed = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b's' => split_only = true,
                    b'u' => uniform = true,
                    b'c' => crown = true,
                    b't' => tagged = true,
                    b'w' | b'g' | b'p' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            consumed = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "fmt: option requires an argument -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                            try_help(out);
                            return 1;
                        };
                        match c {
                            b'p' => prefix_arg = Some(val),
                            b'w' => width_raw = Some(val),
                            _ => goal_raw = Some(val),
                        }
                        break;
                    }
                    _ => {
                        if c.is_ascii_digit() {
                            puts(out, "fmt: invalid option -- ");
                            out.write(&[c]);
                            puts(out, "; -WIDTH is recognized only when it is the first\noption; use -w N instead\n");
                        } else {
                            puts(out, "fmt: invalid option -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                        }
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

    let mut max_width: usize = 75;
    if let Some(w) = width_raw {
        match parse_fmt_num(w, MAX_WIDTH_LIMIT as u64) {
            Ok(v) => max_width = v as usize,
            Err(e) => {
                num_diag(out, w, e);
                return 1;
            }
        }
    }
    let goal_width: usize;
    if let Some(g) = goal_raw {
        match parse_fmt_num(g, max_width as u64) {
            Ok(v) => {
                goal_width = v as usize;
                if width_raw.is_none() {
                    max_width = goal_width + 10;
                }
            }
            Err(e) => {
                num_diag(out, g, e);
                return 1;
            }
        }
    } else {
        goal_width = max_width * (2 * (100 - 7) + 1) / 200;
    }

    let mut prefix_lead_space = 0usize;
    let mut prefix_full: &[u8] = b"";
    let mut prefix_trimmed: &[u8] = b"";
    if let Some(p) = prefix_arg {
        while prefix_lead_space < p.len() && p[prefix_lead_space] == b' ' {
            prefix_lead_space += 1;
        }
        prefix_full = &p[prefix_lead_space..];
        let mut end = prefix_full.len();
        while end > 0 && prefix_full[end - 1] == b' ' {
            end -= 1;
        }
        prefix_trimmed = &prefix_full[..end];
    }
    let cfg = Cfg {
        max_width: max_width as i32,
        goal_width: goal_width as i32,
        split: split_only,
        uniform,
        crown,
        tagged,
        prefix: prefix_trimmed,
        prefix_full,
        prefix_len: prefix_trimmed.len() as i32,
        prefix_full_len: prefix_full.len() as i32,
        prefix_lead_space: prefix_lead_space as i32,
    };

    if nops == 0 {
        if let Err(msg) = process_stream(None, stdin, &cfg, out) {
            diag(out, b"-", msg);
            return 1;
        }
        return 0;
    }
    let mut rc = 0i32;
    let mut n = 0usize;
    while n < nops {
        let name = cmd.argv[ops[n]];
        if name == b"-" {
            if let Err(msg) = process_stream(None, stdin, &cfg, out) {
                diag(out, b"-", msg);
                return 1;
            }
        } else {
            match open_input(shell, name, out) {
                OpenedInput::Fd(fd) => {
                    let res = process_stream(Some(fd), stdin, &cfg, out);
                    fs::close(fd);
                    if let Err(msg) = res {
                        diag(out, name, msg);
                        return 1;
                    }
                }
                OpenedInput::Empty => {}
                OpenedInput::Failed => rc = 1,
            }
        }
        n += 1;
    }
    rc
}
