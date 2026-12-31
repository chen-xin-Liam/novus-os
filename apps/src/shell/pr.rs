//! `pr`: paginate or columnate files for printing (GNU coreutils 8.32 subset).
//!
//! Implemented: file/stdin input, `-t/--omit-header`, `-T/--omit-pagination`,
//! `-d/--double-space`, `-l/--length`, `-o/--indent`, `-w/--width`,
//! `-W/--page-width`, `-h/--header`, `-D/--date-format` (strftime subset),
//! `-n/--number-lines[=SEP[DIGITS]]`, `-N/--first-line-number`, `-COLUMN`
//! column layout (down or `-a` across), `-m/--merge` parallel files,
//! `-s/--separator[=CHAR]`, `-S/--sep-string[=STRING]`, `-J/--join-lines`,
//! `-F/-f/--form-feed`, `-r/--no-file-warnings`, `+FIRST[:LAST]` /
//! `--pages=`, `-e/--expand-tabs`, `-i/--output-tabs`,
//! `-c/--show-control-chars`, `-v/--show-nonprinting`, `--help` and
//! `--version`.
//!
//! GNU pr's page geometry is reproduced exactly: a normal page is PAGE_LENGTH
//! lines (5 header lines, PAGE_LENGTH-10 body rows padded with blank lines,
//! 5 trailer lines); `-t` omits headers/trailers and uses the full PAGE_LENGTH
//! rows per page; `-F` uses the 5-line header, no body padding and a trailing
//! form feed; columns compute `col_width = (width - (cols-1)*sep_len) / cols`
//! and tab-compress their padding at 8-column stops. Input lines are buffered
//! in a static 64 KiB arena (no heap), like `column`; inputs larger than the
//! arena are rejected with a clear diagnostic. Tab expansion (`-e`), output
//! tabification (`-i`), control-character display (`-c`) and octal display
//! (`-v`) follow GNU coreutils 8.32 clump rules.

use core::cell::UnsafeCell;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const PR_TRY: &[u8] = b"Try 'pr --help' for more information.\n";

/* GNU pr getopt_long table order (26 entries).  Prefixes are resolved against
 * this list both for unique matches and for ambiguous-option diagnostics. */
const PR_LONG_OPTS: [&[u8]; 26] = [
    b"pages", b"columns", b"across", b"show-control-chars", b"double-space",
    b"date-format", b"expand-tabs", b"form-feed", b"header", b"output-tabs",
    b"join-lines", b"length", b"merge", b"number-lines", b"first-line-number",
    b"indent", b"no-file-warnings", b"separator", b"sep-string",
    b"omit-header", b"omit-pagination", b"show-nonprinting", b"width",
    b"page-width", b"help", b"version",
];

fn resolve_pr_long(name: &[u8]) -> (Option<usize>, usize) {
    let mut exact: Option<usize> = None;
    let mut found: Option<usize> = None;
    let mut count = 0usize;
    let mut k = 0usize;
    while k < PR_LONG_OPTS.len() {
        let m = PR_LONG_OPTS[k];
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
const PR_HELP: &[u8] = br#"Usage: pr [OPTION]... [FILE]...
Paginate or columnate FILE(s) for printing.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  +FIRST_PAGE[:LAST_PAGE], --pages=FIRST_PAGE[:LAST_PAGE]
                    begin [stop] printing with page FIRST_[LAST_]PAGE
  -COLUMN, --columns=COLUMN
                    output COLUMN columns and print columns down,
                    unless -a is used. Balance number of lines in the
                    columns on each page
  -a, --across      print columns across rather than down, used together
                    with -COLUMN
  -c, --show-control-chars
                    use hat notation (^G) and octal backslash notation
  -d, --double-space
                    double space the output
  -D, --date-format=FORMAT
                    use FORMAT for the header date
  -e[CHAR[WIDTH]], --expand-tabs[=CHAR[WIDTH]]
                    expand input CHARs (TABs) to tab WIDTH (8)
  -F, -f, --form-feed
                    use form feeds instead of newlines to separate pages
                    (by a 3-line page header with -F or a 5-line header
                    and trailer without -F)
  -h, --header=HEADER
                    use a centered HEADER instead of filename in page header,
                    -h "" prints a blank line, don't use -h""
  -i[CHAR[WIDTH]], --output-tabs[=CHAR[WIDTH]]
                    replace spaces with CHARs (TABs) to tab WIDTH (8)
  -J, --join-lines  merge full lines, turns off -W line truncation, no column
                    alignment, --sep-string[=STRING] sets separators
  -l, --length=PAGE_LENGTH
                    set the page length to PAGE_LENGTH (66) lines
                    (default number of lines of text 56, and with -F 63).
                    implies -t if PAGE_LENGTH <= 10
  -m, --merge       print all files in parallel, one in each column,
                    truncate lines, but join lines of full length with -J
  -n[SEP[DIGITS]], --number-lines[=SEP[DIGITS]]
                    number lines, use DIGITS (5) digits, then SEP (TAB),
                    default counting starts with 1st line of input file
  -N, --first-line-number=NUMBER
                    start counting with NUMBER at 1st line of first
                    page printed (see +FIRST_PAGE)
  -o, --indent=MARGIN
                    offset each line with MARGIN (zero) spaces, do not
                    affect -w or -W, MARGIN will be added to PAGE_WIDTH
  -r, --no-file-warnings
                    omit warning when a file cannot be opened
  -s[CHAR], --separator[=CHAR]
                    separate columns by a single character, default for CHAR
                    is the <TAB> character without -w and 'no char' with -w.
                    -s[CHAR] turns off line truncation of all 3 column
                    options (-COLUMN|-a -COLUMN|-m) except -w is set
  -S[STRING], --sep-string[=STRING]
                    separate columns by STRING,
                    without -S: Default separator <TAB> with -J and <space>
                    otherwise (same as -S" "), no effect on column options
  -t, --omit-header  omit page headers and trailers;
                     implied if PAGE_LENGTH <= 10
  -T, --omit-pagination
                    omit page headers and trailers, eliminate any pagination
                    by form feeds set in input files
  -v, --show-nonprinting
                    use octal backslash notation
  -w, --width=PAGE_WIDTH
                    set page width to PAGE_WIDTH (72) characters for
                    multiple text-column output only, -s[char] turns off (72)
  -W, --page-width=PAGE_WIDTH
                    set page width to PAGE_WIDTH (72) characters always,
                    truncate lines, except -J option is set, no interference
                    with -S or -s
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/pr>
or available locally via: info '(coreutils) pr invocation'
"#;

const ARENA_CAP: usize = 65536;
const MAX_LINES: usize = 8192;
const MAX_COLS: usize = 64;

#[derive(Clone, Copy)]
struct Line {
    off: u32,
    len: u32,
    no_nl: bool,
}

struct State {
    arena: [u8; ARENA_CAP],
    alen: usize,
    lines: [Line; MAX_LINES],
    nlines: usize,
    file_first: [usize; MAX_ARGS],
    file_cnt: [usize; MAX_ARGS],
    stdin_group_len: usize,
    stdin_pos: [usize; MAX_ARGS],
}

struct StateCell(UnsafeCell<State>);
unsafe impl Sync for StateCell {}

static PR_STATE: StateCell = StateCell(UnsafeCell::new(State {
    arena: [0u8; ARENA_CAP],
    alen: 0,
    lines: [Line { off: 0, len: 0, no_nl: false }; MAX_LINES],
    nlines: 0,
    file_first: [0usize; MAX_ARGS],
    file_cnt: [0usize; MAX_ARGS],
    stdin_group_len: 0,
    stdin_pos: [usize::MAX; MAX_ARGS],
}));

fn st() -> &'static mut State {
    unsafe { &mut *PR_STATE.0.get() }
}

fn line_no_nl(i: usize) -> bool {
    unsafe {
        let s = &*PR_STATE.0.get();
        s.lines[i].no_nl
    }
}

fn line_bytes(i: usize) -> &'static [u8] {
    unsafe {
        let s = &*PR_STATE.0.get();
        let l = s.lines[i];
        &s.arena[l.off as usize..l.off as usize + l.len as usize]
    }
}

fn reset_lines() {
    let s = st();
    s.alen = 0;
    s.nlines = 0;
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        out.write(b"0");
        return;
    }
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    while v > 0 {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.write(&buf[i..]);
}

fn name_safe(c: u8) -> bool {
    c.is_ascii_alphanumeric()
        || matches!(c, b'+' | b',' | b'-' | b'.' | b'/' | b'@' | b'_' | b'=' | b'%')
}

