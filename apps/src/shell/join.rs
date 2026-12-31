//! `join`: join lines of two files on a common field.
//!
//! nsh had no `join` builtin, so `join a.txt b.txt`, `join -a1 -o ...` and
//! `join -t: -1 2` failed with "join: command not found". Both inputs are
//! loaded into fixed static storage (no heap), split into fields and merged
//! line by line with duplicate-group cross products. Supported GNU-compatible
//! features: default blank field splitting with trailing empty field, `-t
//! CHAR`, `-1/-2/-j`, `-a/-v` unpaired output, `-e EMPTY`, `-o FORMAT`
//! (including `auto` and multiple `-o`), `-i`, `--header`, `--check-order`,
//! `--nocheck-order`, `-z/--zero-terminated`, `--`, one stdin operand `-`,
//! and GNU diagnostics. Capacity is bounded (96 KiB / 2048 lines per file);
//! exceeding it is diagnosed rather than truncating.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;

const TRY_HELP: &[u8] = b"Try 'join --help' for more information.\n";
const JOIN_HELP_USAGE: &[u8] = b"Usage: join [OPTION]... FILE1 FILE2
For each pair of input lines with identical join fields, write a line to
standard output.  The default join field is the first, delimited by blanks.

When FILE1 or FILE2 (not both) is -, read standard input.

  -a FILENUM        also print unpairable lines from file FILENUM, where
                      FILENUM is 1 or 2, corresponding to FILE1 or FILE2
  -e EMPTY          replace missing input fields with EMPTY
  -i, --ignore-case  ignore differences in case when comparing fields
  -j FIELD          equivalent to '-1 FIELD -2 FIELD'
  -o FORMAT         obey FORMAT while constructing output line
  -t CHAR           use CHAR as input and output field separator
  -v FILENUM        like -a FILENUM, but suppress joined output lines
  -1 FIELD          join on this FIELD of file 1
  -2 FIELD          join on this FIELD of file 2
  --check-order     check that the input is correctly sorted, even
                      if all input lines are pairable
  --nocheck-order   do not check that the input is correctly sorted
  --header          treat the first line in each file as field headers,
                      print them without trying to pair them
  -z, --zero-terminated     line delimiter is NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

Unless -t CHAR is given, leading blanks separate fields and are ignored,
else fields are separated by CHAR.  Any FIELD is a field number counted
from 1.  FORMAT is one or more comma or blank separated specifications,
each being 'FILENUM.FIELD' or '0'.  Default FORMAT outputs the join field,
the remaining fields from FILE1, the remaining fields from FILE2, all
separated by CHAR.  If FORMAT is the keyword 'auto', then the first
line of each file determines the number of fields output for each line.

Important: FILE1 and FILE2 must be sorted on the join fields.
E.g., use \"sort -k 1b,1\" if 'join' has no options,
or use \"join -t ''\" if 'sort' has no options.
Note, comparisons honor the rules specified by 'LC_COLLATE'.
If the input is not sorted and some lines cannot be joined, a
warning message will be given.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/join>
or available locally via: info '(coreutils) join invocation'
";
const JOIN_LONG_OPTS: [&[u8]; 7] = [
    b"ignore-case", b"check-order", b"nocheck-order", b"zero-terminated",
    b"header", b"help", b"version",
];
const DATA_MAX: usize = 96 * 1024;
const MAX_LINES: usize = 2048;
const MAX_SPECS: usize = 64;

#[derive(Clone, Copy)]
struct LineRec {
    off: u32,
    len: u32,
    no: u32,
}

struct FileStore {
    data: UnsafeCell<[u8; DATA_MAX]>,
    lines: UnsafeCell<[LineRec; MAX_LINES]>,
}

struct Store {
    f1: FileStore,
    f2: FileStore,
}

unsafe impl Sync for Store {}

static STORE: Store = Store {
    f1: FileStore {
        data: UnsafeCell::new([0u8; DATA_MAX]),
        lines: UnsafeCell::new([LineRec { off: 0, len: 0, no: 0 }; MAX_LINES]),
    },
    f2: FileStore {
        data: UnsafeCell::new([0u8; DATA_MAX]),
        lines: UnsafeCell::new([LineRec { off: 0, len: 0, no: 0 }; MAX_LINES]),
    },
};

fn store_data(f: usize) -> *mut u8 {
    if f == 0 {
        STORE.f1.data.get() as *mut u8
    } else {
        STORE.f2.data.get() as *mut u8
    }
}

fn store_lines(f: usize) -> *mut LineRec {
    if f == 0 {
        STORE.f1.lines.get() as *mut LineRec
    } else {
        STORE.f2.lines.get() as *mut LineRec
    }
}

fn get_line(f: usize, i: usize) -> LineRec {
    unsafe { *store_lines(f).add(i) }
}

fn set_line(f: usize, i: usize, rec: LineRec) {
    unsafe {
        *store_lines(f).add(i) = rec;
    }
}

fn line_slice(f: usize, i: usize) -> &'static [u8] {
    let r = get_line(f, i);
    unsafe { core::slice::from_raw_parts(store_data(f).add(r.off as usize), r.len as usize) }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn try_help(out: &mut dyn Sink) {
    putb(out, TRY_HELP);
}

/* GNU quote() in the C locale: wrap in single quotes, escape backslash and
 * apostrophe, and use short/octal escapes for control bytes.  join uses this
 * for the multi-character -t diagnostic. */
