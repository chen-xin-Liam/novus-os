//! `uniq`: filter adjacent matching lines.
//!
//! nsh had no `uniq` builtin, so the standard `sort | uniq -c` pipeline
//! failed with "uniq: command not found". Implementation is allocator-free:
//! memory pipeline input is sliced directly, while descriptor input is scanned
//! to line bounds and rewound through `lseek`, so arbitrarily long lines are
//! not truncated by a fixed line buffer. Comparison keys can skip leading
//! fields (`-f`), characters (`-s`) and limit the checked width (`-w`), with
//! optional ASCII case folding (`-i`) and NUL-terminated lines (`-z`).

use super::{to_str, Cmd, FileSink, Sink, Stdin, Shell, PATH_MAX};
use crate::fs;

const UNIQ_TRY: &[u8] = b"Try 'uniq --help' for more information.\n";
const LONG_OPTS: [&[u8]; 12] = [
    b"count", b"repeated", b"all-repeated", b"group", b"ignore-case",
    b"unique", b"skip-fields", b"skip-chars", b"check-chars",
    b"zero-terminated", b"help", b"version",
];

#[derive(Clone, Copy)]
struct UniqOpts {
    count: bool,
    repeated: bool,
    unique: bool,
    ignore_case: bool,
    skip_fields: u64,
    skip_chars: u64,
    max_chars: Option<u64>,
    term: u8,
    /* 0 = off, 1 = -D/none, 2 = --all-repeated=prepend, 3 = ...=separate */
    dup_all: u8,
    /* 0 = off, 1 = separate, 2 = prepend, 3 = append, 4 = both */
    group: u8,
}

impl UniqOpts {
    fn new() -> UniqOpts {
        UniqOpts {
            count: false,
            repeated: false,
            unique: false,
            ignore_case: false,
            skip_fields: 0,
            skip_chars: 0,
            max_chars: None,
            term: b'\n',
            dup_all: 0,
            group: 0,
        }
    }
}

#[derive(Clone, Copy)]
struct LineRef {
    start: u64,
    len: u64,
    key_off: u64,
    key_len: u64,
}

enum Input<'a> {
    Mem(&'a [u8]),
    Fd(u64),
}