fn put_quoted_name(out: &mut dyn Sink, n: &[u8]) {
    if n.iter().all(|&c| name_safe(c)) {
        putb(out, n);
        return;
    }
    let has_sq = n.contains(&b'\'');
    let has_dq = n.contains(&b'"');
    let has_meta = n.iter().any(|&c| matches!(c, b'\\' | b'$' | b'`' | b'!'));
    if has_sq && !has_dq && !has_meta {
        out.write(b"\"");
        putb(out, n);
        out.write(b"\"");
    } else {
        out.write(b"'");
        for &c in n {
            if c == b'\'' {
                out.write(b"'\\''");
            } else {
                out.write(&[c]);
            }
        }
        out.write(b"'");
    }
}

fn errno_text(code: i64) -> &'static str {
    match code {
        crate::sys::SVC_EINVAL => "Invalid argument",
        crate::sys::SVC_EACCES => "Permission denied",
        crate::sys::SVC_EPERM => "Operation not permitted",
        crate::sys::SVC_ENOSPC => "No space left on device",
        crate::sys::SVC_EEXIST => "File exists",
        crate::sys::SVC_ENOENT => "No such file or directory",
        crate::sys::SVC_EFBIG => "File too large",
        crate::sys::SVC_ENAMETOOLONG => "File name too long",
        crate::sys::SVC_ENOTDIR => "Not a directory",
        crate::sys::SVC_EISDIR => "Is a directory",
        crate::sys::SVC_EIO => "Input/output error",
        crate::sys::SVC_EMFILE => "Too many open files",
        crate::sys::SVC_EROFS => "Read-only file system",
        _ => "Input/output error",
    }
}

fn parse_u64(s: &[u8]) -> Option<u64> {
    if s.is_empty() {
        return None;
    }
    let mut v = 0u64;
    for &c in s {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u64)?;
    }
    Some(v)
}

#[derive(Clone, Copy, PartialEq)]
enum SepMode {
    Default,
    Char,
    String,
}

struct Opts<'a> {
    cols: usize,
    cols_explicit: bool,
    across: bool,
    merge: bool,
    join: bool,
    omit_header: bool,
    form_feed: bool,
    double_space: bool,
    no_file_warnings: bool,
    page_len: usize,
    width: usize,
    width_kind: u8, /* 0 default, 1 -w, 2 -W */
    indent: usize,
    header: Option<&'a [u8]>,
    date_fmt: Option<&'a [u8]>,
    numbering: bool,
    num_sep: u8,
    num_digits: usize,
    first_line: u64,
    sep_mode: SepMode,
    sep_char: u8,
    sep_str: &'a [u8],
    first_page: u64,
    last_page: u64,
    expand_tabs: bool,
    input_tab_char: u8,
    input_tab_width: usize,
    output_tabs: bool,
    output_tab_char: u8,
    output_tab_width: usize,
    show_control: bool,
    show_nonprinting: bool,
}

impl<'a> Opts<'a> {
    fn new() -> Opts<'a> {
        Opts {
            cols: 1,
            cols_explicit: false,
            across: false,
            merge: false,
            join: false,
            omit_header: false,
            form_feed: false,
            double_space: false,
            no_file_warnings: false,
            page_len: 66,
            width: 72,
            width_kind: 0,
            indent: 0,
            header: None,
            date_fmt: None,
            numbering: false,
            num_sep: b'\t',
            num_digits: 5,
            first_line: 1,
            sep_mode: SepMode::Default,
            sep_char: b'\t',
            sep_str: b" ",
            first_page: 1,
            last_page: u64::MAX,
            expand_tabs: false,
            input_tab_char: b'\t',
            input_tab_width: 8,
            output_tabs: false,
            output_tab_char: b'\t',
            output_tab_width: 8,
            show_control: false,
            show_nonprinting: false,
        }
    }
}

fn cols_error(val: &[u8], out: &mut dyn Sink) -> i32 {
    puts(out, "pr: invalid number of columns: '");
    putb(out, val);
    puts(out, "'");
    if parse_u64(val) == Some(0) {
        puts(out, ": Numerical result out of range");
    }
    puts(out, "\n");
    1
}

fn invalid_arg(opt: &str, val: &[u8], out: &mut dyn Sink) -> i32 {
    puts(out, "pr: '");
    puts(out, opt);
    puts(out, "' extra characters or invalid number in the argument: '");
    putb(out, val);
    puts(out, "'\n");
    out.write(PR_TRY);
    1
}

fn invalid_tabarg(opt: u8, val: &[u8], overflow: bool, out: &mut dyn Sink) -> i32 {
    puts(out, "pr: '-");
    out.write(&[opt]);
    puts(out, "' extra characters or invalid number in the argument: '");
    putb(out, val);
    puts(out, "'");
    if overflow {
        puts(out, ": Value too large for defined data type");
    }
    puts(out, "\n");
    out.write(PR_TRY);
    1
}

/* GNU pr getoptarg() for -e/-i[CHAR[WIDTH]]:
 * a leading non-digit is the tab character, the rest (if any) is a
 * positive decimal tab width fitting in int. */
fn set_tabarg(opt: u8, rest: &[u8], ch: &mut u8, width: &mut usize, out: &mut dyn Sink) -> Option<i32> {
    if rest.is_empty() {
        return None;
    }
    let mut r = rest;
    if !r[0].is_ascii_digit() {
        *ch = r[0];
        r = &r[1..];
    }
    if r.is_empty() {
        return None;
    }
    let mut dstart = 0usize;
    if r[0] == b'+' {
        dstart = 1;
    }
    if dstart >= r.len() || !r[dstart].is_ascii_digit() {
        return Some(invalid_tabarg(opt, r, false, out));
    }
    let mut val = 0u64;
    let mut overflow = false;
    let mut i = dstart;
    while i < r.len() {
        let c = r[i];
        if !c.is_ascii_digit() {
            return Some(invalid_tabarg(opt, r, false, out));
        }
        match val.checked_mul(10).and_then(|v| v.checked_add((c - b'0') as u64)) {
            Some(v) => val = v,
            None => overflow = true,
        }
        i += 1;
    }
    if overflow || val > i32::MAX as u64 {
        return Some(invalid_tabarg(opt, r, true, out));
    }
    if val == 0 {
        return Some(invalid_tabarg(opt, r, false, out));
    }
    *width = val as usize;
    None
}

fn set_numbering_arg(rest: &[u8], o: &mut Opts, out: &mut dyn Sink) -> Option<i32> {
    o.numbering = true;
    if rest.is_empty() {
        o.num_sep = b'\t';
        o.num_digits = 5;
        return None;
    }
    if rest[0].is_ascii_digit() {
        match parse_u64(rest) {
            Some(0) | None => return Some(invalid_arg("-n", rest, out)),
            Some(v) => {
                if v > 1000 {
                    return Some(invalid_arg("-n", rest, out));
                }
                o.num_sep = b'\t';
                o.num_digits = v as usize;
                return None;
            }
        }
    }
    let sep = rest[0];
    let ds = &rest[1..];
    if ds.is_empty() {
        o.num_sep = sep;
        o.num_digits = 5;
        return None;
    }
    match parse_u64(ds) {
        Some(0) | None => Some(invalid_arg("-n", ds, out)),
        Some(v) => {
            if v > 1000 {
                return Some(invalid_arg("-n", ds, out));
            }
            o.num_sep = sep;
            o.num_digits = v as usize;
            None
        }
    }
}