fn put_quoted(out: &mut dyn Sink, b: &[u8]) {
    puts(out, "'");
    for &ch in b {
        match ch {
            b'\'' => puts(out, "\\'"),
            b'\\' => puts(out, "\\\\"),
            0x07 => puts(out, "\\a"),
            0x08 => puts(out, "\\b"),
            b'\t' => puts(out, "\\t"),
            b'\n' => puts(out, "\\n"),
            0x0b => puts(out, "\\v"),
            0x0c => puts(out, "\\f"),
            b'\r' => puts(out, "\\r"),
            0x20..=0x7e => out.write(&[ch]),
            _ => {
                puts(out, "\\");
                out.write(&[b'0' + (ch >> 6), b'0' + ((ch >> 3) & 7), b'0' + (ch & 7)]);
            }
        }
    }
    puts(out, "'");
}

fn is_blank(b: u8, nl_blank: bool) -> bool {
    b == b' ' || b == b'\t' || (nl_blank && b == b'\n')
}

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Key,
    F1,
    F2,
}

#[derive(Clone, Copy)]
struct Spec {
    kind: Kind,
    field: usize,
}

impl Spec {
    fn none() -> Spec {
        Spec { kind: Kind::Key, field: 0 }
    }
}

#[derive(Clone, Copy, PartialEq)]
enum OrderMode {
    Default,
    Always,
    Never,
}

struct Plan {
    join1: usize,
    join2: usize,
    j_set: bool,
    j_value: usize,
    e1: bool,
    e2: bool,
    emit1: bool,
    emit2: bool,
    suppress_joined: bool,
    ignore_case: bool,
    header: bool,
    order: OrderMode,
    term: u8,
    tab: Option<u8>,
    empty: Option<&'static [u8]>,
    /* The empty replacement is copied here because cmd argv is only borrowed
       during parsing; this avoids storing a dangling reference. */
    empty_buf: [u8; 256],
    empty_len: usize,
    empty_set: bool,
    specs: [Spec; MAX_SPECS],
    nspecs: usize,
    auto_fmt: bool,
    op1: usize,
    op2: usize,
    nops: usize,
    /* -1 while parsing; 0 when --help/--version asked for an early exit. */
    early_exit: i32,
}

impl Plan {
    fn new() -> Plan {
        Plan {
            join1: 1,
            join2: 1,
            j_set: false,
            j_value: 0,
            e1: false,
            e2: false,
            emit1: false,
            emit2: false,
            suppress_joined: false,
            ignore_case: false,
            header: false,
            order: OrderMode::Default,
            term: b'\n',
            tab: None,
            empty: None,
            empty_buf: [0u8; 256],
            empty_len: 0,
            empty_set: false,
            specs: [Spec::none(); MAX_SPECS],
            nspecs: 0,
            auto_fmt: false,
            op1: 0,
            op2: 0,
            nops: 0,
            early_exit: -1,
        }
    }
}

fn bad_short(out: &mut dyn Sink, c: u8) {
    puts(out, "join: invalid option -- '");
    out.write(&[c]);
    puts(out, "'\n");
    try_help(out);
}

fn short_needs_arg(out: &mut dyn Sink, c: u8) {
    puts(out, "join: option requires an argument -- '");
    out.write(&[c]);
    puts(out, "'\n");
    try_help(out);
}

fn long_no_arg(out: &mut dyn Sink, name: &[u8]) {
    puts(out, "join: option '--");
    putb(out, name);
    puts(out, "' doesn't allow an argument\n");
    try_help(out);
}

fn invalid_field_num(out: &mut dyn Sink, arg: &[u8]) {
    puts(out, "join: invalid field number: ");
    put_quoted(out, arg);
    puts(out, "\n");
}

fn parse_field_num(arg: &[u8]) -> Option<usize> {
    let mut i = 0usize;
    while i < arg.len() && matches!(arg[i], b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r') {
        i += 1;
    }
    if i < arg.len() && arg[i] == b'+' {
        i += 1;
    }
    if i >= arg.len() {
        return None;
    }
    let mut v: usize = 0;
    let mut overflow = false;
    while i < arg.len() {
        let b = arg[i];
        if !b.is_ascii_digit() {
            return None;
        }
        if !overflow {
            match v.checked_mul(10).and_then(|x| x.checked_add((b - b'0') as usize)) {
                Some(x) => v = x,
                None => {
                    overflow = true;
                    v = usize::MAX;
                }
            }
        }
        i += 1;
    }
    if v == 0 {
        None
    } else {
        Some(v)
    }
}

fn parse_file_num(arg: &[u8]) -> Option<usize> {
    match parse_field_num(arg) {
        Some(1) => Some(0),
        Some(2) => Some(1),
        _ => None,
    }
}

fn add_spec(p: &mut Plan, s: Spec, out: &mut dyn Sink) -> bool {
    if p.nspecs >= MAX_SPECS {
        puts(out, "join: too many output fields (limit 64)\n");
        return false;
    }
    p.specs[p.nspecs] = s;
    p.nspecs += 1;
    true
}