impl<'a> Input<'a> {
    /// Read up to `buf.len()` bytes at absolute offset `off`.
    /// Returns a negative kernel errno on descriptor read failure.
    fn read_at(&self, off: u64, buf: &mut [u8]) -> i64 {
        match self {
            Input::Mem(data) => {
                if off >= data.len() as u64 {
                    return 0;
                }
                let at = off as usize;
                let n = buf.len().min(data.len() - at);
                buf[..n].copy_from_slice(&data[at..at + n]);
                n as i64
            }
            Input::Fd(fd) => {
                if fs::lseek(*fd, off as i64, fs::SEEK_SET) < 0 {
                    return -1;
                }
                fs::read(*fd, buf)
            }
        }
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn is_blank(b: u8) -> bool {
    b == b' ' || b == b'\t'
}

fn fold(b: u8, ignore_case: bool) -> u8 {
    if ignore_case && b.is_ascii_uppercase() {
        b + 32
    } else {
        b
    }
}

fn parse_u64(s: &[u8]) -> Option<u64> {
    let mut i = 0usize;
    while i < s.len() && (s[i] == b' ' || s[i] == b'\t' || s[i] == b'\n'
        || s[i] == b'\r' || s[i] == b'\x0b' || s[i] == b'\x0c')
    {
        i += 1;
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    if i >= s.len() {
        return None;
    }
    let mut v: u64 = 0;
    while i < s.len() {
        let b = s[i];
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.saturating_mul(10).saturating_add((b - b'0') as u64);
        i += 1;
    }
    Some(v)
}

const NUM_FIELDS: u8 = 0;
const NUM_SKIP_CHARS: u8 = 1;
const NUM_CHECK_CHARS: u8 = 2;

fn bad_num(out: &mut dyn Sink, val: &[u8], kind: u8) {
    puts(out, "uniq: ");
    putb(out, val);
    match kind {
        NUM_FIELDS => puts(out, ": invalid number of fields to skip\n"),
        NUM_SKIP_CHARS => puts(out, ": invalid number of bytes to skip\n"),
        _ => puts(out, ": invalid number of bytes to compare\n"),
    }
}

const UNIQ_HELP: &str = r#"Usage: uniq [OPTION]... [INPUT [OUTPUT]]
Filter adjacent matching lines from INPUT (or standard input),
writing to OUTPUT (or standard output).

With no options, matching lines are merged to the first occurrence.

Mandatory arguments to long options are mandatory for short options too.
  -c, --count           prefix lines by the number of occurrences
  -d, --repeated        only print duplicate lines, one for each group
  -D                    print all duplicate lines
      --all-repeated[=METHOD]  like -D, but allow separating groups
                                 with an empty line;
                                 METHOD={none(default),prepend,separate}
  -f, --skip-fields=N   avoid comparing the first N fields
      --group[=METHOD]  show all items, separating groups with an empty line;
                          METHOD={separate(default),prepend,append,both}
  -i, --ignore-case     ignore differences in case when comparing
  -s, --skip-chars=N    avoid comparing the first N characters
  -u, --unique          only print unique lines
  -z, --zero-terminated     line delimiter is NUL, not newline
  -w, --check-chars=N   compare no more than N characters in lines
      --help     display this help and exit
      --version  output version information and exit

A field is a run of blanks (usually spaces and/or TABs), then non-blank
characters.  Fields are skipped before chars.

Note: 'uniq' does not detect repeated lines unless they are adjacent.
You may want to sort the input first, or use 'sort -u' without 'uniq'.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/uniq>
or available locally via: info '(coreutils) uniq invocation'
"#;

fn put_help(out: &mut dyn Sink) {
    puts(out, UNIQ_HELP);
}

fn quote_shell(out: &mut dyn Sink, name: &[u8], always: bool) {
    if name.is_empty() {
        puts(out, "''");
        return;
    }
    let safe = name.iter().all(|&c| {
        c.is_ascii_alphanumeric()
            || matches!(c, b'-' | b'_' | b'.' | b'/' | b'+' | b':' | b'=' | b'@' | b'%' | b',' | b'^')
    });
    if !always && safe {
        putb(out, name);
        return;
    }
    let has_sq = name.contains(&b'\'');
    let has_dq = name.contains(&b'"');
    let has_ctrl = name.iter().any(|&c| c < 0x20 || c == 0x7f);
    if has_sq && !has_dq && !has_ctrl && !name.contains(&b'\\') && !name.contains(&b'$')
        && !name.contains(&b'`')
    {
        puts(out, "\"");
        putb(out, name);
        puts(out, "\"");
        return;
    }
    let mut in_single = false;
    for &c in name {
        if c == b'\'' {
            if in_single {
                puts(out, "'");
                in_single = false;
            }
            puts(out, "\\'");
        } else if c < 0x20 || c == 0x7f {
            if in_single {
                puts(out, "'");
                in_single = false;
            }
            puts(out, "$'");
            match c {
                b'\t' => puts(out, "\\t"),
                b'\n' => puts(out, "\\n"),
                b'\r' => puts(out, "\\r"),
                0x07 => puts(out, "\\a"),
                0x08 => puts(out, "\\b"),
                0x0b => puts(out, "\\v"),
                0x0c => puts(out, "\\f"),
                _ => {
                    let hex = [b'\\', b'x', b'0' + ((c >> 4) & 15), b'0' + (c & 15)];
                    out.write(&hex);
                }
            }
            puts(out, "'");
        } else {
            if !in_single {
                puts(out, "'");
                in_single = true;
            }
            out.write(&[c]);
        }
    }
    if in_single {
        puts(out, "'");
    }
}

fn path_open_fail(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "uniq: ");
    quote_shell(out, name, false);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn scan_line(input: &Input<'_>, start: u64, term: u8) -> Result<(u64, bool), ()> {
    let mut buf = [0u8; fs::IO_MAX];
    let mut off: u64 = 0;
    loop {
        let r = input.read_at(start.saturating_add(off), &mut buf);
        if r < 0 {
            return Err(());
        }
        if r == 0 {
            return Ok((off, false));
        }
        let n = r as usize;
        for k in 0..n {
            if buf[k] == term {
                return Ok((off + k as u64, true));
            }
        }
        off += n as u64;
    }
}

/// Compute the comparison key offset/length inside one line.
///
/// `-f N` skips N fields following GNU uniq: leading blanks are skipped before
/// each field, then non-blank bytes are skipped; the blank terminating the Nth
/// field stays in the key (so `a b` and `a  b` remain distinct after `-f1`).
fn key_range(
    input: &Input<'_>,
    start: u64,
    len: u64,
    o: &UniqOpts,
) -> Result<(u64, u64), ()> {
    let mut off: u64 = 0;
    let mut fields_done: u64 = 0;
    let mut in_field = false;
    let mut buf = [0u8; 256];
    'outer: while off < len && fields_done < o.skip_fields {
        let want = (len - off).min(buf.len() as u64) as usize;
        let r = input.read_at(start.saturating_add(off), &mut buf[..want]);
        if r < 0 {
            return Err(());
        }
        if r == 0 {
            break;
        }
        for &b in buf[..r as usize].iter() {
            if in_field {
                if is_blank(b) {
                    fields_done += 1;
                    in_field = false;
                    if fields_done >= o.skip_fields {
                        /* Leave the delimiter blank in the key. */
                        break 'outer;
                    }
                    /* Consumed as leading blank before the next field. */
                    off += 1;
                } else {
                    off += 1;
                }
            } else if is_blank(b) {
                off += 1;
            } else {
                in_field = true;
                off += 1;
            }
        }
    }
    off = off.saturating_add(o.skip_chars).min(len);
    let mut key_len = len - off;
    if let Some(w) = o.max_chars {
        if w < key_len {
            key_len = w;
        }
    }
    Ok((start.saturating_add(off), key_len))
}

fn same_line(
    input: &Input<'_>,
    a: &LineRef,
    b: &LineRef,
    o: &UniqOpts,
) -> Result<bool, ()> {
    let mut ia: u64 = 0;
    let mut ib: u64 = 0;
    let mut ba = [0u8; 512];
    let mut bb = [0u8; 512];
    while ia < a.key_len && ib < b.key_len {
        let wa = (a.key_len - ia).min(ba.len() as u64) as usize;
        let wb = (b.key_len - ib).min(bb.len() as u64) as usize;
        let ra = input.read_at(a.key_off.saturating_add(ia), &mut ba[..wa]);
        if ra < 0 {
            return Err(());
        }
        let rb = input.read_at(b.key_off.saturating_add(ib), &mut bb[..wb]);
        if rb < 0 {
            return Err(());
        }
        if ra == 0 || rb == 0 {
            break;
        }
        let n = (ra as usize).min(rb as usize);
        for k in 0..n {
            if fold(ba[k], o.ignore_case) != fold(bb[k], o.ignore_case) {
                return Ok(false);
            }
        }
        ia += n as u64;
        ib += n as u64;
    }
    Ok(ia == a.key_len && ib == b.key_len)
}

fn emit_raw(input: &Input<'_>, line: &LineRef, o: &UniqOpts, out: &mut dyn Sink) -> bool {
    let mut buf = [0u8; fs::IO_MAX];
    let mut off: u64 = 0;
    while off < line.len {
        let want = (line.len - off).min(buf.len() as u64) as usize;
        let r = input.read_at(line.start.saturating_add(off), &mut buf[..want]);
        if r <= 0 {
            return false;
        }
        out.write(&buf[..r as usize]);
        off += r as u64;
    }
    out.write(&[o.term]);
    true
}

fn write_count(out: &mut dyn Sink, n: u64) {
    let mut digits = [0u8; 24];
    let mut at = digits.len();
    let mut v = n;
    if v == 0 {
        at -= 1;
        digits[at] = b'0';
    } else {
        while v > 0 {
            at -= 1;
            digits[at] = b'0' + (v % 10) as u8;
            v /= 10;
        }
    }
    let nd = digits.len() - at;
    let mut pad = 7usize.saturating_sub(nd);
    while pad > 0 {
        out.write(b" ");
        pad -= 1;
    }
    out.write(&digits[at..]);
    out.write(b" ");
}

fn group_selected(o: &UniqOpts, count: u64) -> bool {
    match (o.repeated, o.unique) {
        (true, true) => false,
        (true, false) => count > 1,
        (false, true) => count == 1,
        (false, false) => true,
    }
}

fn emit_group(
    input: &Input<'_>,
    line: &LineRef,
    count: u64,
    o: &UniqOpts,
    out: &mut dyn Sink,
) -> i32 {
    if !group_selected(o, count) {
        return 0;
    }
    if o.count {
        write_count(out, count);
    }
    if emit_raw(input, line, o, out) {
        0
    } else {
        puts(out, "uniq: read error\n");
        1
    }
}

fn emit_group_all(
    input: &Input<'_>,
    group_start: u64,
    count: u64,
    o: &UniqOpts,
    out: &mut dyn Sink,
    emitted_any: &mut bool,
) -> i32 {
    /* GNU uniq -D prints every line of duplicate groups.  With -u alone the
       final line of each group is suppressed (count-1 copies), matching GNU;
       -d has no effect on -D output. */
    if count <= 1 {
        return 0;
    }
    let show = if o.unique { count - 1 } else { count };
    if show == 0 {
        return 0;
    }
    if o.dup_all == 2 {
        out.write(&[o.term]);
    } else if o.dup_all == 3 {
        if *emitted_any {
            out.write(&[o.term]);
        } else {
            *emitted_any = true;
        }
    }
    let mut pos = group_start;
    let mut k = 0u64;
    while k < show {
        let (len, has_term) = match scan_line(input, pos, o.term) {
            Ok(v) => v,
            Err(()) => {
                puts(out, "uniq: read error\n");
                return 1;
            }
        };
        let line = LineRef {
            start: pos,
            len,
            key_off: pos,
            key_len: len,
        };
        if !emit_raw(input, &line, o, out) {
            puts(out, "uniq: read error\n");
            return 1;
        }
        pos = pos.saturating_add(len).saturating_add(if has_term { 1 } else { 0 });
        if !has_term {
            break;
        }
        k += 1;
    }
    0
}

/// `--group[=METHOD]`: print every input line, inserting a blank record
/// (`o.term`) around groups of adjacent equivalent lines.  `separate` only
/// separates groups, `prepend`/`append` also add a record before the first /
/// after the last group, and `both` does all three without doubling the
/// separator between adjacent groups.
fn run_uniq_group(input: &Input<'_>, o: &UniqOpts, out: &mut dyn Sink) -> i32 {
    let mut prev: Option<LineRef> = None;
    let mut seen_any = false;
    let mut next_start: u64 = 0;
    loop {
        let (len, has_term) = match scan_line(input, next_start, o.term) {
            Ok(v) => v,
            Err(()) => {
                puts(out, "uniq: read error\n");
                return 1;
            }
        };
        if len == 0 && !has_term {
            break;
        }
        let (key_off, key_len) = match key_range(input, next_start, len, o) {
            Ok(v) => v,
            Err(()) => {
                puts(out, "uniq: read error\n");
                return 1;
            }
        };
        let cur = LineRef {
            start: next_start,
            len,
            key_off,
            key_len,
        };
        if !seen_any {
            if o.group == 2 || o.group == 4 {
                out.write(&[o.term]);
            }
            seen_any = true;
        } else if let Some(p) = prev {
            let same = match same_line(input, &p, &cur, o) {
                Ok(v) => v,
                Err(()) => {
                    puts(out, "uniq: read error\n");
                    return 1;
                }
            };
            if !same {
                out.write(&[o.term]);
            }
        }
        if !emit_raw(input, &cur, o, out) {
            puts(out, "uniq: read error\n");
            return 1;
        }
        prev = Some(cur);
        if has_term {
            next_start = next_start.saturating_add(len).saturating_add(1);
        } else {
            break;
        }
    }
    if seen_any && (o.group == 3 || o.group == 4) {
        out.write(&[o.term]);
    }
    0
}

fn run_uniq(input: &Input<'_>, o: &UniqOpts, out: &mut dyn Sink) -> i32 {
    if o.group != 0 {
        return run_uniq_group(input, o, out);
    }
    let mut prev: Option<LineRef> = None;
    let mut prev_count: u64 = 0;
    let mut group_start: u64 = 0;
    let mut emitted_any = false;
    let mut next_start: u64 = 0;
    loop {
        let (len, has_term) = match scan_line(input, next_start, o.term) {
            Ok(v) => v,
            Err(()) => {
                puts(out, "uniq: read error\n");
                return 1;
            }
        };
        if len == 0 && !has_term {
            break;
        }
        let (key_off, key_len) = match key_range(input, next_start, len, o) {
            Ok(v) => v,
            Err(()) => {
                puts(out, "uniq: read error\n");
                return 1;
            }
        };
        let cur = LineRef {
            start: next_start,
            len,
            key_off,
            key_len,
        };
        match prev {
            None => {
                prev = Some(cur);
                prev_count = 1;
                group_start = next_start;
            }
            Some(p) => {
                let same = match same_line(input, &p, &cur, o) {
                    Ok(v) => v,
                    Err(()) => {
                        puts(out, "uniq: read error\n");
                        return 1;
                    }
                };
                if same {
                    prev_count += 1;
                } else {
                    let erc = if o.dup_all != 0 {
                        emit_group_all(input, group_start, prev_count, o, out, &mut emitted_any)
                    } else {
                        emit_group(input, &p, prev_count, o, out)
                    };
                    if erc != 0 {
                        return 1;
                    }
                    prev = Some(cur);
                    prev_count = 1;
                    group_start = next_start;
                }
            }
        }
        if has_term {
            next_start = next_start.saturating_add(len).saturating_add(1);
        } else {
            break;
        }
    }
    if let Some(p) = prev {
        let erc = if o.dup_all != 0 {
            emit_group_all(input, group_start, prev_count, o, out, &mut emitted_any)
        } else {
            emit_group(input, &p, prev_count, o, out)
        };
        if erc != 0 {
            return 1;
        }
    }
    0
}

pub(super) fn cmd_uniq(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut o = UniqOpts::new();
    let mut operands: [&[u8]; 3] = [b""; 3];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut only_operands = false;
    /* GNU uniq: -f marks the skip-fields value as "new"; a later obsolete
     * -N digit resets it before accumulating, while consecutive digits keep
     * accumulating. */
    let mut sfo_new = false;
    while i < cmd.argc && i < 64 {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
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
            let mut canon: Option<&'static [u8]> = None;
            let mut hits: [&'static [u8]; 12] = [b""; 12];
            let mut nhits = 0usize;
            for cand in LONG_OPTS.iter() {
                if cand.starts_with(name) {
                    hits[nhits] = cand;
                    nhits += 1;
                    canon = Some(cand);
                }
            }
            if nhits > 1 {
                puts(out, "uniq: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut k = 0usize;
                while k < nhits {
                    puts(out, " '--");
                    putb(out, hits[k]);
                    puts(out, "'");
                    k += 1;
                }
                puts(out, "\n");
                out.write(UNIQ_TRY);
                return 1;
            }
            let canon = match if nhits == 1 { canon } else { None } {
                Some(c) => c,
                None => {
                    puts(out, "uniq: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(UNIQ_TRY);
                    return 1;
                }
            };
            if canon == b"help" {
                if eq.is_some() {
                    puts(out, "uniq: option '--help' doesn't allow an argument\n");
                    out.write(UNIQ_TRY);
                    return 1;
                }
                put_help(out);
                return 0;
            }
            if canon == b"version" {
                if eq.is_some() {
                    puts(out, "uniq: option '--version' doesn't allow an argument\n");
                    out.write(UNIQ_TRY);
                    return 1;
                }
                puts(out, "uniq (Novus OS nsh) 1.0\n");
                return 0;
            }
            if canon == b"all-repeated" || canon == b"group" {
                let is_all = canon == b"all-repeated";
                if let Some(v) = eq {
                    let names: &[&[u8]] = if is_all {
                        &[b"none", b"prepend", b"separate"]
                    } else {
                        &[b"prepend", b"append", b"separate", b"both"]
                    };
                    let mut hit: i32 = -1;
                    let mut nmatches = 0;
                    for (idx, cand) in names.iter().enumerate() {
                        if cand.starts_with(v) {
                            hit = idx as i32;
                            nmatches += 1;
                        }
                    }
                    if nmatches == 1 {
                        if is_all {
                            o.dup_all = (hit + 1) as u8;
                        } else {
                            o.group = match hit {
                                0 => 2,
                                1 => 3,
                                2 => 1,
                                _ => 4,
                            };
                        }
                        i += 1;
                        continue;
                    }
                    puts(out, "uniq: ");
                    if nmatches > 1 {
                        puts(out, "ambiguous argument '");
                    } else {
                        puts(out, "invalid argument '");
                    }
                    putb(out, v);
                    puts(out, "' for '--");
                    putb(out, canon);
                    puts(out, "'\nValid arguments are:\n");
                    if is_all {
                        puts(out, "  - 'none'\n  - 'prepend'\n  - 'separate'\n");
                    } else {
                        puts(out, "  - 'prepend'\n  - 'append'\n  - 'separate'\n  - 'both'\n");
                    }
                    out.write(UNIQ_TRY);
                    return 1;
                }
                if is_all {
                    o.dup_all = 1;
                } else {
                    o.group = 1;
                }
                i += 1;
                continue;
            }
            let noarg = canon == b"count"
                || canon == b"repeated"
                || canon == b"unique"
                || canon == b"ignore-case"
                || canon == b"zero-terminated";
            let arg = canon == b"skip-fields"
                || canon == b"skip-chars"
                || canon == b"check-chars";
            if noarg {
                if eq.is_some() {
                    puts(out, "uniq: option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(UNIQ_TRY);
                    return 1;
                }
                if canon == b"count" {
                    o.count = true;
                } else if canon == b"repeated" {
                    o.repeated = true;
                } else if canon == b"unique" {
                    o.unique = true;
                } else if canon == b"ignore-case" {
                    o.ignore_case = true;
                } else {
                    o.term = 0;
                }
            } else if arg {
                let val: &[u8];
                if let Some(v) = eq {
                    val = v;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    puts(out, "uniq: option '--");
                    putb(out, canon);
                    puts(out, "' requires an argument\n");
                    out.write(UNIQ_TRY);
                    return 1;
                }
                let kind = if canon == b"skip-fields" {
                    NUM_FIELDS
                } else if canon == b"skip-chars" {
                    NUM_SKIP_CHARS
                } else {
                    NUM_CHECK_CHARS
                };
                let num = match parse_u64(val) {
                    Some(v) => v,
                    None => {
                        bad_num(out, val, kind);
                        return 1;
                    }
                };
                if kind == NUM_FIELDS {
                    o.skip_fields = num;
                    sfo_new = true;
                } else if kind == NUM_SKIP_CHARS {
                    o.skip_chars = num;
                } else {
                    o.max_chars = Some(num);
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                let ch = a[j];
                match ch {
                    b'c' => { o.count = true; j += 1; }
                    b'd' => { o.repeated = true; j += 1; }
                    b'D' => { o.dup_all = 1; j += 1; }
                    b'u' => { o.unique = true; j += 1; }
                    b'i' => { o.ignore_case = true; j += 1; }
                    b'z' => { o.term = 0; j += 1; }
                    b'0'..=b'9' => {
                        if sfo_new {
                            o.skip_fields = 0;
                        }
                        o.skip_fields = o
                            .skip_fields
                            .saturating_mul(10)
                            .saturating_add((ch - b'0') as u64);
                        sfo_new = false;
                        j += 1;
                    }
                    b'f' | b's' | b'w' => {
                        let val: &[u8];
                        if j + 1 < a.len() {
                            val = &a[j + 1..];
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            val = cmd.argv[i];
                        } else {
                            puts(out, "uniq: option requires an argument -- '");
                            out.write(&[ch]);
                            puts(out, "'\n");
                            out.write(UNIQ_TRY);
                            return 1;
                        }
                        let kind = if ch == b'f' {
                            NUM_FIELDS
                        } else if ch == b's' {
                            NUM_SKIP_CHARS
                        } else {
                            NUM_CHECK_CHARS
                        };
                        let num = match parse_u64(val) {
                            Some(v) => v,
                            None => {
                                bad_num(out, val, kind);
                                return 1;
                            }
                        };
                        if kind == NUM_FIELDS {
                            o.skip_fields = num;
                            sfo_new = true;
                        } else if kind == NUM_SKIP_CHARS {
                            o.skip_chars = num;
                        } else {
                            o.max_chars = Some(num);
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "uniq: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(UNIQ_TRY);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        /* GNU uniq's obsolete `+N` operand skips N bytes (same as -s N)
         * and is never treated as a file name. */
        if !only_operands && a.len() > 1 && a[0] == b'+' {
            let mut ok = true;
            let mut val: u64 = 0;
            for k in 1..a.len() {
                if a[k] < b'0' || a[k] > b'9' {
                    ok = false;
                    break;
                }
                match val.checked_mul(10).and_then(|v| v.checked_add((a[k] - b'0') as u64)) {
                    Some(v) => val = v,
                    None => {
                        ok = false;
                        break;
                    }
                }
            }
            if ok {
                o.skip_chars = val;
                i += 1;
                continue;
            }
        }
        if nops >= 2 {
            puts(out, "uniq: extra operand '");
            putb(out, a);
            puts(out, "'\n");
            out.write(UNIQ_TRY);
            return 1;
        }
        operands[nops] = a;
        nops += 1;
        i += 1;
    }
    if o.group != 0 && (o.count || o.repeated || o.unique || o.dup_all != 0) {
        puts(out, "uniq: --group is mutually exclusive with -c/-d/-D/-u\nTry 'uniq --help' for more information.\n");
        return 1;
    }
    if o.dup_all != 0 && o.count {
        puts(out, "uniq: printing all duplicated lines and repeat counts is meaningless\nTry 'uniq --help' for more information.\n");
        return 1;
    }

    /* Open input first: a missing input must not truncate the output file. */
    let mut in_mem: [u8; super::SPILL_RAM] = [0u8; super::SPILL_RAM];
    let mut in_fd: Option<u64> = None;
    let mut in_stdin = false;
    let input_operand: Option<&[u8]> = if nops >= 1 { Some(operands[0]) } else { None };
    let use_stdin = match input_operand {
        None => true,
        Some(p) => p == b"-",
    };
    if use_stdin {
        in_stdin = true;
    } else {
        let path = input_operand.unwrap();
        if path.is_empty() {
            path_open_fail(out, path, "No such file or directory");
            return 1;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(path, &mut abs);
        if n == 0 {
            path_open_fail(out, path, "No such file or directory");
            return 1;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                puts(out, "uniq: error reading ");
                quote_shell(out, path, true);
                puts(out, "\n");
                return 1;
            }
            None => {
                path_open_fail(out, path, "No such file or directory");
                return 1;
            }
            Some(_) => {}
        }
        match fs::open(ap, false) {
            Some(f) => in_fd = Some(f),
            None => {
                path_open_fail(out, path, "Permission denied");
                return 1;
            }
        }
    }

    let status;
    if nops >= 2 && operands[1] != b"-" {
        let path = operands[1];
        let mut out_err: Option<&str> = None;
        let mut out_fd: Option<u64> = None;
        if path.is_empty() {
            out_err = Some("No such file or directory");
        } else {
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(path, &mut abs);
            if n == 0 {
                out_err = Some("No such file or directory");
            } else {
                let ap = to_str(&abs[..n]);
                match fs::stat(ap) {
                    Some(st) if st.mode == fs::MODE_DIR => out_err = Some("Is a directory"),
                    Some(_) => match fs::open_flags(ap, fs::CREATE | fs::TRUNC) {
                        Some(f) => out_fd = Some(f),
                        None => out_err = Some("Permission denied"),
                    },
                    None => match fs::open_flags(ap, fs::CREATE | fs::TRUNC) {
                        Some(f) => out_fd = Some(f),
                        None => {
                            let b = ap.as_bytes();
                            let mut slash = b.len();
                            while slash > 0 && b[slash - 1] != b'/' {
                                slash -= 1;
                            }
                            let par = if slash <= 1 { "/" } else { &ap[..slash - 1] };
                            out_err = Some(match fs::stat(par) {
                                Some(st) if st.mode == fs::MODE_DIR => "Permission denied",
                                Some(_) => "Not a directory",
                                None => "No such file or directory",
                            });
                        }
                    },
                }
            }
        }
        if let Some(msg) = out_err {
            path_open_fail(out, path, msg);
            status = 1;
        } else {
            let f = out_fd.unwrap();
            let mut fsink = FileSink::new(f);
            let mut st = run_input(&mut in_mem, &mut in_fd, in_stdin, stdin, &o, &mut fsink);
            if !fsink.ok() {
                puts(out, "uniq: write error\n");
                st = 1;
            }
            fs::close(f);
            status = st;
        }
    } else {
        status = run_input(&mut in_mem, &mut in_fd, in_stdin, stdin, &o, out);
    }
    if let Some(f) = in_fd {
        fs::close(f);
    }
    status
}

fn run_input(
    in_mem: &mut [u8; super::SPILL_RAM],
    in_fd: &mut Option<u64>,
    in_stdin: bool,
    stdin: &mut Stdin,
    o: &UniqOpts,
    out: &mut dyn Sink,
) -> i32 {
    if in_stdin {
        if let Some(fd) = stdin.fd() {
            let input = Input::Fd(fd);
            return run_uniq(&input, o, out);
        }
        let mut n = 0usize;
        while n < in_mem.len() {
            let r = stdin.read(&mut in_mem[n..]);
            if r == 0 {
                break;
            }
            n += r;
        }
        let input = Input::Mem(&in_mem[..n]);
        return run_uniq(&input, o, out);
    }
    match *in_fd {
        Some(fd) => {
            let input = Input::Fd(fd);
            run_uniq(&input, o, out)
        }
        None => 1,
    }
}