fn required_value<'a>(c: u8, val: &'a [u8], o: &mut Opts<'a>, out: &mut dyn Sink) -> Option<i32> {
    match c {
        b'D' => o.date_fmt = Some(val),
        b'h' => o.header = Some(val),
        b'l' => match parse_u64(val) {
            Some(v) if v >= 1 => {
                if v > 1000000 {
                    puts(out, "pr: '-l PAGE_LENGTH' invalid number of lines: '");
                    putb(out, val);
                    puts(out, "': Numerical result out of range\n");
                    return Some(1);
                }
                o.page_len = v as usize;
                if o.page_len <= 10 {
                    o.omit_header = true;
                }
            }
            _ => {
                puts(out, "pr: '-l PAGE_LENGTH' invalid number of lines: '");
                putb(out, val);
                puts(out, "': Numerical result out of range\n");
                return Some(1);
            }
        },
        b'N' => match parse_u64(val) {
            Some(v) => o.first_line = v,
            None => {
                puts(out, "pr: '-N' extra characters or invalid number in the argument: '");
                putb(out, val);
                puts(out, "'\n");
                out.write(PR_TRY);
                return Some(1);
            }
        },
        b'o' => match parse_u64(val) {
            Some(v) if v <= 1_000_000 => o.indent = v as usize,
            _ => {
                puts(out, "pr: '-o' extra characters or invalid number in the argument: '");
                putb(out, val);
                puts(out, "'\n");
                out.write(PR_TRY);
                return Some(1);
            }
        },
        b'w' | b'W' => {
            let display = if c == b'w' { "'-w PAGE_WIDTH'" } else { "'-W PAGE_WIDTH'" };
            match parse_u64(val) {
                Some(v) if v >= 1 => {
                    o.width = v as usize;
                    o.width_kind = if c == b'w' { 1 } else { 2 };
                }
                _ => {
                    puts(out, "pr: ");
                    puts(out, display);
                    puts(out, " invalid number of characters: '");
                    putb(out, val);
                    let all_digits = !val.is_empty() && val.iter().all(|x| x.is_ascii_digit());
                    let neg_digits = val.len() > 1 && val[0] == b'-' && val[1..].iter().all(|x| x.is_ascii_digit());
                    if all_digits && val.len() > 18 {
                        puts(out, "': Value too large for defined data type\n");
                    } else if all_digits || neg_digits {
                        puts(out, "': Numerical result out of range\n");
                    } else {
                        puts(out, "'\n");
                    }
                    return Some(1);
                }
            }
        },
        _ => {}
    }
    None
}

enum Parsed {
    Ok,
    Exit(i32),
}

fn short_opt<'a>(c: u8, arg: &'a [u8], o: &mut Opts<'a>, out: &mut dyn Sink) -> Option<Parsed> {
    match c {
        b't' => o.omit_header = true,
        b'b' => {}
        b'T' => o.omit_header = true,
        b'd' => o.double_space = true,
        b'a' => o.across = true,
        b'm' => o.merge = true,
        b'J' => o.join = true,
        b'F' | b'f' => o.form_feed = true,
        b'r' => o.no_file_warnings = true,
        b'c' => o.show_control = true,
        b'v' => o.show_nonprinting = true,
        b'D' | b'h' | b'l' | b'N' | b'o' | b'w' | b'W' => {
            if let Some(rc) = required_value(c, arg, o, out) {
                return Some(Parsed::Exit(rc));
            }
        }
        b'n' => {
            if let Some(rc) = set_numbering_arg(arg, o, out) {
                return Some(Parsed::Exit(rc));
            }
        }
        b's' => {
            o.sep_mode = SepMode::Char;
            o.sep_str = if arg.is_empty() { b"\t" } else { arg };
            o.sep_char = o.sep_str[0];
        }
        b'S' => {
            o.sep_mode = SepMode::String;
            o.sep_str = arg;
        }
        b'e' => {
            o.expand_tabs = true;
            let mut ch = o.input_tab_char;
            let mut w = o.input_tab_width;
            if let Some(rc) = set_tabarg(b'e', arg, &mut ch, &mut w, out) {
                return Some(Parsed::Exit(rc));
            }
            o.input_tab_char = ch;
            o.input_tab_width = w;
        }
        b'i' => {
            o.output_tabs = true;
            let mut ch = o.output_tab_char;
            let mut w = o.output_tab_width;
            if let Some(rc) = set_tabarg(b'i', arg, &mut ch, &mut w, out) {
                return Some(Parsed::Exit(rc));
            }
            o.output_tab_char = ch;
            o.output_tab_width = w;
        }
        _ => {
            puts(out, "pr: invalid option -- '");
            out.write(&[c]);
            puts(out, "'\n");
            out.write(PR_TRY);
            return Some(Parsed::Exit(1));
        }
    }
    None
}

fn parse_pages(s: &[u8]) -> Option<(u64, u64)> {
    let mut colon = None;
    let mut i = 0usize;
    while i < s.len() {
        if s[i] == b':' {
            colon = Some(i);
            break;
        }
        i += 1;
    }
    let (a, b) = match colon {
        Some(k) => (&s[..k], Some(&s[k + 1..])),
        None => (s, None),
    };
    let first = parse_u64(a)?;
    if first == 0 {
        return None;
    }
    let last = match b {
        Some(x) => {
            let v = parse_u64(x)?;
            if v < first {
                return None;
            }
            v
        }
        None => u64::MAX,
    };
    Some((first, last))
}

fn long_opt<'a>(
    name: &[u8],
    val_opt: Option<&'a [u8]>,
    o: &mut Opts<'a>,
    out: &mut dyn Sink,
) -> Parsed {
    match name {
        b"pages" | b"columns" | b"date-format" | b"header" | b"length"
        | b"first-line-number" | b"indent" | b"width" | b"page-width" => {
            let val: &[u8];
            if let Some(v) = val_opt {
                val = v;
            } else {
                /* Long required argument is the next argv token: signal via
                 * a sentinel handled by the caller is awkward here, so return
                 * Exit(-2) with out untouched; caller retries after peeking. */
                let _ = val_opt;
                return Parsed::Exit(-2);
            }
            let c = match name {
                b"pages" => {
                    match parse_pages(val) {
                        Some((a, b)) => {
                            o.first_page = a;
                            o.last_page = b;
                        }
                        None => {
                            puts(out, "pr: invalid --pages argument '");
                            putb(out, val);
                            puts(out, "'\n");
                            return Parsed::Exit(1);
                        }
                    }
                    return Parsed::Ok;
                }
                b"columns" => {
                    match parse_u64(val) {
                        Some(v) if v >= 1 && v as usize <= MAX_COLS => {
                            o.cols = v as usize;
                            o.cols_explicit = true;
                            return Parsed::Ok;
                        }
                        _ => return Parsed::Exit(cols_error(val, out)),
                    }
                }
                b"date-format" => b'D',
                b"header" => b'h',
                b"length" => b'l',
                b"first-line-number" => b'N',
                b"indent" => b'o',
                b"width" => b'w',
                _ => b'W',
            };
            if let Some(rc) = required_value(c, val, o, out) {
                return Parsed::Exit(rc);
            }
            Parsed::Ok
        }
        b"number-lines" => match set_numbering_arg(val_opt.unwrap_or(b""), o, out) {
            Some(rc) => Parsed::Exit(rc),
            None => Parsed::Ok,
        },
        b"separator" => {
            o.sep_mode = SepMode::Char;
            let v = val_opt.unwrap_or(b"");
            o.sep_str = if v.is_empty() { b"\t" } else { v };
            o.sep_char = o.sep_str[0];
            Parsed::Ok
        }
        b"sep-string" => {
            o.sep_mode = SepMode::String;
            o.sep_str = val_opt.unwrap_or(b" ");
            Parsed::Ok
        }
        b"expand-tabs" => {
            o.expand_tabs = true;
            if let Some(v) = val_opt {
                if !v.is_empty() {
                    let mut ch = o.input_tab_char;
                    let mut w = o.input_tab_width;
                    if let Some(rc) = set_tabarg(b'e', v, &mut ch, &mut w, out) {
                        return Parsed::Exit(rc);
                    }
                    o.input_tab_char = ch;
                    o.input_tab_width = w;
                }
            }
            Parsed::Ok
        }
        b"output-tabs" => {
            o.output_tabs = true;
            if let Some(v) = val_opt {
                if !v.is_empty() {
                    let mut ch = o.output_tab_char;
                    let mut w = o.output_tab_width;
                    if let Some(rc) = set_tabarg(b'i', v, &mut ch, &mut w, out) {
                        return Parsed::Exit(rc);
                    }
                    o.output_tab_char = ch;
                    o.output_tab_width = w;
                }
            }
            Parsed::Ok
        }
        _ => {
            if val_opt.is_some() {
                puts(out, "pr: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\n");
                out.write(PR_TRY);
                return Parsed::Exit(1);
            }
            match name {
                b"help" => { out.write(PR_HELP); return Parsed::Exit(0); }
                b"version" => { puts(out, "pr (Novus OS nsh) 1.0\n"); return Parsed::Exit(0); }
                b"across" => o.across = true,
                b"double-space" => o.double_space = true,
                b"form-feed" => o.form_feed = true,
                b"join-lines" => o.join = true,
                b"merge" => o.merge = true,
                b"no-file-warnings" => o.no_file_warnings = true,
                b"omit-header" | b"omit-pagination" => o.omit_header = true,
                b"show-control-chars" => o.show_control = true,
                b"show-nonprinting" => o.show_nonprinting = true,
                _ => {}
            }
            Parsed::Ok
        }
    }
}