fn parse_spec_token(tok: &[u8], p: &mut Plan, out: &mut dyn Sink) -> bool {
    if tok == b"0" {
        return add_spec(p, Spec { kind: Kind::Key, field: 0 }, out);
    }
    let mut dot: Option<usize> = None;
    let mut i = 0usize;
    while i < tok.len() {
        if tok[i] == b'.' {
            dot = Some(i);
            break;
        }
        i += 1;
    }
    match dot {
        None => {
            if !tok.is_empty() && (tok[0] == b'1' || tok[0] == b'2') {
                puts(out, "join: invalid field specifier: ");
                put_quoted(out, tok);
                puts(out, "\n");
            } else {
                puts(out, "join: invalid file number in field spec: ");
                put_quoted(out, tok);
                puts(out, "\n");
            }
            false
        }
        Some(at) => {
            let file = &tok[..at];
            let fld = &tok[at + 1..];
            let kind = if file == b"1" {
                Kind::F1
            } else if file == b"2" {
                Kind::F2
            } else {
                puts(out, "join: invalid file number in field spec: ");
                put_quoted(out, tok);
                puts(out, "\n");
                return false;
            };
            let n = match parse_field_num(fld) {
                Some(n) => n,
                None => {
                    invalid_field_num(out, fld);
                    return false;
                }
            };
            add_spec(p, Spec { kind, field: n }, out)
        }
    }
}

fn parse_format_arg(arg: &[u8], p: &mut Plan, out: &mut dyn Sink) -> bool {
    if arg == b"auto" {
        /* GNU accepts mixing -o auto with explicit field lists: any explicit
         * specs take precedence, and auto only applies when none were given. */
        p.auto_fmt = true;
        return true;
    }
    let mut i = 0usize;
    loop {
        let start = i;
        while i < arg.len() && arg[i] != b',' && !is_blank(arg[i], false) {
            i += 1;
        }
        let tok = &arg[start..i];
        if !parse_spec_token(tok, p, out) {
            return false;
        }
        if i >= arg.len() {
            break;
        }
        i += 1; /* consume one comma/blank delimiter */
        if i >= arg.len() {
            /* a trailing delimiter starts an empty field spec */
            if !parse_spec_token(b"", p, out) {
                return false;
            }
            break;
        }
    }
    true
}

fn parse_opt_arg<'a>(cmd: &'a Cmd, i: &mut usize, rest: &'a [u8], c: u8, out: &mut dyn Sink) -> Option<&'a [u8]> {
    if !rest.is_empty() {
        return Some(rest);
    }
    if *i >= cmd.argc {
        short_needs_arg(out, c);
        return None;
    }
    let v = cmd.argv[*i];
    *i += 1;
    Some(v)
}

