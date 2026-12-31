//! `tr`: translate, delete or squeeze bytes from standard input.
//!
//! `tr` was missing from nsh while `cut` and `uniq` were present, so common
//! pipelines such as `echo hello | tr a-z A-Z` failed with "tr: command not
//! found".  The implementation works one byte per domain (POSIX C locale),
//! does not allocate, and streams input in chunks so arbitrarily large pipes
//! and files are handled without a fixed-size line or file buffer.

use super::{Cmd, Sink, Stdin};

const TR_TRY: &[u8] = b"Try 'tr --help' for more information.\n";
const TR_HELP_USAGE: &[u8] = r#"Usage: tr [OPTION]... SET1 [SET2]
Translate, squeeze, and/or delete characters from standard input,
writing to standard output.

  -c, -C, --complement    use the complement of SET1
  -d, --delete            delete characters in SET1, do not translate
  -s, --squeeze-repeats   replace each sequence of a repeated character
                            that is listed in the last specified SET,
                            with a single occurrence of that character
  -t, --truncate-set1     first truncate SET1 to length of SET2
      --help     display this help and exit
      --version  output version information and exit

SETs are specified as strings of characters.  Most represent themselves.
Interpreted sequences are:

  \NNN            character with octal value NNN (1 to 3 octal digits)
  \\              backslash
  \a              audible BEL
  \b              backspace
  \f              form feed
  \n              new line
  \r              return
  \t              horizontal tab
  \v              vertical tab
  CHAR1-CHAR2     all characters from CHAR1 to CHAR2 in ascending order
  [CHAR*]         in SET2, copies of CHAR until length of SET1
  [CHAR*REPEAT]   REPEAT copies of CHAR, REPEAT octal if starting with 0
  [:alnum:]       all letters and digits
  [:alpha:]       all letters
  [:blank:]       all horizontal whitespace
  [:cntrl:]       all control characters
  [:digit:]       all digits
  [:graph:]       all printable characters, not including space
  [:lower:]       all lower case letters
  [:print:]       all printable characters, including space
  [:punct:]       all punctuation characters
  [:space:]       all horizontal or vertical whitespace
  [:upper:]       all upper case letters
  [:xdigit:]      all hexadecimal digits
  [=CHAR=]        all characters which are equivalent to CHAR

Translation occurs if -d is not given and both SET1 and SET2 appear.
-t may be used only when translating.  SET2 is extended to length of
SET1 by repeating its last character as necessary.  Excess characters
of SET2 are ignored.  Only [:lower:] and [:upper:] are guaranteed to
expand in ascending order; used in SET2 while translating, they may
only be used in pairs to specify case conversion.  -s uses the last
specified SET, and occurs after translation or deletion.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/tr>
or available locally via: info '(coreutils) tr invocation'
"#.as_bytes();
const TR_LONG_OPTS: [&[u8]; 6] = [
    b"complement", b"delete", b"squeeze-repeats", b"truncate-set1",
    b"help", b"version",
];

fn resolve_long(name: &[u8]) -> Option<usize> {
    let mut found: Option<usize> = None;
    let mut k = 0usize;
    while k < TR_LONG_OPTS.len() {
        let m = TR_LONG_OPTS[k];
        if name.len() <= m.len() && &m[..name.len()] == name {
            if found.is_some() {
                return None;
            }
            found = Some(k);
        }
        k += 1;
    }
    found
}
const MAX_SET: usize = 1024;

const TAG_START: u8 = 1;
const TAG_UPPER: u8 = 2;
const TAG_LOWER: u8 = 4;

struct Set {
    data: [u8; MAX_SET],
    tags: [u8; MAX_SET],
    len: usize,
    has_equiv: bool,
    has_char_class: bool,
    has_restricted_class: bool,
    ends_with_class: bool,
    n_indefinite: usize,
}

impl Set {
    fn new() -> Set {
        Set {
            data: [0u8; MAX_SET],
            tags: [0u8; MAX_SET],
            len: 0,
            has_equiv: false,
            has_char_class: false,
            has_restricted_class: false,
            ends_with_class: false,
            n_indefinite: 0,
        }
    }

    fn push(&mut self, b: u8) -> bool {
        self.push_tag(b, 0)
    }