/* ---------------------------------------------------------------------- */
/* Input loading                                                           */

enum Loaded {
    Ok,
    Err(i32),
    /* A read error in the middle of a file (EISDIR) is fatal: GNU pr stops
     * before touching the following operands, while a missing file is only
     * reported and skipped. */
    Fatal(i32),
}

fn load_stream(shell: &Shell, name: Option<&[u8]>, stdin: &mut Stdin, out: &mut dyn Sink, warn: bool) -> Loaded {
    let mut fd: Option<u64> = None;
    let mut use_stdin = name.is_none();
    if let Some(n) = name {
        if n == b"-" {
            use_stdin = true;
        } else {
            if n.is_empty() {
                if warn { puts(out, "pr: '': No such file or directory\n"); }
                return Loaded::Err(1);
            }
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(n, &mut abs);
            if an == 0 {
                if warn {
                    puts(out, "pr: ");
                    put_quoted_name(out, n);
                    puts(out, ": File name too long\n");
                }
                return Loaded::Err(1);
            }
            let ap = to_str(&abs[..an]);
            match fs::stat(ap) {
                None => {
                    if warn {
                        puts(out, "pr: ");
                        put_quoted_name(out, n);
                        puts(out, ": No such file or directory\n");
                    }
                    return Loaded::Err(1);
                }
                Some(s) if s.mode == fs::MODE_DIR => {
                    if warn {
                        puts(out, "pr: ");
                        put_quoted_name(out, n);
                        puts(out, ": Is a directory\n");
                    }
                    return Loaded::Fatal(1);
                }
                Some(_) => match fs::openat(fs::AT_FDCWD, ap, fs::O_RDONLY) {
                    Ok(f) => fd = Some(f),
                    Err(e) => {
                        if warn {
                            puts(out, "pr: ");
                            put_quoted_name(out, n);
                            puts(out, ": ");
                            puts(out, errno_text(e));
                            puts(out, "\n");
                        }
                        return Loaded::Err(1);
                    }
                },
            }
        }
    }

    let s = st();
    let mut line_start = s.alen;
    let mut pending = false;
    let mut buf = [0u8; 4096];
    let mut read_err = 0i64;
    loop {
        let n = if use_stdin {
            stdin.read(&mut buf)
        } else {
            let r = fs::read(fd.unwrap(), &mut buf);
            if r < 0 {
                read_err = r;
                break;
            }
            r as usize
        };
        if n == 0 {
            break;
        }
        let s = st();
        let mut i = 0usize;
        while i < n {
            let b = buf[i];
            if b == b'\n' {
                if s.nlines >= MAX_LINES {
                    if let Some(f) = fd {
                        fs::close(f);
                    }
                    puts(out, "pr: input too large for nsh buffer\n");
                    return Loaded::Err(1);
                }
                let len = s.alen - line_start;
                s.lines[s.nlines] = Line { off: line_start as u32, len: len as u32, no_nl: false };
                s.nlines += 1;
                line_start = s.alen;
                pending = false;
            } else {
                if s.alen >= ARENA_CAP {
                    if let Some(f) = fd {
                        fs::close(f);
                    }
                    puts(out, "pr: input too large for nsh buffer\n");
                    return Loaded::Err(1);
                }
                s.arena[s.alen] = b;
                s.alen += 1;
                pending = true;
            }
            i += 1;
        }
    }
    if read_err < 0 {
        if let Some(f) = fd {
            fs::close(f);
        }
        if warn {
            let label: &[u8] = name.unwrap_or(b"-");
            puts(out, "pr: ");
            put_quoted_name(out, label);
            puts(out, ": ");
            puts(out, errno_text(read_err));
            puts(out, "\n");
        }
        return Loaded::Err(1);
    }
    let s = st();
    if pending {
        if s.nlines >= MAX_LINES {
            if let Some(f) = fd {
                fs::close(f);
            }
            puts(out, "pr: input too large for nsh buffer\n");
            return Loaded::Err(1);
        }
        let len = s.alen - line_start;
        s.lines[s.nlines] = Line { off: line_start as u32, len: len as u32, no_nl: true };
        s.nlines += 1;
    }
    if let Some(f) = fd {
        fs::close(f);
    }
    Loaded::Ok
}

/* ---------------------------------------------------------------------- */
/* Header date formatting (subset of strftime)                             */

fn two(out: &mut dyn Sink, v: u32) {
    out.write(&[b'0' + ((v / 10) % 10) as u8, b'0' + (v % 10) as u8]);
}

fn format_date(fmt: &[u8], out: &mut dyn Sink) {
    let now = crate::sys::localtime();
    let (year, month, day, hour, minute, second, weekday) = match now {
        Some(t) => (t.year as u32, t.month as u32, t.day as u32,
                    t.hour as u32, t.minute as u32, t.second as u32, t.weekday as u32),
        None => (1970, 1, 1, 0, 0, 0, 4),
    };
    const MON_S: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
    const MON_L: [&str; 12] = ["January", "February", "March", "April", "May", "June",
                               "July", "August", "September", "October", "November", "December"];
    const DAY_S: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];
    let mi = if month >= 1 && month <= 12 { (month - 1) as usize } else { 0 };
    let wi = (weekday % 7) as usize;
    let mut i = 0usize;
    while i < fmt.len() {
        if fmt[i] != b'%' || i + 1 >= fmt.len() {
            out.write(&[fmt[i]]);
            i += 1;
            continue;
        }
        i += 1;
        let c = fmt[i];
        i += 1;
        match c {
            b'%' => out.write(b"%"),
            b'n' => out.write(b"\n"),
            b't' => out.write(b"\t"),
            b'Y' => {
                let mut b = [0u8; 4];
                b[0] = b'0' + ((year / 1000) % 10) as u8;
                b[1] = b'0' + ((year / 100) % 10) as u8;
                b[2] = b'0' + ((year / 10) % 10) as u8;
                b[3] = b'0' + (year % 10) as u8;
                out.write(&b);
            }
            b'y' => two(out, year % 100),
            b'm' => two(out, month),
            b'd' => two(out, day),
            b'e' => {
                out.write(&[if day < 10 { b' ' } else { b'0' + (day / 10) as u8 }]);
                out.write(&[b'0' + (day % 10) as u8]);
            }
            b'H' => two(out, hour),
            b'M' => two(out, minute),
            b'S' => two(out, second),
            b'R' => {
                two(out, hour);
                out.write(b":");
                two(out, minute);
            }
            b'T' => {
                two(out, hour);
                out.write(b":");
                two(out, minute);
                out.write(b":");
                two(out, second);
            }
            b'F' => {
                let mut b = [0u8; 4];
                b[0] = b'0' + ((year / 1000) % 10) as u8;
                b[1] = b'0' + ((year / 100) % 10) as u8;
                b[2] = b'0' + ((year / 10) % 10) as u8;
                b[3] = b'0' + (year % 10) as u8;
                out.write(&b);
                out.write(b"-");
                two(out, month);
                out.write(b"-");
                two(out, day);
            }
            b'b' | b'h' => puts(out, MON_S[mi]),
            b'B' => puts(out, MON_L[mi]),
            b'a' => puts(out, DAY_S[wi]),
            b'I' => {
                let h12 = match hour % 12 { 0 => 12, x => x };
                two(out, h12);
            }
            b'p' => puts(out, if hour < 12 { "AM" } else { "PM" }),
            b'j' => {
                const CUM: [u32; 12] = [0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334];
                let mut doy = CUM[mi] + day;
                let leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
                if leap && month > 2 {
                    doy += 1;
                }
                let b = [b'0' + ((doy / 100) % 10) as u8,
                         b'0' + ((doy / 10) % 10) as u8,
                         b'0' + (doy % 10) as u8];
                out.write(&b);
            }
            b'Z' => puts(out, "UTC"),
            b'z' => puts(out, "+0000"),
            _ => {
                out.write(b"%");
                out.write(&[c]);
            }
        }
    }
}