fn parse_opts<'a>(cmd: &'a Cmd, out: &mut dyn Sink) -> Option<Plan> {
    let mut p = Plan::new();
    let mut i = 1usize;
    let mut literal = false;
    let mut ops = [0usize; 3];
    while i < cmd.argc {
        let a = cmd.argv[i];
        i += 1;
        if literal || a.len() == 0 || a[0] != b'-' || a == b"-" {
            if p.nops < 3 {
                ops[p.nops] = i - 1;
            }
            p.nops += 1;
            continue;
        }
        if a == b"--" {
            literal = true;
            continue;
        }
        if a.len() > 2 && a[1] == b'-' {
            let raw = &a[2..];
            let mut eq: Option<usize> = None;
            let mut k = 0usize;
            while k < raw.len() {
                if raw[k] == b'=' {
                    eq = Some(k);
                    break;
                }
                k += 1;
            }
            let name = match eq {
                Some(at) => &raw[..at],
                None => raw,
            };
            let mut found: Option<usize> = None;
            let mut ambiguous = false;
            let mut q = 0usize;
            while q < JOIN_LONG_OPTS.len() {
                let m = JOIN_LONG_OPTS[q];
                if name.len() <= m.len() && &m[..name.len()] == name {
                    if found.is_some() {
                        ambiguous = true;
                    } else {
                        found = Some(q);
                    }
                }
                q += 1;
            }
            if ambiguous {
                puts(out, "join: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut r = 0usize;
                while r < JOIN_LONG_OPTS.len() {
                    let m = JOIN_LONG_OPTS[r];
                    if name.len() <= m.len() && &m[..name.len()] == name {
                        puts(out, " '--");
                        putb(out, m);
                        puts(out, "'");
                    }
                    r += 1;
                }
                puts(out, "\n");
                try_help(out);
                return None;
            }
            let which = match found {
                Some(w) => w,
                None => {
                    puts(out, "join: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    try_help(out);
                    return None;
                }
            };
            if eq.is_some() {
                long_no_arg(out, JOIN_LONG_OPTS[which]);
                return None;
            }
            if which == 5 {
                out.write(JOIN_HELP_USAGE);
                p.early_exit = 0;
                return Some(p);
            }
            if which == 6 {
                puts(out, "join (Novus OS nsh) 1.0\n");
                p.early_exit = 0;
                return Some(p);
            }
            if which == 0 {
                p.ignore_case = true;
            } else if which == 1 {
                p.order = OrderMode::Always;
            } else if which == 2 {
                p.order = OrderMode::Never;
            } else if which == 3 {
                p.term = 0;
            } else {
                p.header = true;
            }
            continue;
        }
        let mut j = 1usize;
        while j < a.len() {
            let c = a[j];
            j += 1;
            match c {
                b'i' => p.ignore_case = true,
                b'z' => p.term = 0,
                b'a' | b'v' | b'e' | b'j' | b'o' | b't' | b'1' | b'2' => {
                    let rest = &a[j..];
                    j = a.len();
                    let val = match parse_opt_arg(cmd, &mut i, rest, c, out) {
                        Some(v) => v,
                        None => return None,
                    };
                    match c {
                        b'a' | b'v' => {
                            let f = match parse_file_num(val) {
                                Some(f) => f,
                                None => {
                                    invalid_field_num(out, val);
                                    return None;
                                }
                            };
                            if f == 0 {
                                p.emit1 = true;
                            } else {
                                p.emit2 = true;
                            }
                            if c == b'v' {
                                p.suppress_joined = true;
                            }
                        }
                        b'e' => {
                            if val.len() > p.empty_buf.len() {
                                puts(out, "join: empty replacement too long (limit 256)\n");
                                return None;
                            }
                            p.empty_buf[..val.len()].copy_from_slice(val);
                            p.empty_len = val.len();
                            p.empty_set = true;
                        }
                        b'j' | b'1' | b'2' => {
                            let n = match parse_field_num(val) {
                                Some(n) => n,
                                None => {
                                    invalid_field_num(out, val);
                                    return None;
                                }
                            };
                            if c == b'j' {
                                if p.e1 && p.join1 != n {
                                    puts(out, "join: incompatible join fields ");
                                    write_usize(out, p.join1);
                                    puts(out, ", ");
                                    write_usize(out, n);
                                    puts(out, "\n");
                                    return None;
                                }
                                if p.e2 && p.join2 != n {
                                    puts(out, "join: incompatible join fields ");
                                    write_usize(out, p.join2);
                                    puts(out, ", ");
                                    write_usize(out, n);
                                    puts(out, "\n");
                                    return None;
                                }
                                if p.j_set && p.j_value != n {
                                    puts(out, "join: incompatible join fields ");
                                    write_usize(out, p.j_value);
                                    puts(out, ", ");
                                    write_usize(out, n);
                                    puts(out, "\n");
                                    return None;
                                }
                                p.join1 = n;
                                p.join2 = n;
                                p.j_set = true;
                                p.j_value = n;
                            } else if c == b'1' {
                                let prev = if p.j_set {
                                    Some(p.j_value)
                                } else if p.e1 {
                                    Some(p.join1)
                                } else {
                                    None
                                };
                                if let Some(old) = prev {
                                    if old != n {
                                        puts(out, "join: incompatible join fields ");
                                        write_usize(out, old);
                                        puts(out, ", ");
                                        write_usize(out, n);
                                        puts(out, "\n");
                                        return None;
                                    }
                                }
                                p.join1 = n;
                                p.e1 = true;
                            } else {
                                let prev = if p.j_set {
                                    Some(p.j_value)
                                } else if p.e2 {
                                    Some(p.join2)
                                } else {
                                    None
                                };
                                if let Some(old) = prev {
                                    if old != n {
                                        puts(out, "join: incompatible join fields ");
                                        write_usize(out, old);
                                        puts(out, ", ");
                                        write_usize(out, n);
                                        puts(out, "\n");
                                        return None;
                                    }
                                }
                                p.join2 = n;
                                p.e2 = true;
                            }
                        }
                        b'o' => {
                            if !parse_format_arg(val, &mut p, out) {
                                return None;
                            }
                        }
                        b't' => {
                            let newtab;
                            if val.is_empty() {
                                /* GNU: '' splits on (and outputs) newlines,
                                 * i.e. the whole record is one field. */
                                newtab = b'\n';
                            } else if val.len() == 1 {
                                newtab = val[0];
                            } else if val == b"\\0" {
                                /* GNU: -t '\0' selects NUL as separator. */
                                newtab = 0;
                            } else {
                                puts(out, "join: multi-character tab ");
                                put_quoted(out, val);
                                puts(out, "\n");
                                return None;
                            }
                            if let Some(old) = p.tab {
                                if old != newtab {
                                    puts(out, "join: incompatible tabs\n");
                                    return None;
                                }
                            }
                            p.tab = Some(newtab);
                        }
                        _ => {}
                    }
                }
                _ => {
                    bad_short(out, c);
                    return None;
                }
            }
        }
    }
    if p.nops == 0 {
        puts(out, "join: missing operand\n");
        try_help(out);
        return None;
    }
    if p.nops == 1 {
        puts(out, "join: missing operand after ");
        put_quoted(out, cmd.argv[ops[0]]);
        puts(out, "\n");
        try_help(out);
        return None;
    }
    if p.nops > 2 {
        puts(out, "join: extra operand ");
        super::cut::put_filename_always(out, cmd.argv[ops[2]]);
        puts(out, "\n");
        try_help(out);
        return None;
    }
    p.op1 = ops[0];
    p.op2 = ops[1];
    if p.empty_set {
        let buf = p.empty_buf;
        let len = p.empty_len;
        /* Store the replacement in a static slice-safe location by using a
           second copy in static storage; the Plan itself is local, so keep the
           replacement bytes inline via a dedicated static. */
        unsafe {
            let dst = EMPTY_BUF.0.get() as *mut u8;
            core::ptr::copy_nonoverlapping(buf.as_ptr(), dst, len);
        }
        p.empty = Some(unsafe { core::slice::from_raw_parts(EMPTY_BUF.0.get() as *const u8, len) });
    }
    Some(p)
}

struct EmptyBuf(UnsafeCell<[u8; 256]>);
unsafe impl Sync for EmptyBuf {}
static EMPTY_BUF: EmptyBuf = EmptyBuf(UnsafeCell::new([0u8; 256]));

fn write_usize(out: &mut dyn Sink, mut v: usize) {
    let mut buf = [0u8; 24];
    let mut at = buf.len();
    if v == 0 {
        at -= 1;
        buf[at] = b'0';
    } else {
        while v > 0 {
            at -= 1;
            buf[at] = b'0' + (v % 10) as u8;
            v /= 10;
        }
    }
    out.write(&buf[at..]);
}

/* ---- field splitting --------------------------------------------------- */

fn each_field(line: &[u8], tab: Option<u8>, nl_blank: bool, mut f: impl FnMut(usize, &[u8])) {
    /* Mirrors GNU join's xfields(): an empty line has zero fields, a line
       consisting only of blanks has zero fields in the default mode, and
       trailing blanks do not create a phantom empty field. */
    if line.is_empty() {
        return;
    }
    match tab {
        Some(s) => {
            if s == b'\n' {
                /* GNU skips the splitting loop when TAB is newline. */
                f(1, line);
                return;
            }
            let mut start = 0usize;
            let mut idx = 1usize;
            let mut k = 0usize;
            while k < line.len() {
                if line[k] == s {
                    f(idx, &line[start..k]);
                    idx += 1;
                    start = k + 1;
                }
                k += 1;
            }
            f(idx, &line[start..]);
        }
        None => {
            let mut p = 0usize;
            while p < line.len() && is_blank(line[p], nl_blank) {
                p += 1;
            }
            /* A line of only blanks (or an empty line) has no fields; GNU
               xfields() returns early when nothing precedes the terminator. */
            if p >= line.len() {
                return;
            }
            let mut idx = 1usize;
            loop {
                let start = p;
                while p < line.len() && !is_blank(line[p], nl_blank) {
                    p += 1;
                }
                f(idx, &line[start..p]);
                if p >= line.len() {
                    break;
                }
                while p < line.len() && is_blank(line[p], nl_blank) {
                    p += 1;
                }
                if p >= line.len() {
                    /* Trailing blanks yield one final empty field. */
                    idx += 1;
                    f(idx, b"");
                    break;
                }
                idx += 1;
            }
        }
    }
}

fn field_at(line: &[u8], tab: Option<u8>, nl_blank: bool, n: usize) -> &[u8] {
    if n == 0 {
        return b"";
    }
    let mut found: &[u8] = b"";
    let mut got = false;
    each_field(line, tab, nl_blank, |idx, v| {
        if idx == n && !got {
            /* Cannot return v out of closure; copy pointer through raw slice
               via the static lifetime of line. */
            found = unsafe { core::slice::from_raw_parts(v.as_ptr(), v.len()) };
            got = true;
        }
    });
    if got {
        found
    } else {
        b""
    }
}

fn field_count(line: &[u8], tab: Option<u8>, nl_blank: bool) -> usize {
    let mut n = 0usize;
    each_field(line, tab, nl_blank, |idx, _| {
        n = idx;
    });
    n
}

/* ---- loading ----------------------------------------------------------- */

fn file_diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "join: ");
    super::cut::put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn abs_join_path(shell: &Shell, name: &[u8], out: &mut [u8]) -> usize {
    if name.is_empty() {
        return 0;
    }
    /* GNU join gets argv after shell tilde expansion, so a quoted leading
       "~" is a literal relative path component. */
    if name[0] == b'~' {
        if name.len() + 2 > out.len() || name.len() + 2 > PATH_MAX {
            return 0;
        }
        let mut tmp = [0u8; PATH_MAX];
        tmp[0] = b'.';
        tmp[1] = b'/';
        tmp[2..2 + name.len()].copy_from_slice(name);
        return shell.abs_path(&tmp[..2 + name.len()], out);
    }
    shell.abs_path(name, out)
}

fn open_parent_error(ap: &str) -> &'static str {
    let b = ap.as_bytes();
    let mut slash = b.len();
    while slash > 0 && b[slash - 1] != b'/' {
        slash -= 1;
    }
    let par = if slash <= 1 { "/" } else { &ap[..slash - 1] };
    match fs::stat(par) {
        Some(st) if st.mode == fs::MODE_DIR => "No such file or directory",
        Some(_) => "Not a directory",
        None => "No such file or directory",
    }
}