    fn push_tag(&mut self, b: u8, tag: u8) -> bool {
        if self.len >= MAX_SET {
            return false;
        }
        self.data[self.len] = b;
        self.tags[self.len] = tag;
        self.len += 1;
        true
    }

    fn contains(&self, b: u8) -> bool {
        let mut i = 0usize;
        while i < self.len {
            if self.data[i] == b {
                return true;
            }
            i += 1;
        }
        false
    }

    fn mark(&self, bits: &mut [bool; 256]) {
        let mut i = 0usize;
        while i < self.len {
            bits[self.data[i] as usize] = true;
            i += 1;
        }
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

/// GNU quotearg shell-escape form used in tr operand diagnostics:
/// `'...'` with `\` and `'` backslash-escaped and non-printable bytes named
/// (`\t`, `\n`, ...) or octal (`\ooo`).
fn put_quoted(out: &mut dyn Sink, b: &[u8]) {
    out.write(b"'");
    for &c in b {
        match c {
            b'\\' => out.write(b"\\\\"),
            b'\'' => out.write(b"\\'"),
            b'\n' => out.write(b"\\n"),
            b'\t' => out.write(b"\\t"),
            b'\r' => out.write(b"\\r"),
            0x07 => out.write(b"\\a"),
            0x08 => out.write(b"\\b"),
            0x0b => out.write(b"\\v"),
            0x0c => out.write(b"\\f"),
            0x20..=0x7e => out.write(&[c]),
            _ => {
                out.write(&[b'\\', b'0' + ((c >> 6) & 7), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
            }
        }
    }
    out.write(b"'");
}

fn class_bits(name: &[u8], bits: &mut [bool; 256]) -> bool {
    let mut b = 0usize;
    while b < 256 {
        let c = b as u8;
        let hit = if name == b"alpha" {
            c.is_ascii_alphabetic()
        } else if name == b"alnum" {
            c.is_ascii_alphanumeric()
        } else if name == b"digit" {
            c.is_ascii_digit()
        } else if name == b"lower" {
            c.is_ascii_lowercase()
        } else if name == b"upper" {
            c.is_ascii_uppercase()
        } else if name == b"space" {
            c == b' ' || (c >= 0x09 && c <= 0x0d)
        } else if name == b"blank" {
            c == b' ' || c == b'\t'
        } else if name == b"punct" {
            c.is_ascii_punctuation()
        } else if name == b"cntrl" {
            c < 0x20 || c == 0x7f
        } else if name == b"graph" {
            c >= 0x21 && c <= 0x7e
        } else if name == b"print" {
            c >= 0x20 && c <= 0x7e
        } else if name == b"xdigit" {
            c.is_ascii_hexdigit()
        } else {
            return false;
        };
        bits[b] = hit;
        b += 1;
    }
    true
}

const MAX_ESPEC: usize = 2048;

/// A decoded SET operand: bytes after backslash-escape expansion, plus one
/// "was escaped" flag per byte.  GNU tr marks escaped bytes so that escaped
/// `[`, `*`, `-`, `]` never act as construct syntax.
struct EStr {
    b: [u8; MAX_ESPEC],
    esc: [bool; MAX_ESPEC],
    len: usize,
}

impl EStr {
    fn new() -> EStr {
        EStr { b: [0u8; MAX_ESPEC], esc: [false; MAX_ESPEC], len: 0 }
    }

    fn push(&mut self, c: u8, escaped: bool) {
        if self.len < MAX_ESPEC {
            self.b[self.len] = c;
            self.esc[self.len] = escaped;
            self.len += 1;
        }
    }

    /// `es_match`: byte at `i` equals `c` and is not escaped.
    fn is(&self, i: usize, c: u8) -> bool {
        i < self.len && self.b[i] == c && !self.esc[i]
    }
}

fn put_printable_char(out: &mut dyn Sink, c: u8) {
    if c >= 0x20 && c < 0x7f {
        out.write(&[c]);
    } else {
        out.write(&[b'\\', b'0' + ((c >> 6) & 7), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
    }
}

/// GNU make_printable_str: printable bytes stay, \a\b\f\n\r\t\v and backslash
/// use two-character escapes, everything else becomes \ooo.
fn put_printable_str(out: &mut dyn Sink, s: &[u8]) {
    for &c in s {
        match c {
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
                out.write(&[b'\\', b'0' + ((c >> 6) & 7), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
            }
        }
    }
}

/// GNU unquote(): expand backslash escapes into `es`, warning (like tr does)
/// about a trailing unescaped backslash and about ambiguous octal escapes
/// such as `\400` that would overflow a byte.
fn unquote(spec: &[u8], es: &mut EStr, out: &mut dyn Sink) {
    let mut i = 0usize;
    while i < spec.len() {
        let c = spec[i];
        if c != b'\\' {
            es.push(c, false);
            i += 1;
            continue;
        }
        if i + 1 >= spec.len() {
            puts(out, "tr: warning: an unescaped backslash at end of string is not portable\n");
            es.push(b'\\', false);
            i += 1;
            continue;
        }
        let e = spec[i + 1];
        match e {
            b'\\' => {
                es.push(b'\\', true);
                i += 2;
            }
            b'a' => {
                es.push(0x07, true);
                i += 2;
            }
            b'b' => {
                es.push(0x08, true);
                i += 2;
            }
            b'f' => {
                es.push(0x0c, true);
                i += 2;
            }
            b'n' => {
                es.push(b'\n', true);
                i += 2;
            }
            b'r' => {
                es.push(b'\r', true);
                i += 2;
            }
            b't' => {
                es.push(b'\t', true);
                i += 2;
            }
            b'v' => {
                es.push(0x0b, true);
                i += 2;
            }
            b'0'..=b'7' => {
                let d1 = e;
                let v1 = (d1 - b'0') as u32;
                let mut j = i + 2;
                if j < spec.len() && spec[j] >= b'0' && spec[j] <= b'7' {
                    let d2 = spec[j];
                    let v2 = v1 * 8 + (d2 - b'0') as u32;
                    j += 1;
                    if j < spec.len() && spec[j] >= b'0' && spec[j] <= b'7' {
                        let d3 = spec[j];
                        let v3 = v2 * 8 + (d3 - b'0') as u32;
                        if v3 < 256 {
                            es.push(v3 as u8, true);
                            i = j + 1;
                        } else {
                            puts(out, "tr: warning: the ambiguous octal escape \\");
                            out.write(&[d1, d2, d3]);
                            puts(out, " is being\n\tinterpreted as the 2-byte sequence \\0");
                            out.write(&[d1, d2]);
                            puts(out, ", ");
                            out.write(&[d3]);
                            puts(out, "\n");
                            es.push(v2 as u8, true);
                            i = j;
                        }
                    } else {
                        es.push(v2 as u8, true);
                        i = j;
                    }
                } else {
                    es.push(v1 as u8, true);
                    i = j;
                }
            }
            other => {
                es.push(other, true);
                i += 2;
            }
        }
    }
}

/// GNU star_digits_closebracket(): does `*[0-9]*]` (all unescaped) start here?
fn star_digits_closebracket(es: &EStr, idx: usize) -> bool {
    if !es.is(idx, b'*') {
        return false;
    }
    let mut i = idx + 1;
    while i < es.len {
        if !(es.b[i] >= b'0' && es.b[i] <= b'9' && !es.esc[i]) {
            return es.is(i, b']');
        }
        i += 1;
    }
    false
}

enum RepRes {
    NotRepeat,
    Ok(u8, u128, usize),
    Err,
}

/// GNU find_bracketed_repeat(): recognize `[c*]`, `[c*n]` (n decimal or, if it
/// starts with 0, octal).  `start` indexes the character after `[`.
fn find_bracketed_repeat(es: &EStr, start: usize, errs: &mut dyn Sink) -> RepRes {
    if start + 1 >= es.len || !es.is(start + 1, b'*') {
        return RepRes::NotRepeat;
    }
    let mut i = start + 2;
    while i < es.len && !es.esc[i] {
        if es.b[i] == b']' {
            let ch = es.b[start];
            let digits = &es.b[start + 2..i];
            if digits.is_empty() {
                return RepRes::Ok(ch, 0, i);
            }
            let base: u128 = if digits[0] == b'0' { 8 } else { 10 };
            let mut val: u128 = 0;
            let mut ok = true;
            let mut d = 0usize;
            while d < digits.len() {
                if digits[d] < b'0' || digits[d] > b'9' {
                    ok = false;
                    break;
                }
                let dv = (digits[d] - b'0') as u128;
                if dv >= base {
                    ok = false;
                    break;
                }
                val = match val.checked_mul(base).and_then(|v| v.checked_add(dv)) {
                    Some(v) => v,
                    None => {
                        ok = false;
                        break;
                    }
                };
                d += 1;
            }
            if !ok || val > 0x7fff_ffff_ffff_ffffu128 {
                puts(errs, "tr: invalid repeat count '");
                put_printable_str(errs, digits);
                puts(errs, "' in [c*n] construct\n");
                return RepRes::Err;
            }
            return RepRes::Ok(ch, val, i);
        }
        i += 1;
    }
    RepRes::NotRepeat
}

/// Expand one decoded SET operand (GNU build_spec_list).  `repeat_need` is
/// the number of bytes SET2 should have when an unbounded `[c*]` construct is
/// used (ignored for SET1).
fn parse_set(
    es: &EStr,
    dst: &mut Set,
    is_set2: bool,
    repeat_need: usize,
    errs: &mut dyn Sink,
) -> i32 {
    let mut i = 0usize;
    let mut unbounded_pos: Option<usize> = None;
    let mut unbounded_ch: u8 = 0;
    while i + 2 < es.len {
        let mut did_multi = false;
        if es.is(i, b'[') {
            if es.is(i + 1, b':') || es.is(i + 1, b'=') {
                let delim = es.b[i + 1];
                let mut close: Option<usize> = None;
                let mut k = i + 2;
                while k + 1 < es.len {
                    if es.b[k] == delim && es.b[k + 1] == b']' && !es.esc[k] && !es.esc[k + 1] {
                        close = Some(k);
                        break;
                    }
                    k += 1;
                }
                if let Some(cl) = close {
                    let opnd = &es.b[i + 2..cl];
                    if opnd.is_empty() {
                        if delim == b':' {
                            puts(errs, "tr: missing character class name '[::]'\n");
                        } else {
                            puts(errs, "tr: missing equivalence class character '[==]'\n");
                        }
                        return 1;
                    }
                    if delim == b':' {
                        let mut bits = [false; 256];
                        if class_bits(opnd, &mut bits) {
                            dst.has_char_class = true;
                            let is_upper = opnd == b"upper";
                            let is_lower = opnd == b"lower";
                            if !is_upper && !is_lower {
                                dst.has_restricted_class = true;
                            }
                            let mut b = 0usize;
                            let mut first = true;
                            while b < 256 {
                                if bits[b] {
                                    let mut tag = 0u8;
                                    if is_upper || is_lower {
                                        tag = if is_upper { TAG_UPPER } else { TAG_LOWER };
                                        if first {
                                            tag |= TAG_START;
                                        }
                                        first = false;
                                    }
                                    if !dst.push_tag(b as u8, tag) {
                                        puts(errs, "tr: too many characters in set\n");
                                        return 1;
                                    }
                                }
                                b += 1;
                            }
                            dst.ends_with_class = true;
                            i = cl + 2;
                            continue;
                        }
                        if !star_digits_closebracket(es, i + 2) {
                            puts(errs, "tr: invalid character class '");
                            put_printable_str(errs, opnd);
                            puts(errs, "'\n");
                            return 1;
                        }
                    } else {
                        if opnd.len() == 1 {
                            dst.has_equiv = true;
                            if !dst.push(opnd[0]) {
                                puts(errs, "tr: too many characters in set\n");
                                return 1;
                            }
                            i = cl + 2;
                            continue;
                        }
                        if !star_digits_closebracket(es, i + 2) {
                            puts(errs, "tr: ");
                            put_printable_str(errs, opnd);
                            puts(errs, ": equivalence class operand must be a single character\n");
                            return 1;
                        }
                    }
                }
            }
            match find_bracketed_repeat(es, i + 1, errs) {
                RepRes::Ok(ch, count, end) => {
                    if count == 0 {
                        dst.n_indefinite += 1;
                        if unbounded_pos.is_none() {
                            unbounded_pos = Some(dst.len);
                            unbounded_ch = ch;
                        }
                    } else {
                        let mut k = 0u128;
                        while k < count && dst.len < MAX_SET {
                            if !dst.push(ch) {
                                break;
                            }
                            k += 1;
                        }
                    }
                    i = end + 1;
                    did_multi = true;
                }
                RepRes::Err => return 1,
                RepRes::NotRepeat => {}
            }
        }
        if did_multi {
            continue;
        }
        dst.ends_with_class = false;
        if es.is(i + 1, b'-') {
            let first = es.b[i];
            let last = es.b[i + 2];
            if last < first {
                puts(errs, "tr: range-endpoints of '");
                put_printable_char(errs, first);
                puts(errs, "-");
                put_printable_char(errs, last);
                puts(errs, "' are in reverse collating sequence order\n");
                return 1;
            }
            let mut c = first as u16;
            while c <= last as u16 {
                if !dst.push(c as u8) {
                    puts(errs, "tr: too many characters in set\n");
                    return 1;
                }
                c += 1;
            }
            i += 3;
        } else {
            if !dst.push(es.b[i]) {
                puts(errs, "tr: too many characters in set\n");
                return 1;
            }
            i += 1;
        }
    }
    while i < es.len {
        if !dst.push(es.b[i]) {
            puts(errs, "tr: too many characters in set\n");
            return 1;
        }
        i += 1;
    }
    if is_set2 && dst.n_indefinite == 1 {
        if let Some(pos) = unbounded_pos {
            let total_other = dst.len;
            let count = if repeat_need >= total_other {
                repeat_need - total_other
            } else {
                0
            };
            let room = MAX_SET.saturating_sub(total_other);
            let add = if count < room { count } else { room };
            if add > 0 {
                let mut k = dst.len;
                while k > pos {
                    k -= 1;
                    dst.data[k + add] = dst.data[k];
                    dst.tags[k + add] = dst.tags[k];
                }
                let mut j = 0usize;
                while j < add {
                    dst.data[pos + j] = unbounded_ch;
                    dst.tags[pos + j] = 0;
                    j += 1;
                }
                dst.len += add;
            }
        }
    }
    0
}

/* Mirrors GNU validate_case_classes(): when string2 contains any case
 * class, every [:upper:]/[:lower:] construct in string2 must start at the
 * same expanded position as an [:upper:]/[:lower:] construct in string1.
 * Normal bytes and the interior of a range construct therefore misalign. */
fn case_classes_aligned(s1: &Set, s2: &Set) -> bool {
    let mut p = 0usize;
    while p < s2.len {
        let t2 = s2.tags[p];
        if (t2 & TAG_START) != 0 && (t2 & (TAG_UPPER | TAG_LOWER)) != 0 {
            if p >= s1.len {
                return false;
            }
            let t1 = s1.tags[p];
            if (t1 & TAG_START) == 0 || (t1 & (TAG_UPPER | TAG_LOWER)) == 0 {
                return false;
            }
        }
        p += 1;
    }
    true
}

fn emit_bytes(out: &mut dyn Sink, buf: &mut [u8], len: &mut usize) {
    if *len > 0 {
        out.write(&buf[..*len]);
        *len = 0;
    }
}

pub(super) fn cmd_tr(
    _shell: &mut super::Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut complement = false;
    let mut delete = false;
    let mut squeeze = false;
    let mut truncate = false;
    let mut operands: [&[u8]; 4] = [b""; 4];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut only_operands = false;
    while i < cmd.argc && i < 64 {
        let a = cmd.argv[i];
        if only_operands {
            if nops >= 4 {
                puts(out, "tr: extra operand ");
                put_quoted(out, a);
                puts(out, "\n");
                out.write(TR_TRY);
                return 1;
            }
            operands[nops] = a;
            nops += 1;
            i += 1;
            continue;
        }
        if a == b"--" {
            i += 1;
            while i < cmd.argc {
                if nops >= 4 {
                    puts(out, "tr: extra operand ");
                    put_quoted(out, cmd.argv[i]);
                    puts(out, "\n");
                    out.write(TR_TRY);
                    return 1;
                }
                operands[nops] = cmd.argv[i];
                nops += 1;
                i += 1;
            }
            break;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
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
            let which = match resolve_long(name) {
                Some(w) => w,
                None => {
                    let mut matches = 0usize;
                    let mut q = 0usize;
                    while q < TR_LONG_OPTS.len() {
                        let m = TR_LONG_OPTS[q];
                        if name.len() <= m.len() && &m[..name.len()] == name {
                            matches += 1;
                        }
                        q += 1;
                    }
                    if matches > 1 {
                        puts(out, "tr: option '");
                        putb(out, a);
                        puts(out, "' is ambiguous; possibilities:");
                        let mut q = 0usize;
                        while q < TR_LONG_OPTS.len() {
                            let m = TR_LONG_OPTS[q];
                            if name.len() <= m.len() && &m[..name.len()] == name {
                                puts(out, " '--");
                                putb(out, m);
                                puts(out, "'");
                            }
                            q += 1;
                        }
                        out.write(b"\n");
                        out.write(TR_TRY);
                        return 1;
                    }
                    puts(out, "tr: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(TR_TRY);
                    return 1;
                }
            };
            if val.is_some() {
                puts(out, "tr: option '--");
                putb(out, TR_LONG_OPTS[which]);
                puts(out, "' doesn't allow an argument\n");
                out.write(TR_TRY);
                return 1;
            }
            if which == 4 {
                out.write(TR_HELP_USAGE);
                return 0;
            } else if which == 5 {
                puts(out, "tr (Novus OS nsh) 1.0\n");
                return 0;
            } else if which == 0 {
                complement = true;
            } else if which == 1 {
                delete = true;
            } else if which == 2 {
                squeeze = true;
            } else {
                truncate = true;
            }
            i += 1;
            continue;
        }
        if a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'A' => {}
                    b'c' | b'C' => complement = true,
                    b'd' => delete = true,
                    b's' => squeeze = true,
                    b't' => truncate = true,
                    ch => {
                        puts(out, "tr: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(TR_TRY);
                        return 1;
                    }
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        if nops >= 4 {
            puts(out, "tr: extra operand ");
            put_quoted(out, a);
            puts(out, "\n");
            out.write(TR_TRY);
            return 1;
        }
        operands[nops] = a;
        nops += 1;
        i += 1;
        /* GNU tr parses options with a leading '+' in its optstring, so the
         * first non-option operand ends option processing: later arguments
         * starting with '-' (and even '--') are operands too. */
        only_operands = true;
    }

    if nops == 0 {
        puts(out, "tr: missing operand\n");
        out.write(TR_TRY);
        return 1;
    }
    if nops > 2 {
        puts(out, "tr: extra operand ");
        put_quoted(out, if delete && !squeeze { operands[1] } else { operands[2] });
        puts(out, "\n");
        out.write(TR_TRY);
        return 1;
    }
    if delete && !squeeze && nops != 1 {
        puts(out, "tr: extra operand ");
        put_quoted(out, operands[1]);
        puts(out, "\nOnly one string may be given when deleting without squeezing repeats.\n");
        out.write(TR_TRY);
        return 1;
    }
    if delete && squeeze && nops != 2 {
        puts(out, "tr: missing operand after ");
        put_quoted(out, operands[0]);
        puts(out, "\nTwo strings must be given when both deleting and squeezing repeats.\n");
        out.write(TR_TRY);
        return 1;
    }
    if !delete && !squeeze && nops < 2 {
        puts(out, "tr: missing operand after ");
        put_quoted(out, operands[0]);
        puts(out, "\nTwo strings must be given when translating.\n");
        out.write(TR_TRY);
        return 1;
    }

    // Parse SET1.  `[c*]` is rejected inside SET1 before parsing, so the first
    // pass does not need a repeat target.
    let mut set1 = Set::new();
    let mut errs = ErrBuf { out, failed: false };
    let mut es1 = EStr::new();
    unquote(operands[0], &mut es1, &mut errs);
    let rc = parse_set(&es1, &mut set1, false, 0, &mut errs);
    if rc != 0 {
        return rc;
    }

    let mut squeeze_set = Set::new();
    let mut map = [0u8; 256];
    let mut del = [false; 256];
    let mut sq = [false; 256];
    let mut k = 0usize;
    while k < 256 {
        map[k] = k as u8;
        k += 1;
    }

    if delete && !squeeze {
        if set1.n_indefinite > 0 {
            puts(out, "tr: the [c*] repeat construct may not appear in string1\n");
            return 1;
        }
        set1.mark(&mut del);
        if complement {
            let mut b = 0usize;
            while b < 256 {
                del[b] = !del[b];
                b += 1;
            }
        }
    } else if delete && squeeze {
        // SET1 is deleted, SET2 is squeezed.  Complement applies to SET1.
        set1.mark(&mut del);
        if complement {
            let mut b = 0usize;
            while b < 256 {
                del[b] = !del[b];
                b += 1;
            }
        }
        let mut es2 = EStr::new();
        unquote(operands[1], &mut es2, &mut errs);
        let rc = parse_set(&es2, &mut squeeze_set, true, 0, &mut errs);
        if rc != 0 {
            return rc;
        }
        if set1.n_indefinite > 0 {
            puts(out, "tr: the [c*] repeat construct may not appear in string1\n");
            return 1;
        }
        if squeeze_set.n_indefinite > 0 {
            puts(out, "tr: the [c*] construct may appear in string2 only when translating\n");
            return 1;
        }
        squeeze_set.mark(&mut sq);
    } else if nops == 1 {
        // `tr -s SET1` (or `-cs SET1`): squeeze runs of SET1 bytes.
        if set1.n_indefinite > 0 {
            puts(out, "tr: the [c*] repeat construct may not appear in string1\n");
            return 1;
        }
        set1.mark(&mut sq);
        if complement {
            let mut b = 0usize;
            while b < 256 {
                sq[b] = !sq[b];
                b += 1;
            }
        }
    } else {
        // Translation with two SETs.  Build the complemented SET1 sequence in
        // ascending byte order so mapping to SET2 matches GNU byte semantics.
        let set1_has_class = set1.has_char_class;
        let set1_indef = set1.n_indefinite;
        /* GNU lets a complemented SET1 that begins with [:lower:]/[:upper:]
         * pass validate_case_classes (its class tracking runs on the
         * uncomplemented head); later checks still diagnose the command. */
        let comp_starts_case_class = complement
            && (set1.tags[0] & TAG_START) != 0
            && (set1.tags[0] & (TAG_UPPER | TAG_LOWER)) != 0;
        let mut seq1 = Set::new();
        if complement {
            let mut present = [false; 256];
            set1.mark(&mut present);
            let mut b = 0usize;
            while b < 256 {
                if !present[b] && !seq1.push(b as u8) {
                    puts(out, "tr: too many characters in set\n");
                    return 1;
                }
                b += 1;
            }
        } else {
            seq1 = set1;
        }
        let mut seq2 = Set::new();
        let mut es2 = EStr::new();
        unquote(operands[1], &mut es2, &mut errs);
        let rc = parse_set(&es2, &mut seq2, true, seq1.len, &mut errs);
        if rc != 0 {
            return rc;
        }
        if set1_indef > 0 {
            puts(out, "tr: the [c*] repeat construct may not appear in string1\n");
            return 1;
        }
        if seq2.n_indefinite > 1 {
            puts(out, "tr: only one [c*] repeat construct may appear in string2\n");
            return 1;
        }
        if seq2.has_equiv {
            puts(out, "tr: [=c=] expressions may not appear in string2 when translating\n");
            return 1;
        }
        if seq2.has_restricted_class {
            puts(out, "tr: when translating, the only character classes that may appear in\n");
            puts(out, "string2 are 'upper' and 'lower'\n");
            return 1;
        }
        if seq2.has_char_class && !comp_starts_case_class && !case_classes_aligned(&seq1, &seq2) {
            puts(out, "tr: misaligned [:upper:] and/or [:lower:] construct\n");
            return 1;
        }
        if seq1.len > seq2.len && !truncate {
            if seq2.len == 0 {
                puts(out, "tr: when not truncating set1, string2 must be non-empty\n");
                return 1;
            }
            if seq2.ends_with_class {
                puts(out, "tr: when translating with string1 longer than string2,\nthe latter string must not end with a character class\n");
                return 1;
            }
            /* GNU string2_extend(): pad with the final character. */
            let last = seq2.data[seq2.len - 1];
            let target = if seq1.len < MAX_SET { seq1.len } else { MAX_SET };
            while seq2.len < target {
                if !seq2.push(last) {
                    break;
                }
            }
            seq2.ends_with_class = false;
        }
        if complement && set1_has_class {
            let mut homogeneous = seq2.len > 0;
            let first = if seq2.len > 0 { seq2.data[0] } else { 0 };
            let mut h = 1usize;
            while h < seq2.len {
                if seq2.data[h] != first {
                    homogeneous = false;
                    break;
                }
                h += 1;
            }
            if !(seq2.len == seq1.len && homogeneous) {
                puts(out, "tr: when translating with complemented character classes,\nstring2 must map all characters in the domain to one\n");
                return 1;
            }
        }
        /* Map the two expanded streams positionally, but mirror GNU's
         * special handling of aligned case-class constructs: [:lower:] ->
         * [:upper:] converts the whole lowercase domain (overriding any
         * earlier literal mapping, e.g. tr 'a[:lower:]' 'x[:upper:]' maps
         * a->A, not a->x), and vice versa.  Same-case class pairs are a
         * no-op for the rest of the construct. */
        let mut p = 0usize;
        while p < seq1.len && p < seq2.len {
            let t2 = seq2.tags[p];
            if (t2 & TAG_START) != 0
                && (t2 & (TAG_UPPER | TAG_LOWER)) != 0
                && (seq1.tags[p] & TAG_START) != 0
            {
                let k1 = seq1.tags[p] & (TAG_UPPER | TAG_LOWER);
                let k2 = t2 & (TAG_UPPER | TAG_LOWER);
                if k1 == TAG_LOWER && k2 == TAG_UPPER {
                    let mut b = b'a';
                    while b <= b'z' {
                        map[b as usize] = b - 32;
                        b += 1;
                    }
                } else if k1 == TAG_UPPER && k2 == TAG_LOWER {
                    let mut b = b'A';
                    while b <= b'Z' {
                        map[b as usize] = b + 32;
                        b += 1;
                    }
                }
                let mut q1 = p + 1;
                while q1 < seq1.len
                    && (seq1.tags[q1] & TAG_START) == 0
                    && (seq1.tags[q1] & (TAG_UPPER | TAG_LOWER)) != 0
                {
                    q1 += 1;
                }
                let mut q2 = p + 1;
                while q2 < seq2.len
                    && (seq2.tags[q2] & TAG_START) == 0
                    && (seq2.tags[q2] & (TAG_UPPER | TAG_LOWER)) != 0
                {
                    q2 += 1;
                }
                p = q1.min(q2);
                continue;
            }
            let to = seq2.data[p];
            map[seq1.data[p] as usize] = to;
            p += 1;
        }
        if !truncate && p < seq1.len && seq2.len > 0 {
            let to = seq2.data[seq2.len - 1];
            while p < seq1.len {
                map[seq1.data[p] as usize] = to;
                p += 1;
            }
        }
        if squeeze {
            seq2.mark(&mut sq);
        }
    }
    let _ = &mut errs;
    let _ = &mut squeeze_set;

    let mut inbuf = [0u8; 4096];
    let mut outbuf = [0u8; 4096];
    let mut outlen = 0usize;
    let mut prev: Option<u8> = None;
    loop {
        let n = stdin.read(&mut inbuf);
        if n == 0 {
            break;
        }
        let mut p = 0usize;
        while p < n {
            let ch = inbuf[p];
            p += 1;
            if del[ch as usize] {
                continue;
            }
            let o = map[ch as usize];
            if squeeze && sq[o as usize] && prev == Some(o) {
                continue;
            }
            prev = Some(o);
            outbuf[outlen] = o;
            outlen += 1;
            if outlen == outbuf.len() {
                emit_bytes(out, &mut outbuf, &mut outlen);
            }
        }
    }
    emit_bytes(out, &mut outbuf, &mut outlen);
    0
}

/// Small adapter kept for symmetry with the parser's error sink parameter.
struct ErrBuf<'a> {
    out: &'a mut dyn Sink,
    failed: bool,
}

impl<'a> Sink for ErrBuf<'a> {
    fn write(&mut self, data: &[u8]) {
        self.failed = true;
        self.out.write(data);
    }
}