fn emit_header_line(o: &Opts, title: &[u8], page: u64, out: &mut dyn Sink) {
    let mut date = [0u8; 512];
    let dfmt: &[u8] = o.date_fmt.unwrap_or(b"%Y-%m-%d %H:%M");
    /* Format into a temporary sink to keep format_date reusable. */
    struct ArrSink<'a> { buf: &'a mut [u8], n: usize }
    impl<'a> Sink for ArrSink<'a> {
        fn write(&mut self, data: &[u8]) {
            let take = (self.buf.len() - self.n).min(data.len());
            self.buf[self.n..self.n + take].copy_from_slice(&data[..take]);
            self.n += take;
        }
    }
    let mut asink = ArrSink { buf: &mut date, n: 0 };
    format_date(dfmt, &mut asink);
    let date_len = asink.n;
    let hdr = title;
    let mut pbuf = [0u8; 40];
    let page_len = {
        let p = &mut pbuf[..];
        let mut n = 0usize;
        for &c in b"Page " {
            p[n] = c;
            n += 1;
        }
        let mut digits = [0u8; 20];
        let mut dn = 0usize;
        let mut v = page;
        if v == 0 {
            digits[0] = b'0';
            dn = 1;
        } else {
            while v > 0 {
                digits[dn] = b'0' + (v % 10) as u8;
                v /= 10;
                dn += 1;
            }
        }
        while dn > 0 {
            dn -= 1;
            p[n] = digits[dn];
            n += 1;
        }
        n
    };
    let w = o.width;
    for _ in 0..o.indent {
        out.write(b" ");
    }
    out.write(&date[..date_len]);
    let mut cursor = date_len;
    let page_start = if w >= page_len { w - page_len } else { 0 };
    if !hdr.is_empty() {
        let sum = date_len + page_start;
        let desired = if sum > hdr.len() { (sum - hdr.len()) / 2 } else { 0 };
        let pos = if cursor > 0 && desired <= cursor { cursor + 1 } else { desired };
        let mut sp = cursor;
        while sp < pos {
            out.write(b" ");
            sp += 1;
        }
        out.write(hdr);
        cursor = pos + hdr.len();
    }
    let desired_p = page_start;
    let mut ppos = desired_p;
    if cursor > 0 && ppos <= cursor {
        ppos = cursor + 1;
    }
    let mut sp = cursor;
    while sp < ppos {
        out.write(b" ");
        sp += 1;
    }
    out.write(&pbuf[..page_len]);
}

/* ---------------------------------------------------------------------- */
/* Row writer with tab-compressed column padding                           */

fn is_c_print(c: u8) -> bool {
    c >= 0x20 && c <= 0x7e
}

struct Row<'a> {
    out: &'a mut dyn Sink,
    tabify: bool,
    tab_char: u8,
    tab_width: usize,
    col: isize,
    pending: isize,
}