fn load_file(
    shell: &mut Shell,
    cmd: &Cmd,
    op: usize,
    stdin: &mut Stdin,
    which: usize,
    term: u8,
    out: &mut dyn Sink,
) -> Result<usize, ()> {
    let name = cmd.argv[op];
    if name.is_empty() {
        file_diag(out, name, "No such file or directory");
        return Err(());
    }
    let mut fd: Option<u64> = None;
    let from_stdin = name == b"-";
    if !from_stdin {
        let mut abs = [0u8; PATH_MAX];
        let an = abs_join_path(shell, name, &mut abs);
        if an == 0 {
            file_diag(out, name, "File name too long");
            return Err(());
        }
        let ap = to_str(&abs[..an]);
        match fs::stat(ap) {
            None => {
                file_diag(out, name, open_parent_error(ap));
                return Err(());
            }
            Some(v) if v.mode == fs::MODE_DIR => {
                puts(out, "join: read error: Is a directory\n");
                return Err(());
            }
            Some(_) => {}
        }
        match fs::open(ap, false) {
            Some(d) => fd = Some(d),
            None => {
                file_diag(out, name, "Permission denied");
                return Err(());
            }
        }
    }

    let mut dlen = 0usize;
    let mut nlines = 0usize;
    let mut line_start = 0usize;
    let mut line_len = 0usize;
    let mut has_data = false;
    let mut overflow = false;
    let mut line_no = 1u32;
    let mut buf = [0u8; 1024];

    loop {
        let n = if from_stdin {
            stdin.read(&mut buf)
        } else {
            let r = fs::read(fd.unwrap(), &mut buf);
            if r < 0 {
                if let Some(d) = fd {
                    fs::close(d);
                }
                puts(out, "join: read error: Input/output error\n");
                return Err(());
            }
            r as usize
        };
        if n == 0 {
            break;
        }
        has_data = true;
        let mut k = 0usize;
        while k < n {
            let b = buf[k];
            k += 1;
            if b == term {
                if nlines >= MAX_LINES || dlen + line_len > DATA_MAX {
                    overflow = true;
                } else {
                    set_line(
                        which,
                        nlines,
                        LineRec {
                            off: line_start as u32,
                            len: line_len as u32,
                            no: line_no,
                        },
                    );
                    nlines += 1;
                }
                dlen += line_len;
                line_start = dlen;
                line_len = 0;
                line_no = line_no.saturating_add(1);
            } else if !overflow {
                if dlen >= DATA_MAX {
                    overflow = true;
                } else {
                    unsafe {
                        *store_data(which).add(dlen) = b;
                    }
                    dlen += 1;
                    line_len += 1;
                }
            }
        }
    }
    if let Some(d) = fd {
        fs::close(d);
    }
    /* A final line without a terminator is still a line. */
    if line_len > 0 || (has_data && line_start < dlen) {
        if nlines >= MAX_LINES || dlen + line_len > DATA_MAX {
            overflow = true;
        } else {
            set_line(
                which,
                nlines,
                LineRec {
                    off: line_start as u32,
                    len: line_len as u32,
                    no: line_no,
                },
            );
            nlines += 1;
        }
    }
    if overflow {
        puts(out, "join: input too large (limit 98304 bytes or 2048 lines per file)\n");
        return Err(());
    }
    Ok(nlines)
}

/* ---- output ------------------------------------------------------------ */

fn cmp_keys(a: &[u8], b: &[u8], ignore_case: bool) -> i32 {
    let n = a.len().min(b.len());
    let mut k = 0usize;
    while k < n {
        let mut x = a[k];
        let mut y = b[k];
        if ignore_case {
            if x >= b'A' && x <= b'Z' {
                x += 32;
            }
            if y >= b'A' && y <= b'Z' {
                y += 32;
            }
        }
        if x != y {
            return if x < y { -1 } else { 1 };
        }
        k += 1;
    }
    if a.len() == b.len() {
        0
    } else if a.len() < b.len() {
        -1
    } else {
        1
    }
}

fn resolve_empty<'a>(val: &'a [u8], p: &'a Plan) -> &'a [u8] {
    if val.is_empty() {
        if let Some(e) = p.empty {
            return e;
        }
    }
    val
}

fn emit_one(out: &mut dyn Sink, p: &Plan, first: &mut bool, val: &[u8]) {
    let sep = if let Some(t) = p.tab { t } else { b' ' };
    if !*first {
        out.write(&[sep]);
    }
    *first = false;
    let v = resolve_empty(val, p);
    if !v.is_empty() {
        out.write(v);
    }
}

fn end_line(out: &mut dyn Sink, p: &Plan) {
    out.write(&[p.term]);
}

fn emit_default_paired(out: &mut dyn Sink, p: &Plan, l1: &[u8], l2: &[u8]) {
    let mut first = true;
    let k = field_at(l1, p.tab, p.term == 0, p.join1);
    emit_one(out, p, &mut first, k);
    each_field(l1, p.tab, p.term == 0, |idx, v| {
        if idx != p.join1 {
            emit_one(out, p, &mut first, v);
        }
    });
    each_field(l2, p.tab, p.term == 0, |idx, v| {
        if idx != p.join2 {
            emit_one(out, p, &mut first, v);
        }
    });
    end_line(out, p);
}

fn emit_default_unpaired(out: &mut dyn Sink, p: &Plan, line: &[u8], which: usize) {
    let mut first = true;
    let jf = if which == 0 { p.join1 } else { p.join2 };
    let k = field_at(line, p.tab, p.term == 0, jf);
    emit_one(out, p, &mut first, k);
    each_field(line, p.tab, p.term == 0, |idx, v| {
        if idx != jf {
            emit_one(out, p, &mut first, v);
        }
    });
    end_line(out, p);
}

fn emit_explicit(
    out: &mut dyn Sink,
    p: &Plan,
    l1: Option<&[u8]>,
    l2: Option<&[u8]>,
) {
    let mut first = true;
    let mut si = 0usize;
    while si < p.nspecs {
        let sp = p.specs[si];
        let val = match sp.kind {
            Kind::Key => {
                if let Some(a) = l1 {
                    field_at(a, p.tab, p.term == 0, p.join1)
                } else if let Some(b) = l2 {
                    field_at(b, p.tab, p.term == 0, p.join2)
                } else {
                    b""
                }
            }
            Kind::F1 => {
                if let Some(a) = l1 {
                    field_at(a, p.tab, p.term == 0, sp.field)
                } else {
                    b""
                }
            }
            Kind::F2 => {
                if let Some(b) = l2 {
                    field_at(b, p.tab, p.term == 0, sp.field)
                } else {
                    b""
                }
            }
        };
        emit_one(out, p, &mut first, val);
        si += 1;
    }
    end_line(out, p);
}

fn emit_paired(out: &mut dyn Sink, p: &Plan, l1: &[u8], l2: &[u8], force: bool) {
    if !force && p.suppress_joined {
        return;
    }
    if p.auto_fmt || p.nspecs > 0 {
        emit_explicit(out, p, Some(l1), Some(l2));
    } else {
        emit_default_paired(out, p, l1, l2);
    }
}