impl<'a> Row<'a> {
    fn new(out: &'a mut dyn Sink, o: &Opts, tabify: bool) -> Row<'a> {
        Row {
            out,
            tabify,
            tab_char: o.output_tab_char,
            tab_width: o.output_tab_width,
            col: 0,
            pending: 0,
        }
    }

    fn pos_after_tab(&self, h: isize) -> isize {
        let w = self.tab_width as isize;
        h + w - (h % w)
    }

    fn flush_spaces(&mut self) {
        if self.pending <= 0 {
            self.pending = 0;
            return;
        }
        let goal = self.col + self.pending;
        while goal - self.col > 1 {
            let next = self.pos_after_tab(self.col);
            if next <= goal {
                self.out.write(&[self.tab_char]);
                self.col = next;
            } else {
                break;
            }
        }
        while self.col < goal {
            self.out.write(b" ");
            self.col += 1;
        }
        self.pending = 0;
    }

    fn pad_to(&mut self, target: usize) {
        let t = target as isize;
        if self.tabify {
            self.pending = t - self.col;
        } else {
            if t > self.col {
                let mut h = self.col;
                while h < t {
                    self.out.write(b" ");
                    h += 1;
                }
            }
            self.col = t;
        }
    }

    fn put_char(&mut self, c: u8) {
        if self.tabify {
            if c == b' ' {
                self.pending += 1;
                return;
            }
            if self.pending > 0 {
                self.flush_spaces();
            }
            if !is_c_print(c) {
                if c == 0x08 {
                    self.col -= 1;
                }
            } else {
                self.col += 1;
            }
            self.out.write(&[c]);
        } else {
            self.out.write(&[c]);
        }
    }

    fn write_sep(&mut self, sep: &[u8]) {
        for &b in sep {
            if b == b' ' {
                self.pending += 1;
            } else {
                if self.pending > 0 {
                    self.flush_spaces();
                }
                self.out.write(&[b]);
                self.col += 1;
            }
        }
        if self.pending > 0 {
            self.flush_spaces();
        }
    }

    fn finish_stored(&mut self, start: usize, input_pos: isize) {
        if self.pending == 0 {
            self.col = start as isize + input_pos;
        }
    }

    fn eol(&mut self) {
        self.pending = 0;
        self.out.write(b"\n");
    }
}

#[derive(Clone, Copy)]
struct Clump {
    kind: u8, /* 0 raw byte, 1 spaces, 2 octal escape, 3 caret, 4 empty */
    b: u8,
    n: usize,
    w: isize,
}

fn make_clump(c: u8, pos: isize, o: &Opts) -> Clump {
    if c == o.input_tab_char || c == b'\t' {
        let wper = if c == o.input_tab_char {
            o.input_tab_width
        } else {
            8
        };
        let wi = wper as isize;
        let w = wi - (pos % wi);
        if o.expand_tabs {
            Clump { kind: 1, b: b' ', n: w as usize, w }
        } else {
            Clump { kind: 0, b: c, n: 1, w }
        }
    } else if !is_c_print(c) {
        if o.show_nonprinting {
            Clump { kind: 2, b: c, n: 4, w: 4 }
        } else if o.show_control {
            if c < 0x80 {
                Clump { kind: 3, b: c, n: 2, w: 2 }
            } else {
                Clump { kind: 2, b: c, n: 4, w: 4 }
            }
        } else if c == 0x08 {
            if pos == 0 {
                Clump { kind: 4, b: c, n: 0, w: 0 }
            } else {
                Clump { kind: 0, b: c, n: 1, w: -1 }
            }
        } else {
            Clump { kind: 0, b: c, n: 1, w: 0 }
        }
    } else {
        Clump { kind: 0, b: c, n: 1, w: 1 }
    }
}

fn advance_pos(pos: isize, c: Clump) -> isize {
    if c.w < 0 {
        if pos == 0 {
            0
        } else if pos <= -c.w {
            0
        } else {
            pos + c.w
        }
    } else {
        pos + c.w
    }
}

fn emit_clump(row: &mut Row, c: Clump) {
    match c.kind {
        0 => row.put_char(c.b),
        1 => {
            let mut i = 0usize;
            while i < c.n {
                row.put_char(b' ');
                i += 1;
            }
        }
        2 => {
            row.put_char(b'\\');
            row.put_char(b'0' + ((c.b >> 6) & 7));
            row.put_char(b'0' + ((c.b >> 3) & 7));
            row.put_char(b'0' + (c.b & 7));
        }
        3 => {
            row.put_char(b'^');
            row.put_char(c.b ^ 0x40);
        }
        _ => {}
    }
}

fn number_digits_tail(num: u64, digits: usize, tail: &mut [u8; 24]) -> (usize, usize) {
    let mut tmp = [0u8; 24];
    let mut dn = 0usize;
    let mut v = num;
    if v == 0 {
        tmp[0] = b'0';
        dn = 1;
    } else {
        while v > 0 {
            tmp[dn] = b'0' + (v % 10) as u8;
            v /= 10;
            dn += 1;
        }
    }
    let used = if dn > digits { digits } else { dn };
    /* Return the last `used` digits, most-significant first. */
    let mut i = 0usize;
    while i < used {
        tail[i] = tmp[used - 1 - i];
        i += 1;
    }
    (used, dn)
}

fn number_field_width(o: &Opts) -> usize {
    let digits = o.num_digits;
    if o.num_sep == b'\t' {
        digits + (8 - (digits % 8))
    } else {
        digits + 1
    }
}

fn write_number_prefix(row: &mut Row, num: u64, o: &Opts, cols: usize) -> usize {
    let digits = o.num_digits;
    let mut tail = [0u8; 24];
    let (used, _) = number_digits_tail(num, digits, &mut tail);
    let mut lead = digits - used;
    while lead > 0 {
        row.put_char(b' ');
        lead -= 1;
    }
    let mut i = 0usize;
    while i < used {
        row.put_char(tail[i]);
        i += 1;
    }
    if cols > 1 {
        if o.num_sep == b'\t' {
            let tw = 8 - (digits % 8);
            let mut s = 0usize;
            while s < tw {
                row.put_char(b' ');
                s += 1;
            }
            digits + tw
        } else {
            row.put_char(o.num_sep);
            digits + 1
        }
    } else if o.num_sep == b'\t' {
        row.put_char(b'\t');
        row.col = row.pos_after_tab(row.col);
        digits + (8 - (digits % 8))
    } else {
        row.put_char(o.num_sep);
        digits + 1
    }
}

fn line_would_suppress(raw: &[u8], o: &Opts, truncate: bool, limit: usize) -> bool {
    if !truncate || raw.is_empty() {
        return false;
    }
    let c = make_clump(raw[0], 0, o);
    advance_pos(0, c) > limit as isize
}

fn write_number_and_line(
    row: &mut Row,
    raw: &[u8],
    o: &Opts,
    cols: usize,
    want_num: bool,
    num: u64,
    truncate: bool,
    limit: usize,
    stored_mode: bool,
    content_start: usize,
    parallel_files: bool,
) -> bool {
    let mut input_pos = 0isize;
    let mut num_width = 0usize;
    if raw.is_empty() {
        if want_num {
            num_width = write_number_prefix(row, num, o, cols);
        }
        if truncate && want_num && !parallel_files {
            input_pos += num_width as isize;
        }
        if stored_mode {
            row.finish_stored(content_start, input_pos);
        }
        return true;
    }
    let c0 = make_clump(raw[0], 0, o);
    let first_pos = advance_pos(0, c0);
    if truncate && first_pos > limit as isize {
        return false;
    }
    if want_num {
        num_width = write_number_prefix(row, num, o, cols);
    }
    input_pos = first_pos;
    if truncate && want_num && !parallel_files {
        input_pos += num_width as isize;
    }
    emit_clump(row, c0);
    let mut i = 1usize;
    while i < raw.len() {
        let c = make_clump(raw[i], input_pos, o);
        let np = advance_pos(input_pos, c);
        if truncate && np > limit as isize {
            break;
        }
        input_pos = np;
        emit_clump(row, c);
        i += 1;
    }
    if stored_mode {
        row.finish_stored(content_start, input_pos);
    }
    true
}

/* ---------------------------------------------------------------------- */
/* Page rendering                                                          */

fn render_single_page_rows(
    start: usize,
    cnt: usize,
    total: usize,
    cols: usize,
    across: bool,
    o: &Opts,
    col_width: usize,
    out: &mut dyn Sink,
) -> (usize, usize) {
    /* Renders the rows of one page; returns (input_rows, body_lines_emitted). */
    let _ = total;
    let (rows, base, rem) = if across {
        let r = if cnt == 0 { 0 } else { (cnt + cols - 1) / cols };
        (r, 0usize, 0usize)
    } else {
        let b = cnt / cols;
        let m = cnt % cols;
        (b + if m > 0 { 1 } else { 0 }, b, m)
    };
    let mut emitted = 0usize;
    let sep: &[u8];
    let padded: bool;
    let join: bool;
    if o.join {
        sep = match o.sep_mode { SepMode::String | SepMode::Char => o.sep_str, _ => b"\t" };
        padded = false;
        join = true;
    } else {
        match o.sep_mode {
            SepMode::Default => { sep = b" "; padded = true; join = false; }
            SepMode::String => { sep = o.sep_str; padded = true; join = false; }
            SepMode::Char => {
                sep = o.sep_str;
                padded = o.width_kind != 0;
                join = false;
            }
        }
    }
    let trunc_cols = if join {
        false
    } else if cols == 1 {
        o.width_kind == 2
    } else {
        !(o.sep_mode == SepMode::Char && o.width_kind == 0)
    };
    let tabify = cols > 1 || o.output_tabs;
    let stored_mode = cols > 1 && !across;
    let mut cells: [usize; MAX_COLS] = [usize::MAX; MAX_COLS];
    for r in 0..rows {
        let mut last: isize = -1;
        for j in 0..cols {
            let idx = if across {
                start + r * cols + j
            } else {
                let len_j = base + if j < rem { 1 } else { 0 };
                if r < len_j {
                    let minjr = if j < rem { j } else { rem };
                    start + j * base + minjr + r
                } else {
                    start + cnt
                }
            };
            if idx < start + cnt && idx < total {
                cells[j] = idx;
                last = j as isize;
            } else {
                cells[j] = usize::MAX;
            }
        }
        if last < 0 {
            out.write(b"\n");
            emitted += 1;
            if o.double_space {
                out.write(b"\n");
                emitted += 1;
            }
            continue;
        }
        let lastu = last as usize;
        let mut row = Row::new(&mut *out, o, tabify);
        let slot = col_width + sep.len();
        let mut printed_any = false;
        for j in 0..=lastu {
            let idx = cells[j];
            let present = idx != usize::MAX;
            let mut suppressed = false;
            if present {
                let raw0 = line_bytes(idx);
                suppressed = line_would_suppress(raw0, o, trunc_cols, col_width);
                if suppressed && (!stored_mode || line_no_nl(idx)) {
                    continue;
                }
            }
            if j == 0 {
                row.pad_to(o.indent);
            } else if padded {
                let prev_start = o.indent + (j - 1) * slot;
                row.pad_to(prev_start + col_width);
                row.write_sep(sep);
            } else {
                row.write_sep(sep);
            }
            if present {
                if suppressed {
                    /* Stored-column mode keeps an empty line record for a
                     * suppressed first clump, so the slot and separators are
                     * still emitted. */
                    printed_any = true;
                    continue;
                }
                let raw = line_bytes(idx);
                let want_num = o.numbering;
                let num = o.first_line.wrapping_add(idx as u64);
                let start_j = if padded { o.indent + j * slot } else { o.indent };
                let ok = write_number_and_line(
                    &mut row, raw, o, cols, want_num, num, trunc_cols, col_width,
                    stored_mode, start_j, false,
                );
                if ok {
                    printed_any = true;
                }
            }
        }
        if !printed_any {
            continue;
        }
        row.eol();
        emitted += 1;
        if o.double_space && (cols == 1 || r + 1 < rows) {
            out.write(b"\n");
            emitted += 1;
        }
    }
    (rows, emitted)
}

fn render_single_stream(
    n: usize,
    title: &[u8],
    o: &Opts,
    col_width: usize,
    input_rows_cap: usize,
    rows_cap: usize,
    cols: usize,
    out: &mut dyn Sink,
) -> i32 {
    if n == 0 {
        return 0;
    }
    let capacity = input_rows_cap * cols;
    if capacity == 0 {
        return 0;
    }
    let page_count = ((n + capacity - 1) / capacity) as u64;
    if o.first_page > page_count {
        puts(out, "pr: starting page number ");
        put_u64(out, o.first_page);
        puts(out, " exceeds page count ");
        put_u64(out, page_count);
        puts(out, "\n");
        return 0;
    }
    let mut p = 1u64;
    while p <= page_count {
        if p >= o.first_page && p <= o.last_page {
            let start = ((p - 1) as usize) * capacity;
            let cnt = if n - start > capacity { capacity } else { n - start };
            if !o.omit_header {
                for _ in 0..o.indent {
                    out.write(b" ");
                }
                out.write(b"\n\n");
                emit_header_line(o, title, p, out);
                out.write(b"\n\n\n");
            }
            let (_, emitted) = render_single_page_rows(start, cnt, n, cols, o.across, o, col_width, out);
            if !o.omit_header {
                if o.form_feed {
                    out.write(b"\x0c");
                } else {
                    let mut e = emitted;
                    while e < rows_cap {
                        out.write(b"\n");
                        e += 1;
                    }
                    out.write(b"\n\n\n\n\n");
                }
            }
        }
        p += 1;
    }
    0
}

fn render_merge(
    nfiles: usize,
    o: &Opts,
    col_width: usize,
    input_rows_cap: usize,
    rows_cap: usize,
    out: &mut dyn Sink,
) -> i32 {
    let mut max_lines = 0usize;
    {
        let s = st();
        for j in 0..nfiles {
            if s.file_cnt[j] > max_lines {
                max_lines = s.file_cnt[j];
            }
        }
    }
    if max_lines == 0 {
        return 0;
    }
    let page_count = ((max_lines + input_rows_cap - 1) / input_rows_cap) as u64;
    if o.first_page > page_count {
        puts(out, "pr: starting page number ");
        put_u64(out, o.first_page);
        puts(out, " exceeds page count ");
        put_u64(out, page_count);
        puts(out, "\n");
        return 0;
    }
    let sep: &[u8];
    let padded: bool;
    let join: bool;
    if o.join {
        sep = match o.sep_mode { SepMode::String | SepMode::Char => o.sep_str, _ => b"\t" };
        padded = false;
        join = true;
    } else {
        match o.sep_mode {
            SepMode::Default => { sep = b" "; padded = true; join = false; }
            SepMode::String => { sep = o.sep_str; padded = true; join = false; }
            SepMode::Char => {
                sep = o.sep_str;
                padded = o.width_kind != 0;
                join = false;
            }
        }
    }
    let trunc_cols = if join {
        false
    } else if nfiles == 1 {
        o.width_kind == 2
    } else {
        !(o.sep_mode == SepMode::Char && o.width_kind == 0)
    };
    let num_extra = if o.numbering { number_field_width(o) } else { 0 };
    let mut p = 1u64;
    while p <= page_count {
        if p >= o.first_page && p <= o.last_page {
            let mut rows = input_rows_cap;
            let base_local = ((p - 1) as usize) * input_rows_cap;
            {
                let s = st();
                let mut max_rem = 0usize;
                for j in 0..nfiles {
                    let rem = s.file_cnt[j].saturating_sub(base_local);
                    if rem > max_rem {
                        max_rem = rem;
                    }
                }
                if max_rem < rows {
                    rows = max_rem;
                }
            }
            if !o.omit_header {
                for _ in 0..o.indent {
                    out.write(b" ");
                }
                out.write(b"\n\n");
                let title: &[u8] = match o.header {
                    Some(h) => h,
                    None => b"",
                };
                emit_header_line(o, title, p, out);
                out.write(b"\n\n\n");
            }
            let tabify = nfiles > 1 || o.output_tabs;
            let mut emitted = 0usize;
            let mut r = 0usize;
            while r < rows {
                let mut will_print = o.numbering;
                if !will_print {
                    let mut wj = 0usize;
                    while wj < nfiles {
                        let s = st();
                        let local = base_local + r;
                        if local < s.file_cnt[wj] {
                            let wi = if s.stdin_pos[wj] != usize::MAX {
                                s.file_first[wj]
                                    + local * s.stdin_group_len
                                    + s.stdin_pos[wj]
                            } else {
                                s.file_first[wj] + local
                            };
                            if !line_would_suppress(line_bytes(wi), o, trunc_cols, col_width) {
                                will_print = true;
                                break;
                            }
                        }
                        wj += 1;
                    }
                }
                if !will_print {
                    r += 1;
                    continue;
                }
                let mut row = Row::new(&mut *out, o, tabify);
                let slot = col_width + sep.len();
                let mut printed_any = false;
                for j in 0..nfiles {
                    let (present, idx) = {
                        let s = st();
                        let local = base_local + r;
                        if local < s.file_cnt[j] {
                            if s.stdin_pos[j] != usize::MAX {
                                (
                                    true,
                                    s.file_first[j]
                                        + local * s.stdin_group_len
                                        + s.stdin_pos[j],
                                )
                            } else {
                                (true, s.file_first[j] + local)
                            }
                        } else {
                            (false, 0usize)
                        }
                    };
                    if present {
                        let raw0 = line_bytes(idx);
                        if line_would_suppress(raw0, o, trunc_cols, col_width) {
                            continue;
                        }
                    }
                    if j == 0 {
                        row.pad_to(o.indent);
                        if !present && !o.numbering {
                            row.flush_spaces();
                        }
                    } else if padded {
                        let prev_start = o.indent + (j - 1) * slot;
                        row.pad_to(prev_start + col_width + num_extra);
                        row.write_sep(sep);
                    } else {
                        row.write_sep(sep);
                    }
                    if present {
                        let raw = line_bytes(idx);
                        let want_num = o.numbering && j == 0;
                        let num = o.first_line.wrapping_add(r as u64);
                        let start_j = if padded { o.indent + j * slot } else { o.indent };
                        let ok = write_number_and_line(
                            &mut row, raw, o, nfiles, want_num, num, trunc_cols, col_width,
                            false, start_j, true,
                        );
                        if ok {
                            printed_any = true;
                        }
                    } else if o.numbering && j == 0 {
                        /* GNU numbers every merged row, even after the first
                         * file has reached EOF (empty column keeps its number). */
                        let num = o.first_line.wrapping_add(r as u64);
                        let start_j = if padded { o.indent + j * slot } else { o.indent };
                        let ok = write_number_and_line(
                            &mut row, b"", o, nfiles, true, num, trunc_cols, col_width,
                            false, start_j, true,
                        );
                        if ok {
                            printed_any = true;
                        }
                    }
                }
                if !printed_any {
                    r += 1;
                    continue;
                }
                row.eol();
                emitted += 1;
                if o.double_space {
                    out.write(b"\n");
                    emitted += 1;
                }
                r += 1;
            }
            if !o.omit_header {
                if o.form_feed {
                    out.write(b"\x0c");
                } else {
                    let mut e = emitted;
                    while e < rows_cap {
                        out.write(b"\n");
                        e += 1;
                    }
                    out.write(b"\n\n\n\n\n");
                }
            }
        }
        p += 1;
    }
    0
}

/* ---------------------------------------------------------------------- */

pub(super) fn cmd_pr(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = Opts::new();
    let mut files: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nfiles = 0usize;
    let mut stop = false;
    let mut col_buf = [0u8; 32];
    let mut col_len = 0usize;
    let mut col_pos = 0usize;
    let mut col_overflow = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !stop {
            if a == b"--" {
                stop = true;
                i += 1;
                continue;
            }
            if a.len() > 1 && a[0] == b'+' && a[1] != b'-' {
                let mut d_end = 1usize;
                while d_end < a.len() && a[d_end].is_ascii_digit() {
                    d_end += 1;
                }
                if d_end == 1 {
                    puts(out, "pr: invalid + argument '");
                    putb(out, &a[1..]);
                    puts(out, "'\n");
                    return 1;
                }
                let first_v = parse_u64(&a[1..d_end]).unwrap_or(0);
                let mut is_pages = false;
                let fp = first_v;
                let mut lp = u64::MAX;
                if d_end == a.len() {
                    if first_v >= 1 {
                        is_pages = true;
                    }
                } else if a[d_end] == b':' {
                    let rest = &a[d_end + 1..];
                    if rest.is_empty() || !rest.iter().all(|c| c.is_ascii_digit()) {
                        puts(out, "pr: invalid + argument '");
                        putb(out, &a[1..]);
                        puts(out, "'\n");
                        return 1;
                    }
                    let last_v = parse_u64(rest).unwrap_or(0);
                    if first_v >= 1 && last_v >= first_v {
                        is_pages = true;
                        lp = last_v;
                    }
                }
                if is_pages {
                    o.first_page = fp;
                    o.last_page = lp;
                } else {
                    /* Not a page range: GNU treats it as a file operand. */
                    if nfiles < MAX_ARGS {
                        files[nfiles] = a;
                        nfiles += 1;
                    }
                }
                i += 1;
                continue;
            }
            if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
                /* --option: required args without '=' consume next token. */
                let body = &a[2..];
                let mut eq = None;
                let mut k = 0usize;
                while k < body.len() {
                    if body[k] == b'=' {
                        eq = Some(k);
                        break;
                    }
                    k += 1;
                }
                let name = match eq { Some(k) => &body[..k], None => body };
                let eq_val = eq.map(|k| &body[k + 1..]);
                let (resolved, matches) = resolve_pr_long(name);
                let canonical: &[u8] = match resolved {
                    Some(idx) => PR_LONG_OPTS[idx],
                    None => {
                        if matches > 1 {
                            puts(out, "pr: option '");
                            putb(out, a);
                            puts(out, "' is ambiguous; possibilities:");
                            for &m in PR_LONG_OPTS.iter() {
                                if name.len() <= m.len() && &m[..name.len()] == name {
                                    puts(out, " '--");
                                    putb(out, m);
                                    puts(out, "'");
                                }
                            }
                            puts(out, "\n");
                        } else {
                            puts(out, "pr: unrecognized option '");
                            putb(out, a);
                            puts(out, "'\n");
                        }
                        out.write(PR_TRY);
                        return 1;
                    }
                };
                col_pos = 0;
                if canonical == b"columns" {
                    col_len = 0;
                }
                let needs_next = eq.is_none()
                    && matches!(canonical, b"pages" | b"columns" | b"date-format" | b"header"
                        | b"length" | b"first-line-number" | b"indent" | b"width" | b"page-width");
                if needs_next {
                    if i + 1 >= cmd.argc {
                        puts(out, "pr: option '--");
                        putb(out, canonical);
                        puts(out, "' requires an argument\n");
                        out.write(PR_TRY);
                        return 1;
                    }
                    let val = cmd.argv[i + 1];
                    match canonical {
                        b"pages" => match parse_pages(val) {
                            Some((fp, lp)) => { o.first_page = fp; o.last_page = lp; }
                            None => {
                                puts(out, "pr: invalid --pages argument '");
                                putb(out, val);
                                puts(out, "'\n");
                                return 1;
                            }
                        },
                        b"columns" => match parse_u64(val) {
                            Some(v) if v >= 1 && v as usize <= MAX_COLS => {
                                o.cols = v as usize;
                                o.cols_explicit = true;
                            }
                            _ => return cols_error(val, out),
                        },
                        b"date-format" => o.date_fmt = Some(val),
                        b"header" => o.header = Some(val),
                        b"length" => if let Some(rc) = required_value(b'l', val, &mut o, out) { return rc; },
                        b"first-line-number" => if let Some(rc) = required_value(b'N', val, &mut o, out) { return rc; },
                        b"indent" => if let Some(rc) = required_value(b'o', val, &mut o, out) { return rc; },
                        b"width" => if let Some(rc) = required_value(b'w', val, &mut o, out) { return rc; },
                        b"page-width" => if let Some(rc) = required_value(b'W', val, &mut o, out) { return rc; },
                        _ => {}
                    }
                    i += 2;
                    continue;
                }
                match long_opt(canonical, eq_val, &mut o, out) {
                    Parsed::Ok => {}
                    Parsed::Exit(rc) => return rc,
                }
                i += 1;
                continue;
            }
            if a.len() > 1 && a[0] == b'-' && a != b"-" {
                let mut j = 1usize;
                while j < a.len() {
                    let c = a[j];
                    j += 1;
                    if c.is_ascii_digit() {
                        if col_pos < col_buf.len() {
                            col_buf[col_pos] = c;
                        }
                        col_pos += 1;
                        col_len = col_pos;
                        col_overflow = col_pos > col_buf.len();
                        continue;
                    }
                    col_pos = 0;
                    let takes_req = matches!(c, b'D' | b'h' | b'l' | b'N' | b'o' | b'w' | b'W');
                    let takes_opt = matches!(c, b'n' | b's' | b'S' | b'e' | b'i');
                    let arg: &[u8];
                    if takes_req || takes_opt {
                        if j < a.len() {
                            arg = &a[j..];
                            j = a.len();
                        } else if takes_req {
                            if i + 1 >= cmd.argc {
                                puts(out, "pr: option requires an argument -- '");
                                out.write(&[c]);
                                puts(out, "'\n");
                                out.write(PR_TRY);
                                return 1;
                            }
                            i += 1;
                            arg = cmd.argv[i];
                        } else {
                            arg = b"";
                        }
                    } else {
                        arg = b"";
                    }
                    match short_opt(c, arg, &mut o, out) {
                        None => {}
                        Some(Parsed::Exit(rc)) => return rc,
                        Some(Parsed::Ok) => {}
                    }
                }
                i += 1;
                continue;
            }
        }
        if nfiles < MAX_ARGS {
            files[nfiles] = a;
            nfiles += 1;
        }
        i += 1;
    }

    if col_len > 0 {
        let vlen = if col_len < col_buf.len() { col_len } else { col_buf.len() };
        let val = &col_buf[..vlen];
        if col_overflow {
            return cols_error(val, out);
        }
        match parse_u64(val) {
            Some(v) if v >= 1 && v as usize <= MAX_COLS => {
                o.cols = v as usize;
                o.cols_explicit = true;
            }
            _ => return cols_error(val, out),
        }
    }

    if o.merge {
        if o.cols_explicit {
            puts(out, "pr: cannot specify number of columns when printing in parallel\n");
            return 1;
        }
        o.cols = if nfiles > 0 { nfiles } else { 1 };
        if o.cols > MAX_COLS {
            puts(out, "pr: too many files for parallel printing\n");
            return 1;
        }
    }
    if o.page_len <= 10 {
        o.omit_header = true;
    }

    /* Validate computed column width before reading any file, like GNU. */
    let cols = o.cols;
    let sep_len: usize = if o.join {
        0
    } else {
        match o.sep_mode {
            SepMode::Default => 1,
            SepMode::Char => o.sep_str.len(),
            SepMode::String => o.sep_str.len(),
        }
    };
    let col_width: usize = if cols <= 1 {
        o.width
    } else if o.join {
        o.width
    } else if o.sep_mode == SepMode::Char && o.width_kind == 0 {
        /* -s without an explicit width: no padding and no truncation. */
        o.width
    } else {
        let need = (cols - 1).saturating_mul(sep_len);
        let num_used = if o.merge && o.numbering && nfiles > 0 {
            number_field_width(&o)
        } else {
            0
        };
        if num_used.saturating_add(need).saturating_add(cols) > o.width {
            puts(out, "pr: page width too narrow\n");
            return 1;
        }
        (o.width - num_used - need) / cols
    };

    let rows_cap = if o.omit_header { o.page_len } else { o.page_len - 10 };
    let input_rows_cap = if o.double_space {
        let r = rows_cap / 2;
        if r == 0 { 1 } else { r }
    } else {
        rows_cap
    };

    let mut rc = 0i32;
    if o.merge {
        reset_lines();
        let count = if nfiles == 0 { 1 } else { nfiles };
        let mut stdin_count = 0usize;
        if nfiles > 0 {
            let mut sk = 0usize;
            while sk < nfiles {
                if files[sk] == b"-" {
                    stdin_count += 1;
                }
                sk += 1;
            }
        }
        let mut shared_base = 0usize;
        let mut shared_total = 0usize;
        let mut shared_loaded = false;
        let mut stdin_seen = 0usize;
        {
            let s = st();
            s.stdin_group_len = if stdin_count > 1 { stdin_count } else { 0 };
            let mut sp = 0usize;
            while sp < MAX_ARGS {
                s.stdin_pos[sp] = usize::MAX;
                sp += 1;
            }
        }
        let mut loaded = 0usize;
        let mut k = 0usize;
        while k < count {
            let name: Option<&[u8]> = if nfiles == 0 { None } else { Some(files[k]) };
            if stdin_count > 1 && name == Some(b"-") {
                if !shared_loaded {
                    let before = st().nlines;
                    match load_stream(shell, name, stdin, out, !o.no_file_warnings) {
                        Loaded::Ok => {
                            let after = st().nlines;
                            shared_base = before;
                            shared_total = after - before;
                            shared_loaded = true;
                        }
                        Loaded::Err(e) => {
                            rc = e;
                        }
                        Loaded::Fatal(e) => {
                            rc = e;
                            break;
                        }
                    }
                }
                if shared_loaded {
                    let pos = stdin_seen;
                    stdin_seen += 1;
                    let rows = if shared_total > pos {
                        (shared_total - pos + stdin_count - 1) / stdin_count
                    } else {
                        0
                    };
                    st().file_first[loaded] = shared_base;
                    st().file_cnt[loaded] = rows;
                    st().stdin_pos[loaded] = pos;
                    loaded += 1;
                }
                k += 1;
                continue;
            }
            let before = st().nlines;
            match load_stream(shell, name, stdin, out, !o.no_file_warnings) {
                Loaded::Ok => {
                    let after = st().nlines;
                    st().file_first[loaded] = before;
                    st().file_cnt[loaded] = after - before;
                    st().stdin_pos[loaded] = usize::MAX;
                    loaded += 1;
                }
                Loaded::Err(e) => {
                    rc = e;
                    if o.no_file_warnings {
                        /* still continue with remaining files */
                    }
                }
                Loaded::Fatal(e) => {
                    rc = e;
                    break;
                }
            }
            k += 1;
        }
        if loaded > 0 {
            render_merge(loaded, &o, col_width, input_rows_cap, rows_cap, out);
        }
        return rc;
    }

    let count = if nfiles == 0 { 1 } else { nfiles };
    let mut k = 0usize;
    while k < count {
        reset_lines();
        let name: Option<&[u8]> = if nfiles == 0 { None } else { Some(files[k]) };
        match load_stream(shell, name, stdin, out, !o.no_file_warnings) {
            Loaded::Ok => {
                let n = st().nlines;
                let title: &[u8] = match o.header {
                    Some(h) => h,
                    None => match name {
                        Some(x) if x != b"-" => x,
                        _ => b"",
                    },
                };
                let r = render_single_stream(n, title, &o, col_width, input_rows_cap, rows_cap, cols, out);
                if r != 0 {
                    rc = r;
                }
            }
            Loaded::Err(e) => {
                rc = e;
            }
            Loaded::Fatal(e) => {
                rc = e;
                break;
            }
        }
        k += 1;
    }
    rc
}