fn emit_unpaired(out: &mut dyn Sink, p: &Plan, line: &[u8], which: usize) {
    if p.auto_fmt || p.nspecs > 0 {
        if which == 0 {
            emit_explicit(out, p, Some(line), None);
        } else {
            emit_explicit(out, p, None, Some(line));
        }
    } else {
        emit_default_unpaired(out, p, line, which);
    }
}

fn build_auto(p: &mut Plan, n1: usize, n2: usize, out: &mut dyn Sink) -> bool {
    let c1 = if n1 > 0 { field_count(line_slice(0, 0), p.tab, p.term == 0) } else { 0 };
    let c2 = if n2 > 0 { field_count(line_slice(1, 0), p.tab, p.term == 0) } else { 0 };
    let n1extra = if c1 >= p.join1 { c1 - 1 } else { c1 };
    let n2extra = if c2 >= p.join2 { c2 - 1 } else { c2 };
    if 1 + n1extra + n2extra > MAX_SPECS {
        puts(out, "join: too many fields in -o auto (limit 64)\n");
        return false;
    }
    p.nspecs = 0;
    p.specs[p.nspecs] = Spec { kind: Kind::Key, field: 0 };
    p.nspecs += 1;
    let mut f = 1usize;
    while f <= c1 {
        if f != p.join1 {
            p.specs[p.nspecs] = Spec { kind: Kind::F1, field: f };
            p.nspecs += 1;
        }
        f += 1;
    }
    f = 1;
    while f <= c2 {
        if f != p.join2 {
            p.specs[p.nspecs] = Spec { kind: Kind::F2, field: f };
            p.nspecs += 1;
        }
        f += 1;
    }
    p.auto_fmt = false;
    true
}

struct OrderState {
    issued: [bool; 2],
    prev: [Option<usize>; 2],
    seen_unpairable: bool,
    next: [usize; 2],
    n: [usize; 2],
}

fn report_disorder(
    out: &mut dyn Sink,
    cmd: &Cmd,
    p: &Plan,
    which: usize,
    idx: usize,
) {
    let label = cmd.argv[if which == 0 { p.op1 } else { p.op2 }];
    let rec = get_line(which, idx);
    puts(out, "join: ");
    putb(out, label);
    puts(out, ":");
    write_usize(out, rec.no as usize);
    puts(out, ": is not sorted: ");
    putb(out, line_slice(which, idx));
    puts(out, "\n");
}

/* Mirrors GNU get_line()'s check_order(): order is verified only when
 * --check-order is active, or in the default mode once an unpairable line
 * has been seen.  Warnings are issued at most once per file and appear at
 * the line that reveals the disorder.  Returns Err(1) only for the fatal
 * --check-order case, which exits immediately like GNU's error(). */
fn read_next(
    out: &mut dyn Sink,
    cmd: &Cmd,
    p: &Plan,
    st: &mut OrderState,
    which: usize,
) -> Result<Option<usize>, i32> {
    let idx = st.next[which];
    if idx >= st.n[which] {
        return Ok(None);
    }
    st.next[which] = idx + 1;
    if let Some(prev) = st.prev[which] {
        let active = match p.order {
            OrderMode::Always => true,
            OrderMode::Never => false,
            OrderMode::Default => st.seen_unpairable,
        };
        if active && !st.issued[which] {
            let jf = if which == 0 { p.join1 } else { p.join2 };
            let a = field_at(line_slice(which, prev), p.tab, p.term == 0, jf);
            let b = field_at(line_slice(which, idx), p.tab, p.term == 0, jf);
            if cmp_keys(a, b, p.ignore_case) > 0 {
                report_disorder(out, cmd, p, which, idx);
                st.issued[which] = true;
                if matches!(p.order, OrderMode::Always) {
                    return Err(1);
                }
            }
        }
    }
    st.prev[which] = Some(idx);
    Ok(Some(idx))
}

pub(super) fn cmd_join(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut plan = match parse_opts(cmd, out) {
        Some(p) => p,
        None => return 1,
    };
    if plan.early_exit >= 0 {
        return plan.early_exit;
    }
    if cmd.argv[plan.op1] == b"-" && cmd.argv[plan.op2] == b"-" {
        puts(out, "join: both files cannot be standard input\n");
        return 1;
    }
    let n1 = match load_file(shell, cmd, plan.op1, stdin, 0, plan.term, out) {
        Ok(n) => n,
        Err(()) => return 1,
    };
    let n2 = match load_file(shell, cmd, plan.op2, stdin, 1, plan.term, out) {
        Ok(n) => n,
        Err(()) => return 1,
    };
    if plan.auto_fmt {
        if plan.nspecs == 0 {
            if !build_auto(&mut plan, n1, n2, out) {
                return 1;
            }
        } else {
            /* Explicit -o fields override -o auto, matching GNU. */
            plan.auto_fmt = false;
        }
    }

    let mut st = OrderState {
        issued: [false; 2],
        prev: [None; 2],
        seen_unpairable: false,
        next: [0; 2],
        n: [n1, n2],
    };

    /* Read the first line of each file (no order check: no predecessor). */
    let mut cur: [Option<usize>; 2] = [None, None];
    match read_next(out, cmd, &plan, &mut st, 0) {
        Ok(v) => cur[0] = v,
        Err(rc) => return rc,
    }
    match read_next(out, cmd, &plan, &mut st, 1) {
        Ok(v) => cur[1] = v,
        Err(rc) => return rc,
    }

    if plan.header && (cur[0].is_some() || cur[1].is_some()) {
        match (cur[0], cur[1]) {
            (Some(a), Some(b)) => {
                emit_paired(out, &plan, line_slice(0, a), line_slice(1, b), true);
            }
            (Some(a), None) => emit_unpaired(out, &plan, line_slice(0, a), 0),
            (None, Some(b)) => emit_unpaired(out, &plan, line_slice(1, b), 1),
            (None, None) => {}
        }
        /* GNU resets prevline[] after the header and advances each input
           that had a header line; the first data line has no predecessor. */
        st.prev = [None, None];
        if cur[0].is_some() {
            match read_next(out, cmd, &plan, &mut st, 0) {
                Ok(v) => cur[0] = v,
                Err(rc) => return rc,
            }
        }
        if cur[1].is_some() {
            match read_next(out, cmd, &plan, &mut st, 1) {
                Ok(v) => cur[1] = v,
                Err(rc) => return rc,
            }
        }
    }

    while let (Some(i), Some(j)) = (cur[0], cur[1]) {
        let l1 = line_slice(0, i);
        let l2 = line_slice(1, j);
        let k1 = field_at(l1, plan.tab, plan.term == 0, plan.join1);
        let k2 = field_at(l2, plan.tab, plan.term == 0, plan.join2);
        let c = cmp_keys(k1, k2, plan.ignore_case);
        if c < 0 {
            if plan.emit1 {
                emit_unpaired(out, &plan, l1, 0);
            }
            match read_next(out, cmd, &plan, &mut st, 0) {
                Ok(v) => cur[0] = v,
                Err(rc) => return rc,
            }
            st.seen_unpairable = true;
            continue;
        }
        if c > 0 {
            if plan.emit2 {
                emit_unpaired(out, &plan, l2, 1);
            }
            match read_next(out, cmd, &plan, &mut st, 1) {
                Ok(v) => cur[1] = v,
                Err(rc) => return rc,
            }
            st.seen_unpairable = true;
            continue;
        }

        /* Equal key group: keep reading each file while keys still match
           the common key; the first mismatching line becomes that file's
           next front line, exactly like GNU's swap/seq.count=1 dance. */
        let g1_first = i;
        let mut g1_end = i + 1;
        let mut mismatch1: Option<usize> = None;
        loop {
            match read_next(out, cmd, &plan, &mut st, 0) {
                Ok(Some(idx)) => {
                    let k = field_at(
                        line_slice(0, idx),
                        plan.tab,
                        plan.term == 0,
                        plan.join1,
                    );
                    if cmp_keys(k, k1, plan.ignore_case) == 0 {
                        g1_end = idx + 1;
                    } else {
                        mismatch1 = Some(idx);
                        break;
                    }
                }
                Ok(None) => break,
                Err(rc) => return rc,
            }
        }
        let g2_first = j;
        let mut g2_end = j + 1;
        let mut mismatch2: Option<usize> = None;
        loop {
            match read_next(out, cmd, &plan, &mut st, 1) {
                Ok(Some(idx)) => {
                    let k = field_at(
                        line_slice(1, idx),
                        plan.tab,
                        plan.term == 0,
                        plan.join2,
                    );
                    if cmp_keys(k, k1, plan.ignore_case) == 0 {
                        g2_end = idx + 1;
                    } else {
                        mismatch2 = Some(idx);
                        break;
                    }
                }
                Ok(None) => break,
                Err(rc) => return rc,
            }
        }
        let mut a = g1_first;
        while a < g1_end {
            let mut b = g2_first;
            while b < g2_end {
                emit_paired(
                    out,
                    &plan,
                    line_slice(0, a),
                    line_slice(1, b),
                    false,
                );
                b += 1;
            }
            a += 1;
        }
        cur[0] = mismatch1;
        cur[1] = mismatch2;
    }

    /* Tail: GNU reads remaining lines to verify order when still checking;
       reading the tail of one file sets seen_unpairable only if the other
       file still had a pending line, otherwise there is nothing to join. */
    let checktail = !matches!(plan.order, OrderMode::Never)
        && !(st.issued[0] && st.issued[1]);
    if (plan.emit1 || checktail) && cur[0].is_some() {
        if plan.emit1 {
            let a = cur[0].unwrap();
            emit_unpaired(out, &plan, line_slice(0, a), 0);
        }
        if cur[1].is_some() {
            st.seen_unpairable = true;
        }
        loop {
            match read_next(out, cmd, &plan, &mut st, 0) {
                Ok(Some(idx)) => {
                    if plan.emit1 {
                        emit_unpaired(out, &plan, line_slice(0, idx), 0);
                    }
                    if st.issued[0] && !plan.emit1 {
                        break;
                    }
                }
                Ok(None) => break,
                Err(rc) => return rc,
            }
        }
    }
    if (plan.emit2 || checktail) && cur[1].is_some() {
        if plan.emit2 {
            let b = cur[1].unwrap();
            emit_unpaired(out, &plan, line_slice(1, b), 1);
        }
        if cur[0].is_some() {
            st.seen_unpairable = true;
        }
        loop {
            match read_next(out, cmd, &plan, &mut st, 1) {
                Ok(Some(idx)) => {
                    if plan.emit2 {
                        emit_unpaired(out, &plan, line_slice(1, idx), 1);
                    }
                    if st.issued[1] && !plan.emit2 {
                        break;
                    }
                }
                Ok(None) => break,
                Err(rc) => return rc,
            }
        }
    }

    if st.issued[0] || st.issued[1] {
        puts(out, "join: input is not in sorted order\n");
        return 1;
    }
    0
}
