//! `sed`: stream editor (core POSIX subset).
//!
//! nsh had no `sed` builtin, so `sed 's/a/b/g' file`, `sed -n '2p'` and
//! similar pipelines failed with "sed: command not found". This implementation
//! is allocator-free: input and script live in fixed static buffers, and a
//! small backtracking BRE/ERE engine supports literals, `.`, `^`, `$`, `*`, GNU word/space classes and boundaries `\b`/`\B`/`\<`/`\>`/`\w`/`\W`/`\s`/`\S`,
//! GNU escape sequences `\a`/`\f`/`\v`/`\cX`/`\xHH`/`\oNNN`/`\dNNN` (patterns,
//! replacements and `y`),
//! `+`, `?`, `{m,n}`, classes/ranges, alternation, groups and backreferences
//! in both patterns `\1`..`\9` (BRE/ERE) and `s///` replacements `\0`..`\9` (`\0` = whole match, including GNU case-conversion escapes `\U`/`\L`/`\u`/`\l`/`\E`). Supported commands: `s`, `p`, `d`, `q`, `Q`, `=`,
//! `a`, `i`, `c`, `y`, `h`, `H`, `g`, `G`, `x`, labels and branches
//! (`:`, `b`, `t`, `T`), `{...}` command groups, `P`/`D`/`n`/`N` multiline
//! commands, `r`/`R` file append, `w`/`W` file write, `e` command execution,
//! `z` clear pattern, `F` print current input filename, `v` GNU version check,
//! `l` escaped listing (with `-l`/`--line-length` wrapping), `s///e`, `s///w file`, `$`, regex,
//! range, `0,/re/`, GNU `first~step` step addresses, relative range addresses `+N`/`~N`, `/re/I`, `/re/M` multiline, `\%re%` custom delimiter and `!` addresses, `-n/-E/-r/-e/-f/-z/-s/-u`, `--separate` per-file
//! streams, `--sandbox` disabling e/r/w commands and `s///e`,
//! `-i[SUFFIX]`/`--in-place[=SUFFIX]` in-place editing with optional backup
//! (including GNU `*` filename substitution in the backup suffix) and multiple
//! files/stdin. Bracket expressions support POSIX classes plus single-byte
//! collating symbols `[.c.]` and equivalence classes `[=c=]` in the C locale;
//! multi-byte collating locales are not supported.

use super::{to_str, Cmd as ShellCmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;

const INPUT_MAX: usize = 96 * 1024;
const MAX_LINES: usize = 2048;
const SCRIPT_MAX: usize = 8192;
const PAT_MAX: usize = 16384;
const MAX_CMDS: usize = 64;
const MAX_RE: usize = 12;
const EMPTY_RE: u8 = 255;
const MAX_NODES: usize = 256;
const MAX_ALTS: usize = 32;
const MAX_CLASSES: usize = 8;
const MAX_GROUPS: usize = 9;
const MAX_MAPS: usize = 8;
const NONE16: u16 = 0xFFFF;
const INF: u32 = u32::MAX;

/* node kinds */
const K_LIT: u8 = 0;
const K_ANY: u8 = 1;
const K_CLASS: u8 = 2;
const K_GROUP: u8 = 3;
const K_BOL: u8 = 4;
const K_EOL: u8 = 5;
const K_WBOUND: u8 = 6;
const K_NWBOUND: u8 = 7;
const K_WSTART: u8 = 8;
const K_WEND: u8 = 9;
const K_WORD: u8 = 10;
const K_NWORD: u8 = 11;
const K_SPACE: u8 = 12;
const K_NSPACE: u8 = 13;
const K_BACKREF: u8 = 14;
const K_BBUF_START: u8 = 15;
const K_BBUF_END: u8 = 16;

/* command kinds */
const C_SUB: u8 = 1;
const C_PRINT: u8 = 2;
const C_DELETE: u8 = 3;
const C_QUIT: u8 = 4;
const C_QUITS: u8 = 5;
const C_NUM: u8 = 6;
const C_APPEND: u8 = 7;
const C_INSERT: u8 = 8;
const C_CHANGE: u8 = 9;
const C_TRANS: u8 = 10;
const C_HOLD: u8 = 11;
const C_HOLD_APPEND: u8 = 12;
const C_GET_HOLD: u8 = 13;
const C_GET_HOLD_APPEND: u8 = 14;
const C_EXCHANGE: u8 = 15;
const C_LABEL: u8 = 16;
const C_BRANCH: u8 = 17;
const C_BRANCH_T: u8 = 18;
const C_BRANCH_T_NOT: u8 = 19;
const C_BLOCK_OPEN: u8 = 20;
const C_BLOCK_CLOSE: u8 = 21;
const C_READ: u8 = 22;
const C_WRITE: u8 = 23;
const C_WRITE_FIRST: u8 = 24;
const C_READ_LINE: u8 = 25;
const C_PRINT_FIRST: u8 = 26;
const C_DELETE_FIRST: u8 = 27;
const C_NEXT: u8 = 28;
const C_APPEND_NEXT: u8 = 29;
const C_EXEC: u8 = 30;
const C_ZAP: u8 = 31;
const C_FILENAME: u8 = 32;
const C_VERSION: u8 = 33;
const C_LIST: u8 = 34;

static INVALID_RHS_REF: [&str; 10] = [
    "",
    "invalid reference \\1 on `s' command's RHS",
    "invalid reference \\2 on `s' command's RHS",
    "invalid reference \\3 on `s' command's RHS",
    "invalid reference \\4 on `s' command's RHS",
    "invalid reference \\5 on `s' command's RHS",
    "invalid reference \\6 on `s' command's RHS",
    "invalid reference \\7 on `s' command's RHS",
    "invalid reference \\8 on `s' command's RHS",
    "invalid reference \\9 on `s' command's RHS",
];

/* address kinds */
const A_NONE: u8 = 0;
const A_LINE: u8 = 1;
const A_LAST: u8 = 2;
const A_RE: u8 = 3;
const A_STEP: u8 = 4;
const A_REL_PLUS: u8 = 5;
const A_REL_TILDE: u8 = 6;

#[derive(Clone, Copy)]
struct SedLine {
    off: u32,
    len: u32,
    nl: bool,
    src: u16,
}

#[derive(Clone, Copy)]
struct ReNode {
    kind: u8,
    ch: u8,
    cls: u8,
    group: u8,
    child_start: u16,
    child_len: u8,
    pad: u8,
    next: u16,
    min: u32,
    max: u32,
}

impl ReNode {
    const fn simple(kind: u8, ch: u8) -> ReNode {
        ReNode {
            kind,
            ch,
            cls: 0,
            group: 0,
            child_start: 0,
            child_len: 0,
            pad: 0,
            next: NONE16,
            min: 1,
            max: 1,
        }
    }
}

#[derive(Clone, Copy)]
pub(super) struct ReProg {
    nodes: [ReNode; MAX_NODES],
    n_nodes: u16,
    alt_first: [u16; MAX_ALTS],
    n_alts: u8,
    top_start: u8,
    top_len: u8,
    classes: [[u64; 4]; MAX_CLASSES],
    n_classes: u8,
    ngroups: u8,
    extended: bool,
    valid: bool,
}

impl ReProg {
    pub(super) const fn blank(extended: bool) -> ReProg {
        ReProg {
            nodes: [ReNode::simple(K_LIT, 0); MAX_NODES],
            n_nodes: 0,
            alt_first: [NONE16; MAX_ALTS],
            n_alts: 0,
            top_start: 0,
            top_len: 0,
            classes: [[0u64; 4]; MAX_CLASSES],
            n_classes: 0,
            ngroups: 0,
            extended,
            valid: true,
        }
    }
}

struct SedStore {
    data: UnsafeCell<[u8; INPUT_MAX]>,
    lines: UnsafeCell<[SedLine; MAX_LINES]>,
    script: UnsafeCell<[u8; SCRIPT_MAX]>,
    pat: UnsafeCell<[u8; PAT_MAX]>,
    tmp: UnsafeCell<[u8; PAT_MAX]>,
    hold: UnsafeCell<[u8; PAT_MAX]>,
    re: UnsafeCell<[ReProg; MAX_RE]>,
    maps: UnsafeCell<[[u8; 256]; MAX_MAPS]>,
}

unsafe impl Sync for SedStore {}

static SED: SedStore = SedStore {
    data: UnsafeCell::new([0u8; INPUT_MAX]),
    lines: UnsafeCell::new([SedLine { off: 0, len: 0, nl: false, src: NONE16 }; MAX_LINES]),
    script: UnsafeCell::new([0u8; SCRIPT_MAX]),
    pat: UnsafeCell::new([0u8; PAT_MAX]),
    tmp: UnsafeCell::new([0u8; PAT_MAX]),
    hold: UnsafeCell::new([0u8; PAT_MAX]),
    re: UnsafeCell::new([ReProg::blank(false); MAX_RE]),
    maps: UnsafeCell::new([[0u8; 256]; MAX_MAPS]),
};

fn data_ptr() -> *mut u8 {
    SED.data.get() as *mut u8
}
fn lines_ptr() -> *mut SedLine {
    SED.lines.get() as *mut SedLine
}
fn script_ptr() -> *mut u8 {
    SED.script.get() as *mut u8
}
fn pat_ptr() -> *mut u8 {
    SED.pat.get() as *mut u8
}
fn tmp_ptr() -> *mut u8 {
    SED.tmp.get() as *mut u8
}
fn hold_ptr() -> *mut u8 {
    SED.hold.get() as *mut u8
}
fn re_ptr(i: usize) -> *mut ReProg {
    unsafe { (SED.re.get() as *mut ReProg).add(i) }
}
fn map_ptr(i: usize) -> *mut u8 {
    unsafe { (SED.maps.get() as *mut u8).add(i * 256) }
}

fn get_line(i: usize) -> SedLine {
    unsafe { *lines_ptr().add(i) }
}
fn set_line(i: usize, r: SedLine) {
    unsafe {
        *lines_ptr().add(i) = r;
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}
fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

/* ---- small regex engine ------------------------------------------------ */

fn bit_set(bits: &mut [u64; 4], b: u8) {
    bits[(b >> 6) as usize] |= 1u64 << (b & 63);
}
fn bit_get(bits: &[u64; 4], b: u8) -> bool {
    (bits[(b >> 6) as usize] & (1u64 << (b & 63))) != 0
}
fn is_word(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}
fn is_space_byte(b: u8) -> bool {
    b == b' ' || (b >= 9 && b <= 13)
}
fn is_boundary_kind(kind: u8) -> bool {
    kind == K_BOL || kind == K_EOL || kind == K_WBOUND || kind == K_NWBOUND
        || kind == K_WSTART || kind == K_WEND || kind == K_BBUF_START || kind == K_BBUF_END
}

fn add_posix_class(bits: &mut [u64; 4], name: &[u8]) -> bool {
    let mut b = 0u16;
    while b < 256 {
        let c = b as u8;
        let hit = if name == b"digit" {
            c.is_ascii_digit()
        } else if name == b"alpha" {
            c.is_ascii_alphabetic()
        } else if name == b"alnum" {
            c.is_ascii_alphanumeric()
        } else if name == b"lower" {
            c.is_ascii_lowercase()
        } else if name == b"upper" {
            c.is_ascii_uppercase()
        } else if name == b"space" {
            c == b' ' || (c >= 9 && c <= 13)
        } else if name == b"blank" {
            c == b' ' || c == b'\t'
        } else if name == b"xdigit" {
            c.is_ascii_hexdigit()
        } else if name == b"punct" {
            c.is_ascii_punctuation()
        } else if name == b"print" {
            c >= 0x20 && c < 0x7f
        } else if name == b"graph" {
            c > 0x20 && c < 0x7f
        } else if name == b"cntrl" {
            c < 0x20 || c == 0x7f
        } else if name == b"word" {
            is_word(c)
        } else {
            return false;
        };
        if hit {
            bit_set(bits, c);
        }
        b += 1;
    }
    true
}

struct ReParser<'a> {
    pat: &'a [u8],
    pos: usize,
    posix: bool,
    prog: ReProg,
    closed_mask: u16,
    err: bool,
    err_msg: &'static str,
    /// GNU grep's regexp grammar is looser than GNU sed's in a few spots
    /// (leading/malformed ERE quantifiers, stacked BRE repeats, raw escapes).
    grep: bool,
}

enum BindErr {
    Unmatched,
    Content,
    TooBig,
}

enum GrepIval {
    Literal,
    Valid(u32, u32, usize),
    Bad(&'static str),
}

impl<'a> ReParser<'a> {
    fn new(pat: &'a [u8], extended: bool, posix: bool) -> ReParser<'a> {
        ReParser::new_mode(pat, extended, posix, false)
    }

    fn new_mode(pat: &'a [u8], extended: bool, posix: bool, grep: bool) -> ReParser<'a> {
        ReParser {
            pat,
            pos: 0,
            posix,
            prog: ReProg::blank(extended),
            closed_mask: 0,
            err: false,
            err_msg: "Invalid regular expression",
            grep,
        }
    }

    fn fail_re(&mut self, msg: &'static str) -> Option<u16> {
        self.err = true;
        self.err_msg = msg;
        None
    }

    fn add_node(&mut self, n: ReNode) -> Option<u16> {
        if self.prog.n_nodes as usize >= MAX_NODES {
            self.err = true;
            self.err_msg = "Regular expression too big";
            return None;
        }
        let idx = self.prog.n_nodes;
        self.prog.nodes[idx as usize] = n;
        self.prog.n_nodes += 1;
        Some(idx)
    }

    fn at_group_close(&self) -> bool {
        if self.pos >= self.pat.len() {
            return false;
        }
        if self.prog.extended {
            self.pat[self.pos] == b')'
        } else {
            self.pos + 1 < self.pat.len() && self.pat[self.pos] == b'\\' && self.pat[self.pos + 1] == b')'
        }
    }

    fn skip_group_close(&mut self) -> bool {
        if !self.at_group_close() {
            return false;
        }
        if self.prog.extended {
            self.pos += 1;
        } else {
            self.pos += 2;
        }
        true
    }

    fn is_alt_sep(&self) -> bool {
        if self.pos >= self.pat.len() {
            return false;
        }
        if self.prog.extended {
            self.pat[self.pos] == b'|'
        } else {
            !self.posix && self.pos + 1 < self.pat.len()
                && self.pat[self.pos] == b'\\' && self.pat[self.pos + 1] == b'|'
        }
    }

    fn skip_alt_sep(&mut self) -> bool {
        if !self.is_alt_sep() {
            return false;
        }
        if self.prog.extended {
            self.pos += 1;
        } else {
            self.pos += 2;
        }
        true
    }

    fn parse_alts(&mut self, in_group: bool) -> Option<(u16, u8)> {
        let mut firsts = [NONE16; MAX_ALTS];
        let mut count = 0usize;
        let base_mask = self.closed_mask;
        let mut closed_union = base_mask;
        loop {
            self.closed_mask = base_mask;
            let first = self.parse_seq(in_group)?;
            closed_union |= self.closed_mask;
            if count >= MAX_ALTS {
                self.err = true;
                self.err_msg = "Regular expression too big";
                return None;
            }
            firsts[count] = first;
            count += 1;
            if self.is_alt_sep() {
                self.skip_alt_sep();
                continue;
            }
            break;
        }
        self.closed_mask = closed_union;
        let start = self.prog.n_alts as usize;
        if start + count > MAX_ALTS {
            self.err = true;
            self.err_msg = "Regular expression too big";
            return None;
        }
        let mut i = 0usize;
        while i < count {
            self.prog.alt_first[start + i] = firsts[i];
            self.prog.n_alts += 1;
            i += 1;
        }
        Some((start as u16, count as u8))
    }

    fn wrap_repeat(&mut self, node: u16, min: u32, max: u32) -> Option<u16> {
        if self.prog.n_alts as usize >= MAX_ALTS {
            return self.fail_re("Regular expression too big");
        }
        self.prog.nodes[node as usize].next = NONE16;
        let ai = self.prog.n_alts as usize;
        self.prog.alt_first[ai] = node;
        self.prog.n_alts += 1;
        let mut w = ReNode::simple(K_GROUP, 0);
        w.group = 0;
        w.child_start = ai as u16;
        w.child_len = 1;
        w.min = min;
        w.max = max;
        self.add_node(w)
    }

    fn parse_seq(&mut self, in_group: bool) -> Option<u16> {
        let mut first: u16 = NONE16;
        let mut last: u16 = NONE16;
        while self.pos < self.pat.len() {
            if in_group && self.at_group_close() {
                break;
            }
            if self.is_alt_sep() {
                break;
            }
            let at_start = first == NONE16;
            if at_start {
                let b = self.pat[self.pos];
                if self.grep && self.prog.extended {
                    if b == b'*' || b == b'+' || b == b'?' {
                        /* glibc's grep grammar ignores a quantifier with no
                           operand (it quantifies the empty expression). */
                        self.pos += 1;
                        continue;
                    }
                    if b == b'{' {
                        match self.grep_ere_interval(self.pos + 1) {
                            GrepIval::Valid(_, _, end) => {
                                self.pos = end;
                                continue;
                            }
                            GrepIval::Bad(m) => return self.fail_re(m),
                            GrepIval::Literal => {}
                        }
                    }
                } else if self.prog.extended {
                    if b == b'*' || b == b'+' || b == b'?' || b == b'{' {
                        return self.fail_re("Invalid preceding regular expression");
                    }
                } else if !self.grep && b == b'\\' && self.pos + 1 < self.pat.len()
                    && self.pat[self.pos + 1] == b'{'
                {
                    return self.fail_re("Invalid preceding regular expression");
                }
            }
            let node = self.parse_atom(in_group, at_start)?;
            let node = self.parse_quantifier(node)?;
            if first == NONE16 {
                first = node;
            } else {
                self.prog.nodes[last as usize].next = node;
            }
            last = node;
        }
        Some(first)
    }

    /// GNU grep's ERE interval syntax: an unclosed or non-numeric brace is
    /// an ordinary literal `{`, while numeric-but-invalid contents are errors.
    fn grep_ere_interval(&self, start: usize) -> GrepIval {
        let len = self.pat.len();
        let mut close = start;
        while close < len && self.pat[close] != b'}' {
            close += 1;
        }
        if close >= len {
            return GrepIval::Literal;
        }
        let content = &self.pat[start..close];
        if content.is_empty() {
            return GrepIval::Bad("Invalid content of \\{\\}");
        }
        let mut commas = 0usize;
        let mut i = 0usize;
        while i < content.len() {
            let c = content[i];
            if c == b',' {
                commas += 1;
            } else if !c.is_ascii_digit() {
                return GrepIval::Literal;
            }
            i += 1;
        }
        if commas > 1 {
            return GrepIval::Bad("Invalid content of \\{\\}");
        }
        let mut nums = [0u64; 2];
        let mut have = [false; 2];
        let mut which = 0usize;
        i = 0;
        while i < content.len() {
            let c = content[i];
            if c == b',' {
                which = 1;
            } else {
                have[which] = true;
                nums[which] = nums[which].saturating_mul(10).saturating_add((c - b'0') as u64);
            }
            i += 1;
        }
        if commas == 0 && !have[0] {
            return GrepIval::Bad("Invalid content of \\{\\}");
        }
        let lo = if have[0] { nums[0] } else { 0 };
        let hi = if commas == 1 {
            if have[1] { nums[1] } else { u32::MAX as u64 }
        } else {
            lo
        };
        if lo > hi {
            return GrepIval::Bad("Invalid content of \\{\\}");
        }
        if lo > 32767 || (hi != u32::MAX as u64 && hi > 32767) {
            return GrepIval::Bad("Regular expression too big");
        }
        let hi32 = if hi == u32::MAX as u64 { INF } else { hi as u32 };
        GrepIval::Valid(lo as u32, hi32, close + 1)
    }

    fn parse_quantifier(&mut self, mut node: u16) -> Option<u16> {
        if self.pos >= self.pat.len() {
            return Some(node);
        }
        let kind = self.prog.nodes[node as usize].kind;
        let boundary = is_boundary_kind(kind);
        let mut applied = false;
        loop {
            if self.pos >= self.pat.len() {
                return Some(node);
            }
            let b = self.pat[self.pos];
            /* tok: 1='*', 2='+', 3='?', 4=bounds */
            let tok: u8;
            let mut qmin: u32 = 1;
            let mut qmax: u32 = 1;
            let mut next_pos = self.pos;
            let mut bound_start = 0usize;
            let mut bound_bre = false;
            if self.prog.extended {
                match b {
                    b'*' => {
                        tok = 1;
                        qmin = 0;
                        qmax = INF;
                        next_pos = self.pos + 1;
                    }
                    b'+' => {
                        tok = 2;
                        qmin = 1;
                        qmax = INF;
                        next_pos = self.pos + 1;
                    }
                    b'?' => {
                        tok = 3;
                        qmin = 0;
                        qmax = 1;
                        next_pos = self.pos + 1;
                    }
                    b'{' => {
                        tok = 4;
                        bound_start = self.pos + 1;
                    }
                    _ => break,
                }
            } else if b == b'*' {
                tok = 1;
                qmin = 0;
                qmax = INF;
                next_pos = self.pos + 1;
            } else if b == b'\\' && self.pos + 1 < self.pat.len() {
                match self.pat[self.pos + 1] {
                    b'+' if !self.posix => {
                        tok = 2;
                        qmin = 1;
                        qmax = INF;
                        next_pos = self.pos + 2;
                    }
                    b'?' if !self.posix => {
                        tok = 3;
                        qmin = 0;
                        qmax = 1;
                        next_pos = self.pos + 2;
                    }
                    b'{' => {
                        tok = 4;
                        bound_start = self.pos + 2;
                        bound_bre = true;
                    }
                    _ => break,
                }
            } else {
                break;
            }
            if boundary {
                if self.grep {
                    if tok == 4 {
                        if self.prog.extended {
                            match self.grep_ere_interval(bound_start) {
                                GrepIval::Valid(_, _, end) => {
                                    self.pos = end;
                                    continue;
                                }
                                GrepIval::Bad(m) => return self.fail_re(m),
                                GrepIval::Literal => break,
                            }
                        }
                        /* BRE grep treats `\{...\}` after an anchor as a
                           literal atom. */
                        break;
                    }
                    self.pos = next_pos;
                    continue;
                }
                if self.prog.extended {
                    self.err = true;
                    self.err_msg = "Invalid preceding regular expression";
                    return None;
                }
                /* GNU BRE still rejects interval bounds immediately after a
                   zero-width anchor/boundary; only `*`, `\+`, `\?` fall
                   back to a literal atom. */
                if tok == 4 {
                    self.err = true;
                    self.err_msg = "Invalid preceding regular expression";
                    return None;
                }
                /* BRE: `*`, `\+`, `\?` after an anchor/boundary are literal atoms. */
                return Some(node);
            }
            if !self.prog.extended && applied && (tok == 1 || tok == 4) && !self.grep {
                self.err = true;
                self.err_msg = "Invalid preceding regular expression";
                return None;
            }
            if tok == 4 {
                if self.grep && self.prog.extended {
                    match self.grep_ere_interval(bound_start) {
                        GrepIval::Valid(lo, hi, end) => {
                            qmin = lo;
                            qmax = hi;
                            self.pos = end;
                        }
                        GrepIval::Bad(m) => return self.fail_re(m),
                        GrepIval::Literal => break,
                    }
                } else {
                    match self.parse_bounds(bound_start, bound_bre) {
                        Ok((lo, hi, end)) => {
                            qmin = lo;
                            qmax = hi;
                            self.pos = end;
                        }
                        Err(e) => {
                            self.err = true;
                            self.err_msg = match e {
                                BindErr::Unmatched => "Unmatched \\{",
                                BindErr::Content => "Invalid content of \\{\\}",
                                BindErr::TooBig => "Regular expression too big",
                            };
                            return None;
                        }
                    }
                }
            } else {
                self.pos = next_pos;
            }
            if !applied {
                self.prog.nodes[node as usize].min = qmin;
                self.prog.nodes[node as usize].max = qmax;
                applied = true;
            } else {
                node = self.wrap_repeat(node, qmin, qmax)?;
                applied = true;
            }
        }
        Some(node)
    }

    /* Parse `m`, `m,`, `,n`, `m,n` or empty comma bounds ending at `}` (or `\}` in BRE).
       On success returns (min,max,index_after_closing_delimiter). */
    fn parse_bounds(&self, start: usize, bre: bool) -> Result<(u32, u32, usize), BindErr> {
        let len = self.pat.len();
        /* Locate the closing delimiter first so malformed content can be
           distinguished from an unclosed interval. */
        let mut close = start;
        let mut close_len = 0usize;
        while close < len {
            if !bre && self.pat[close] == b'}' {
                close_len = 1;
                break;
            }
            if bre && self.pat[close] == b'\\' && close + 1 < len && self.pat[close + 1] == b'}' {
                close_len = 2;
                break;
            }
            close += 1;
        }
        if close_len == 0 {
            return Err(BindErr::Unmatched);
        }
        let mut nums = [0u32; 2];
        let mut have = [false; 2];
        let mut which = 0usize;
        let mut saw_comma = false;
        let mut p = start;
        while p < close {
            let c = self.pat[p];
            if c == b',' {
                if saw_comma {
                    return Err(BindErr::Content);
                }
                saw_comma = true;
                which = 1;
                p += 1;
                continue;
            }
            if c.is_ascii_digit() {
                have[which] = true;
                nums[which] = nums[which].saturating_mul(10).saturating_add((c - b'0') as u32);
                p += 1;
                continue;
            }
            return Err(BindErr::Content);
        }
        if !saw_comma && !have[0] {
            return Err(BindErr::Content);
        }
        let lo = if have[0] { nums[0] } else { 0 };
        let hi = if saw_comma {
            if have[1] { nums[1] } else { INF }
        } else {
            lo
        };
        if lo > hi {
            return Err(BindErr::Content);
        }
        if lo > 32767 || (hi != INF && hi > 32767) {
            return Err(BindErr::TooBig);
        }
        Ok((lo, hi, close + close_len))
    }

    fn parse_class(&mut self) -> Option<u16> {
        /* at '[' */
        let pat_start = self.pos;
        self.pos += 1;
        if self.prog.n_classes as usize >= MAX_CLASSES {
            self.err = true;
            return None;
        }
        let ci = self.prog.n_classes as usize;
        let mut bits = [0u64; 4];
        let mut neg = false;
        if self.pos < self.pat.len() && self.pat[self.pos] == b'^' {
            neg = true;
            self.pos += 1;
        }
        let mut first = true;
        while self.pos < self.pat.len() {
            let b = self.pat[self.pos];
            if b == b']' && !first {
                self.pos += 1;
                self.prog.classes[ci] = bits;
                self.prog.n_classes += 1;
                let mut n = ReNode::simple(K_CLASS, 0);
                n.cls = ci as u8;
                n.pad = if neg { 1 } else { 0 };
                return self.add_node(n);
            }
            first = false;
            if b == b'[' && self.pos + 1 < self.pat.len() && self.pat[self.pos + 1] == b':' {
                if let Some(endrel) = find_sub(&self.pat[self.pos + 2..], b":]") {
                    let name = &self.pat[self.pos + 2..self.pos + 2 + endrel];
                    if !add_posix_class(&mut bits, name) {
                        return self.fail_re("Invalid character class name");
                    }
                    self.pos += 2 + endrel + 2;
                    continue;
                }
            }
            let mut eq1 = false;
            let c1 = if b == b'[' && self.pos + 1 < self.pat.len()
                && (self.pat[self.pos + 1] == b'=' || self.pat[self.pos + 1] == b'.')
            {
                let mark = self.pat[self.pos + 1];
                let (v, eq) = match self.parse_coll_elem(mark) {
                    Some(x) => x,
                    None => return None,
                };
                eq1 = eq;
                v
            } else if b == b'\\' && self.pos + 1 < self.pat.len() {
                let v = self.pat[self.pos + 1];
                self.pos += 2;
                v
            } else {
                self.pos += 1;
                b
            };
            if self.pos + 1 < self.pat.len() && self.pat[self.pos] == b'-' && self.pat[self.pos + 1] != b']' {
                if eq1 {
                    return self.fail_re("Invalid range end");
                }
                self.pos += 1;
                let mut eq2 = false;
                let c2 = if self.pat[self.pos] == b'[' && self.pos + 1 < self.pat.len()
                    && (self.pat[self.pos + 1] == b'=' || self.pat[self.pos + 1] == b'.')
                {
                    let mark = self.pat[self.pos + 1];
                    let (v, eq) = match self.parse_coll_elem(mark) {
                        Some(x) => x,
                        None => return None,
                    };
                    eq2 = eq;
                    v
                } else if self.pat[self.pos] == b'\\' && self.pos + 1 < self.pat.len() {
                    let v = self.pat[self.pos + 1];
                    self.pos += 2;
                    v
                } else {
                    let v = self.pat[self.pos];
                    self.pos += 1;
                    v
                };
                if eq2 {
                    return self.fail_re("Invalid range end");
                }
                if c1 > c2 {
                    return self.fail_re("Invalid range end");
                }
                let mut c = c1 as u16;
                while c <= c2 as u16 {
                    bit_set(&mut bits, c as u8);
                    c += 1;
                }
            } else {
                bit_set(&mut bits, c1);
            }
        }
        let tail = &self.pat[pat_start..];
        if tail == b"[" || tail == b"[^" {
            return self.fail_re("Invalid regular expression");
        }
        self.fail_re("Unmatched [, [^, [:, [., or [=")
    }

    /* Parses a collating symbol `[.c.]` or equivalence class `[=c=]` inside a
       bracket expression. C locale accepts exactly one byte; returns the byte
       and whether it was an equivalence class. */
    fn parse_coll_elem(&mut self, mark: u8) -> Option<(u8, bool)> {
        let name_start = self.pos + 2;
        let needle = [mark, b']'];
        let rel = match find_sub(&self.pat[name_start..], &needle) {
            Some(v) => v,
            None => {
                self.err = true;
                self.err_msg = "Unmatched [, [^, [:, [., or [=";
                return None;
            }
        };
        let name = &self.pat[name_start..name_start + rel];
        if name.len() != 1 {
            self.err = true;
            self.err_msg = "Invalid collation character";
            return None;
        }
        let v = name[0];
        self.pos = name_start + rel + 2;
        Some((v, mark == b'='))
    }

    fn parse_atom(&mut self, in_group: bool, at_start: bool) -> Option<u16> {
        let b = self.pat[self.pos];
        if b == b'.' {
            self.pos += 1;
            return self.add_node(ReNode::simple(K_ANY, 0));
        }
        if b == b'^' && at_start {
            self.pos += 1;
            return self.add_node(ReNode::simple(K_BOL, 0));
        }
        if b == b'$' {
            let mut end = self.prog.extended || self.pos + 1 >= self.pat.len();
            if !end {
                let p2 = self.pos + 1;
                end = self.pat[p2] == b'\\' && p2 + 1 < self.pat.len()
                    && (self.pat[p2 + 1] == b')' || self.pat[p2 + 1] == b'|');
            }
            if end {
                self.pos += 1;
                return self.add_node(ReNode::simple(K_EOL, 0));
            }
        }
        if b == b'[' {
            return self.parse_class();
        }
        if b == b'\\' && self.pos + 1 < self.pat.len() {
            let c = self.pat[self.pos + 1];
            if !self.prog.extended && c == b'(' {
                self.pos += 2;
                if self.prog.ngroups as usize >= MAX_GROUPS {
                    return self.fail_re("Regular expression too big");
                }
                self.prog.ngroups += 1;
                let gid = self.prog.ngroups;
                let (cs, cl) = self.parse_alts(true)?;
                if !self.skip_group_close() {
                    return self.fail_re("Unmatched ( or \\(");
                }
                self.closed_mask |= 1u16 << gid;
                let mut n = ReNode::simple(K_GROUP, 0);
                n.group = gid;
                n.child_start = cs;
                n.child_len = cl;
                return self.add_node(n);
            }
            let gnu_kind = if self.posix {
                None
            } else {
                match c {
                    b'`' => Some(K_BBUF_START),
                    b'\'' => Some(K_BBUF_END),
                    b'b' => Some(K_WBOUND),
                    b'B' => Some(K_NWBOUND),
                    b'<' => Some(K_WSTART),
                    b'>' => Some(K_WEND),
                    b'w' => Some(K_WORD),
                    b'W' => Some(K_NWORD),
                    b's' => Some(K_SPACE),
                    b'S' => Some(K_NSPACE),
                    _ => None,
                }
            };
            let esc_pos = self.pos + 1;
            if let Some(gk) = gnu_kind {
                self.pos += 2;
                return self.add_node(ReNode::simple(gk, 0));
            }
            if !self.prog.extended && c == b')' {
                return self.fail_re("Unmatched ) or \\)");
            }
            if c >= b'1' && c <= b'9' {
                self.pos += 2;
                let gid = (c - b'0') as u8;
                if (self.closed_mask & (1u16 << gid)) == 0 {
                    return self.fail_re("Invalid back reference");
                }
                let mut n = ReNode::simple(K_BACKREF, 0);
                n.group = gid;
                return self.add_node(n);
            }
            self.pos = esc_pos + 1;
            return self.add_node(ReNode::simple(K_LIT, c));
        }
        if self.prog.extended && b == b'(' {
            self.pos += 1;
            if self.prog.ngroups as usize >= MAX_GROUPS {
                return self.fail_re("Regular expression too big");
            }
            self.prog.ngroups += 1;
            let gid = self.prog.ngroups;
            let (cs, cl) = self.parse_alts(true)?;
            if !self.at_group_close() {
                return self.fail_re("Unmatched ( or \\(");
            }
            self.skip_group_close();
            self.closed_mask |= 1u16 << gid;
            let mut n = ReNode::simple(K_GROUP, 0);
            n.group = gid;
            n.child_start = cs;
            n.child_len = cl;
            return self.add_node(n);
        }
        if b == b'\\' {
            return self.fail_re("Trailing backslash");
        }
        /* Unescaped ')' or '\)' outside a group is treated literally here. */
        self.pos += 1;
        let _ = in_group;
        self.add_node(ReNode::simple(K_LIT, b))
    }
}

fn find_sub(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || hay.len() < needle.len() {
        return None;
    }
    let mut i = 0usize;
    while i + needle.len() <= hay.len() {
        let mut eq = true;
        let mut k = 0usize;
        while k < needle.len() {
            if hay[i + k] != needle[k] {
                eq = false;
                break;
            }
            k += 1;
        }
        if eq {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn decode_escape(c: u8) -> u8 {
    match c {
        b'n' => b'\n',
        b't' => b'\t',
        b'r' => b'\r',
        b'a' => 0x07,
        b'f' => 0x0c,
        b'v' => 0x0b,
        other => other,
    }
}

/* Decode one GNU sed escape whose letter is at `pat[pos]`. Returns the
   decoded byte and how many pattern bytes (including the letter) were
   consumed. Numeric escapes consume 1..N digits and keep the low 8 bits;
   with no valid digits the letter itself is literal. */
fn gnu_escape(pat: &[u8], pos: usize) -> Option<(u8, usize)> {
    if pos >= pat.len() {
        return None;
    }
    let c = pat[pos];
    if c == b'x' {
        let mut v: u32 = 0;
        let mut n = 0usize;
        while n < 2 && pos + 1 + n < pat.len() {
            let d = pat[pos + 1 + n];
            let dv = if d.is_ascii_digit() {
                Some((d - b'0') as u32)
            } else if (d | 0x20) >= b'a' && (d | 0x20) <= b'f' {
                Some(((d | 0x20) - b'a' + 10) as u32)
            } else {
                None
            };
            match dv {
                Some(x) => {
                    v = v * 16 + x;
                    n += 1;
                }
                None => break,
            }
        }
        if n == 0 {
            return Some((b'x', 1));
        }
        return Some(((v & 0xff) as u8, 1 + n));
    }
    if c == b'o' {
        let mut v: u32 = 0;
        let mut n = 0usize;
        while n < 3 && pos + 1 + n < pat.len() {
            let d = pat[pos + 1 + n];
            if d >= b'0' && d <= b'7' {
                v = v * 8 + (d - b'0') as u32;
                n += 1;
            } else {
                break;
            }
        }
        if n == 0 {
            return Some((b'o', 1));
        }
        return Some(((v & 0xff) as u8, 1 + n));
    }
    if c == b'd' {
        let mut v: u32 = 0;
        let mut n = 0usize;
        while n < 3 && pos + 1 + n < pat.len() {
            let d = pat[pos + 1 + n];
            if d.is_ascii_digit() {
                v = v * 10 + (d - b'0') as u32;
                n += 1;
            } else {
                break;
            }
        }
        if n == 0 {
            return Some((b'd', 1));
        }
        return Some(((v & 0xff) as u8, 1 + n));
    }
    if c == b'c' {
        if pos + 1 >= pat.len() {
            return None;
        }
        let x = pat[pos + 1].to_ascii_uppercase();
        return Some((x ^ 0x40, 2));
    }
    Some((decode_escape(c), 1))
}

/* GNU sed decodes its own escape sequences before regex compilation, so a
   decoded metacharacter (e.g. \x2e -> '.') participates in regex syntax. */
fn decode_pattern(raw: &[u8], out: &mut [u8; 512]) -> Option<usize> {
    if raw.len() > out.len() {
        return None;
    }
    let mut i = 0usize;
    let mut n = 0usize;
    while i < raw.len() {
        if raw[i] == b'\\' && i + 1 < raw.len() {
            let c = raw[i + 1];
            let special = c == b'x' || c == b'o' || c == b'd' || c == b'c'
                || c == b'a' || c == b'f' || c == b'v'
                || c == b'n' || c == b't' || c == b'r';
            if special {
                match gnu_escape(raw, i + 1) {
                    Some((v, adv)) => {
                        out[n] = v;
                        n += 1;
                        i += 1 + adv;
                    }
                    None => return None,
                }
                continue;
            }
            if n + 2 > out.len() {
                return None;
            }
            out[n] = b'\\';
            out[n + 1] = c;
            n += 2;
            i += 2;
            continue;
        }
        out[n] = raw[i];
        n += 1;
        i += 1;
    }
    Some(n)
}

pub(super) fn compile_re(pat: &[u8], extended: bool, posix: bool, dst: *mut ReProg) -> Result<(), &'static str> {
    compile_re_mode(pat, extended, posix, false, true, dst)
}

/// GNU grep hands the raw pattern to the regex engine (sed-style `\n`/`\t`
/// escapes are not decoded) and uses glibc grep grammar.
pub(super) fn compile_grep_re(pat: &[u8], extended: bool, dst: *mut ReProg) -> Result<(), &'static str> {
    compile_re_mode(pat, extended, false, true, false, dst)
}

fn compile_re_mode(
    pat: &[u8],
    extended: bool,
    posix: bool,
    grep: bool,
    decode: bool,
    dst: *mut ReProg,
) -> Result<(), &'static str> {
    let mut dec = [0u8; 512];
    let bytes: &[u8] = if decode {
        let dlen = match decode_pattern(pat, &mut dec) {
            Some(v) => v,
            None => return Err("invalid regular expression"),
        };
        &dec[..dlen]
    } else {
        if pat.len() > PAT_MAX {
            return Err("Regular expression too big");
        }
        pat
    };
    let mut p = ReParser::new_mode(bytes, extended, posix, grep);
    let res = p.parse_alts(false);
    if p.err {
        return Err(p.err_msg);
    }
    if p.pos < p.pat.len() || res.is_none() {
        return Err("Invalid regular expression");
    }
    let (ts, tl) = res.unwrap();
    p.prog.top_start = ts as u8;
    p.prog.top_len = tl;
    if p.prog.n_alts == 0 || tl == 0 {
        return Err("Invalid regular expression");
    }
    unsafe {
        *dst = p.prog;
    }
    Ok(())
}

#[derive(Clone, Copy)]
struct Caps {
    sp: [u32; (MAX_GROUPS + 1) * 2],
}

impl Caps {
    fn unset() -> Caps {
        Caps { sp: [u32::MAX; (MAX_GROUPS + 1) * 2] }
    }
    fn pair(&self, g: usize) -> Option<(usize, usize)> {
        let s = self.sp[g * 2];
        let e = self.sp[g * 2 + 1];
        if s == u32::MAX || e == u32::MAX {
            None
        } else {
            Some((s as usize, e as usize))
        }
    }
}

/* Caps has 2 slots per group, so give it 20 u32 entries in practice. */
struct MatchState {
    steps: u32,
    ic: bool,
    ml: bool,
    class_nl: bool,
    limit: usize,
}

fn lit_eq(a: u8, b: u8, ic: bool) -> bool {
    if ic {
        a.to_ascii_lowercase() == b.to_ascii_lowercase()
    } else {
        a == b
    }
}

fn class_match(prog: &ReProg, cls: u8, b: u8, ic: bool, neg: bool) -> bool {
    let bits = &prog.classes[cls as usize];
    let mut hit = bit_get(bits, b);
    if !hit && ic {
        let other = if b.is_ascii_lowercase() {
            b.to_ascii_uppercase()
        } else if b.is_ascii_uppercase() {
            b.to_ascii_lowercase()
        } else {
            b
        };
        hit = bit_get(bits, other);
    }
    if neg { !hit } else { hit }
}

fn simple_match(prog: &ReProg, node: &ReNode, line: &[u8], pos: usize, caps: &Caps, st: &MatchState) -> Option<usize> {
    match node.kind {
        K_LIT => {
            if pos < st.limit && lit_eq(line[pos], node.ch, st.ic) {
                Some(pos + 1)
            } else {
                None
            }
        }
        K_ANY => {
            if pos < st.limit && !(st.ml && line[pos] == b'\n') {
                Some(pos + 1)
            } else {
                None
            }
        }
        K_CLASS => {
            if pos < st.limit
                && !(node.pad != 0 && !st.class_nl && line[pos] == b'\n')
                && class_match(prog, node.cls, line[pos], st.ic, node.pad != 0)
            {
                Some(pos + 1)
            } else {
                None
            }
        }
        K_BOL => {
            if pos == 0 || (st.ml && pos > 0 && line[pos - 1] == b'\n') {
                Some(pos)
            } else {
                None
            }
        }
        K_EOL => {
            if pos == line.len() || (st.ml && pos < line.len() && line[pos] == b'\n') {
                Some(pos)
            } else {
                None
            }
        }
        K_BBUF_START => {
            if pos == 0 { Some(pos) } else { None }
        }
        K_BBUF_END => {
            if pos == line.len() { Some(pos) } else { None }
        }
        K_WBOUND => {
            let pw = pos > 0 && is_word(line[pos - 1]);
            let nw = pos < line.len() && is_word(line[pos]);
            if pw != nw { Some(pos) } else { None }
        }
        K_NWBOUND => {
            let pw = pos > 0 && is_word(line[pos - 1]);
            let nw = pos < line.len() && is_word(line[pos]);
            if pw == nw { Some(pos) } else { None }
        }
        K_WSTART => {
            let pw = pos > 0 && is_word(line[pos - 1]);
            let nw = pos < line.len() && is_word(line[pos]);
            if !pw && nw { Some(pos) } else { None }
        }
        K_WEND => {
            let pw = pos > 0 && is_word(line[pos - 1]);
            let nw = pos < line.len() && is_word(line[pos]);
            if pw && !nw { Some(pos) } else { None }
        }
        K_WORD => {
            if pos < st.limit && is_word(line[pos]) { Some(pos + 1) } else { None }
        }
        K_NWORD => {
            if pos < st.limit && !is_word(line[pos]) { Some(pos + 1) } else { None }
        }
        K_SPACE => {
            if pos < st.limit && is_space_byte(line[pos]) { Some(pos + 1) } else { None }
        }
        K_NSPACE => {
            if pos < st.limit && !is_space_byte(line[pos]) { Some(pos + 1) } else { None }
        }
        K_BACKREF => {
            let (cs, ce) = caps.pair(node.group as usize)?;
            let len = ce - cs;
            if cs > ce || ce > line.len() || pos + len > st.limit {
                return None;
            }
            let mut i = 0usize;
            while i < len {
                if !lit_eq(line[pos + i], line[cs + i], st.ic) {
                    return None;
                }
                i += 1;
            }
            Some(pos + len)
        }
        _ => None,
    }
}

fn match_group_once(
    prog: &ReProg,
    node: &ReNode,
    line: &[u8],
    pos: usize,
    caps: Caps,
    st: &mut MatchState,
    depth: u32,
) -> Option<(usize, Caps)> {
    if depth > 256 || st.steps == 0 {
        return None;
    }
    let mut best: Option<(usize, Caps)> = None;
    let start = node.child_start as usize;
    let len = node.child_len as usize;
    let mut ai = start;
    while ai < start + len && ai < prog.n_alts as usize {
        let first = prog.alt_first[ai];
        let r = if first == NONE16 {
            Some((pos, caps))
        } else {
            match_chain(prog, first, line, pos, caps, st, depth + 1)
        };
        if let Some((end, mut c)) = r {
            let g = node.group as usize;
            if g > 0 && g < 10 && g * 2 + 1 < c.sp.len() {
                c.sp[g * 2] = pos as u32;
                c.sp[g * 2 + 1] = end as u32;
            }
            let take = match best {
                None => true,
                Some((be, _)) => end > be,
            };
            if take {
                best = Some((end, c));
            }
        }
        ai += 1;
    }
    best
}

fn match_group_quant_rec(
    prog: &ReProg,
    node: &ReNode,
    next: u16,
    line: &[u8],
    pos: usize,
    caps: Caps,
    st: &mut MatchState,
    depth: u32,
    count: usize,
    limit: usize,
) -> Option<(usize, Caps)> {
    if depth > 256 || st.steps == 0 {
        return None;
    }
    if count < limit {
        let saved = st.limit;
        let mut cap = saved;
        loop {
            st.limit = cap;
            let gm = match_group_once(prog, node, line, pos, caps, st, depth + 1);
            st.limit = saved;
            let (end, nc) = match gm {
                Some(v) => v,
                None => break,
            };
            if end == pos {
                /* A zero-width repetition is only taken when the minimum
                   repetition count still requires it.  Once the minimum is
                   met, GNU keeps the earlier capture instead of overwriting
                   it with an extra empty repetition. */
                if (count as u32) < node.min {
                    if let Some(r) = match_group_quant_rec(
                        prog, node, next, line, end, nc, st, depth + 1, count + 1, limit,
                    ) {
                        return Some(r);
                    }
                }
                break;
            }
            if let Some(r) =
                match_group_quant_rec(prog, node, next, line, end, nc, st, depth + 1, count + 1, limit)
            {
                return Some(r);
            }
            cap = end - 1;
        }
    }
    if (count as u32) >= node.min {
        return match_chain(prog, next, line, pos, caps, st, depth + 1);
    }
    None
}

fn match_group_quant(
    prog: &ReProg,
    node: &ReNode,
    next: u16,
    line: &[u8],
    pos: usize,
    caps: Caps,
    st: &mut MatchState,
    depth: u32,
) -> Option<(usize, Caps)> {
    /* Quantified group: greedy backtracking up to 128 deterministic repeats.
       Each recursion level also advances `depth`, and match_chain caps that at
       256, so 128 leaves headroom for surrounding pattern nodes. */
    const MAX_REP: usize = 128;
    let limit = if node.max > MAX_REP as u32 { MAX_REP } else { node.max as usize };
    match_group_quant_rec(prog, node, next, line, pos, caps, st, depth, 0, limit)
}

fn match_chain(
    prog: &ReProg,
    term: u16,
    line: &[u8],
    pos: usize,
    caps: Caps,
    st: &mut MatchState,
    depth: u32,
) -> Option<(usize, Caps)> {
    if term == NONE16 {
        return Some((pos, caps));
    }
    if depth > 256 || st.steps == 0 {
        return None;
    }
    st.steps -= 1;
    let node = &prog.nodes[term as usize];
    let next = node.next;
    if node.kind == K_GROUP {
        if node.min == 1 && node.max == 1 {
            let saved_limit = st.limit;
            let mut try_limit = saved_limit;
            loop {
                st.limit = try_limit;
                let gm = match_group_once(prog, node, line, pos, caps, st, depth);
                st.limit = saved_limit;
                let (end, c2) = match gm {
                    Some(v) => v,
                    None => return None,
                };
                if let Some(r) = match_chain(prog, next, line, end, c2, st, depth + 1) {
                    return Some(r);
                }
                if end <= pos {
                    return None;
                }
                try_limit = end - 1;
            }
        }
        return match_group_quant(prog, node, next, line, pos, caps, st, depth);
    }
    /* Simple atom with min/max (each consuming match advances by 1). */
    let is_anchor = is_boundary_kind(node.kind);
    if is_anchor {
        if node.min >= 1 && simple_match(prog, node, line, pos, &caps, st).is_none() {
            return None;
        }
        return match_chain(prog, next, line, pos, caps, st, depth + 1);
    }
    if node.kind == K_BACKREF {
        let (cs, ce) = match caps.pair(node.group as usize) {
            Some(v) => v,
            None => return None,
        };
        let blen = ce.saturating_sub(cs);
        if blen == 0 {
            if node.min >= 1 && simple_match(prog, node, line, pos, &caps, st).is_none() {
                return None;
            }
            return match_chain(prog, next, line, pos, caps, st, depth + 1);
        }
        let avail = (st.limit.saturating_sub(pos)) / blen;
        let lim = if node.max >= avail as u32 { avail } else { node.max as usize };
        let mut maxcnt = 0usize;
        while maxcnt < lim {
            if simple_match(prog, node, line, pos + maxcnt * blen, &caps, st).is_some() {
                maxcnt += 1;
            } else {
                break;
            }
        }
        if (maxcnt as u32) < node.min {
            return None;
        }
        let mut c = maxcnt;
        loop {
            if (c as u32) >= node.min {
                if let Some(r) = match_chain(prog, next, line, pos + c * blen, caps, st, depth + 1) {
                    return Some(r);
                }
            }
            if c == 0 || (c as u32) <= node.min {
                break;
            }
            c -= 1;
        }
        return None;
    }
    if pos > st.limit {
        return None;
    }
    let mut maxcnt = 0usize;
    let lim = if node.max >= (st.limit - pos) as u32 {
        st.limit - pos
    } else {
        node.max as usize
    };
    while maxcnt < lim {
        if simple_match(prog, node, line, pos + maxcnt, &caps, st).is_some() {
            maxcnt += 1;
        } else {
            break;
        }
    }
    if (maxcnt as u32) < node.min {
        return None;
    }
    let mut c = maxcnt;
    loop {
        if (c as u32) >= node.min {
            if let Some(r) = match_chain(prog, next, line, pos + c, caps, st, depth + 1) {
                return Some(r);
            }
        }
        if c == 0 {
            break;
        }
        c -= 1;
        if (c as u32) < node.min {
            break;
        }
    }
    None
}

fn re_search(
    prog: &ReProg,
    line: &[u8],
    start: usize,
    ic: bool,
    ml: bool,
) -> Option<(usize, usize, Caps)> {
    if !prog.valid {
        return None;
    }
    let mut st = MatchState { steps: 1000000, ic, ml, class_nl: !ml, limit: line.len() };
    let mut s = start;
    while s <= line.len() {
        let mut best: Option<(usize, Caps)> = None;
        let mut ai = prog.top_start as usize;
        let aend = ai + prog.top_len as usize;
        while ai < aend && ai < prog.n_alts as usize {
            let first = prog.alt_first[ai];
            let caps = Caps::unset();
            let r = if first == NONE16 {
                Some((s, caps))
            } else {
                match_chain(prog, first, line, s, caps, &mut st, 0)
            };
            if let Some((end, c)) = r {
                let take = match best {
                    None => true,
                    Some((be, _)) => end > be,
                };
                if take {
                    best = Some((end, c));
                }
            }
            ai += 1;
        }
        if let Some((end, mut c)) = best {
            c.sp[0] = s as u32;
            c.sp[1] = end as u32;
            return Some((s, end, c));
        }
        s += 1;
    }
    None
}

/* Shared BRE matcher for other shell builtins (`nl pBRE`). */
pub(super) fn re_is_match(prog: &ReProg, line: &[u8]) -> bool {
    re_search(prog, line, 0, false, false).is_some()
}

/* Leftmost match anywhere in the line; `awk match()` reuses the same
 * backtracking engine as grep/sed and only needs the byte range. */
pub(super) fn re_find(prog: &ReProg, line: &[u8]) -> Option<(usize, usize)> {
    re_search(prog, line, 0, false, false).map(|(s, e, _)| (s, e))
}

/* Match anchored at one exact offset; used by `tac -r` which scans
 * backwards for the rightmost match start (GNU tac semantics). */
pub(super) fn re_match_at(
    prog: &ReProg,
    line: &[u8],
    s: usize,
    ic: bool,
    ml: bool,
    class_nl: bool,
) -> Option<usize> {
    if !prog.valid || s > line.len() {
        return None;
    }
    let mut st = MatchState { steps: 1000000, ic, ml, class_nl, limit: line.len() };
    let mut best: Option<usize> = None;
    let mut ai = prog.top_start as usize;
    let aend = ai + prog.top_len as usize;
    while ai < aend && ai < prog.n_alts as usize {
        let first = prog.alt_first[ai];
        let caps = Caps::unset();
        let r = if first == NONE16 {
            Some((s, caps))
        } else {
            match_chain(prog, first, line, s, caps, &mut st, 0)
        };
        if let Some((end, _)) = r {
            if best.map_or(true, |be| end > be) {
                best = Some(end);
            }
        }
        ai += 1;
    }
    best
}

pub(super) fn re_has_groups(prog: &ReProg) -> bool {
    prog.ngroups > 0
}

/* Anchored match at offset zero returning the first capture group (or the
 * whole match when the pattern has no group). Used by `expr STR : RE`. */
pub(super) fn re_capture_at(prog: &ReProg, line: &[u8]) -> Option<(usize, usize)> {
    let (s, e, caps) = re_search(prog, line, 0, false, false)?;
    if s != 0 {
        return None;
    }
    if prog.ngroups > 0 {
        Some(caps.pair(1).unwrap_or((0, 0)))
    } else {
        Some((s, e))
    }
}

/* ---- script model ------------------------------------------------------ */

#[derive(Clone, Copy)]
struct Addr {
    kind: u8,
    num: u32,
    re: u8,
    ic: bool,
    ml: bool,
    step: u32,
}

impl Addr {
    fn none() -> Addr {
        Addr { kind: A_NONE, num: 0, re: 0, ic: false, ml: false, step: 0 }
    }
}

#[derive(Clone, Copy)]
struct SedCmd {
    kind: u8,
    a1: Addr,
    a2: Addr,
    neg: bool,
    posix: bool,
    re: u8,
    flags: u8, /* bit0 g, bit1 p, bit2 i, bit3 e, bit4 M, bit5 w file */
    nth: u16,
    repl_off: u16,
    repl_len: u16,
    text_off: u16,
    text_len: u16,
    map_idx: u8,
    label_off: u16,
    label_len: u16,
    target: u16,
    depth: u8,
    w_idx: u8,
    exit_code: u8,
    line_len: u32,
}

impl SedCmd {
    fn none() -> SedCmd {
        SedCmd {
            kind: 0,
            a1: Addr::none(),
            a2: Addr::none(),
            neg: false,
            posix: false,
            re: 0,
            flags: 0,
            nth: 0,
            repl_off: 0,
            repl_len: 0,
            text_off: 0,
            text_len: 0,
            map_idx: 0,
            label_off: 0,
            label_len: 0,
            target: NONE16,
            depth: 0,
            w_idx: 0xFF,
            exit_code: 0,
            line_len: u32::MAX,
        }
    }
}

struct Script {
    cmds: [SedCmd; MAX_CMDS],
    ncmd: usize,
}

impl Script {
    fn new() -> Script {
        Script { cmds: [SedCmd::none(); MAX_CMDS], ncmd: 0 }
    }
}

fn parse_line_len(arg: &[u8]) -> u32 {
    let mut i = 0usize;
    let mut neg = false;
    if i < arg.len() && (arg[i] == b'-' || arg[i] == b'+') {
        neg = arg[i] == b'-';
        i += 1;
    }
    let mut v: u64 = 0;
    while i < arg.len() && arg[i].is_ascii_digit() {
        v = v.saturating_mul(10).saturating_add((arg[i] - b'0') as u64);
        if v > u32::MAX as u64 {
            v = u32::MAX as u64;
        }
        i += 1;
    }
    if neg {
        0
    } else {
        v as u32
    }
}

fn version_too_new(tok: &[u8]) -> bool {
    /* GNU sed compares the `v' argument to its own version with
       strverscmp().  Match the observed glibc ordering for the current
       "4.8" baseline: numeric runs compare by value unless the candidate
       begins with a leading zero (fractional ordering), and any suffix
       after the baseline makes the candidate newer. */
    if tok.is_empty() {
        return false;
    }
    let base = b"4.8";
    let mut ti = 0usize;
    let mut bi = 0usize;
    while bi < base.len() {
        if ti >= tok.len() {
            return false;
        }
        let tc = tok[ti];
        let bc = base[bi];
        if tc.is_ascii_digit() && bc.is_ascii_digit() {
            if tc == b'0' {
                /* Leading zero: strverscmp orders this as a fraction. */
                if b'0' < bc {
                    return false;
                }
                if b'0' > bc {
                    return true;
                }
                ti += 1;
                bi += 1;
                continue;
            }
            let mut tv: u64 = 0;
            while ti < tok.len() && tok[ti].is_ascii_digit() {
                tv = tv.saturating_mul(10).saturating_add((tok[ti] - b'0') as u64);
                ti += 1;
            }
            let mut bv: u64 = 0;
            while bi < base.len() && base[bi].is_ascii_digit() {
                bv = bv * 10 + (base[bi] - b'0') as u64;
                bi += 1;
            }
            if tv < bv {
                return false;
            }
            if tv > bv {
                return true;
            }
            continue;
        }
        if tc < bc {
            return false;
        }
        if tc > bc {
            return true;
        }
        ti += 1;
        bi += 1;
    }
    ti < tok.len()
}

struct ParseCtx<'a> {
    buf: &'a [u8],
    pos: usize,
    extended: bool,
    sandbox: bool,
    posix: bool,
    nre: usize,
    nmaps: usize,
    group_depth: u8,
    script: Script,
    err: bool,
    err_msg: &'static str,
}

impl<'a> ParseCtx<'a> {
    fn skip_blanks_seps(&mut self) {
        while self.pos < self.buf.len() {
            let b = self.buf[self.pos];
            if b == b' ' || b == b'\t' || b == b'\r' || b == b';' || b == b'\n' {
                self.pos += 1;
            } else {
                break;
            }
        }
    }

    fn fail(&mut self, msg: &'static str) -> bool {
        self.err = true;
        self.err_msg = msg;
        false
    }

    fn alloc_re(&mut self, pat: &[u8]) -> Option<u8> {
        if self.nre >= MAX_RE {
            self.fail("too many regular expressions");
            return None;
        }
        let idx = self.nre;
        if let Err(msg) = compile_re(pat, self.extended, self.posix, re_ptr(idx)) {
            self.fail(msg);
            return None;
        }
        self.nre += 1;
        Some(idx as u8)
    }

    /* Read up to an unescaped delimiter; strip escapes of the delimiter.
       Returns (raw_start, raw_len, pattern_decoded_len) using a scratch buffer. */
    fn read_reg_segment(&mut self, delim: u8, scratch: &mut [u8], msg: &'static str) -> Option<(usize, usize, usize)> {
        let start = self.pos;
        let mut sn = 0usize;
        while self.pos < self.buf.len() {
            let b = self.buf[self.pos];
            if b == delim {
                let raw_len = self.pos - start;
                self.pos += 1;
                return Some((start, raw_len, sn));
            }
            if b == b'\n' {
                self.fail(msg);
                return None;
            }
            if b == b'\\' && self.pos + 1 < self.buf.len() {
                let c = self.buf[self.pos + 1];
                if c == delim {
                    if sn >= scratch.len() {
                        self.fail("regular expression too long");
                        return None;
                    }
                    scratch[sn] = delim;
                    sn += 1;
                    self.pos += 2;
                    continue;
                }
                if sn + 2 > scratch.len() {
                    self.fail("regular expression too long");
                    return None;
                }
                scratch[sn] = b'\\';
                scratch[sn + 1] = c;
                sn += 2;
                self.pos += 2;
                continue;
            }
            if sn >= scratch.len() {
                self.fail("regular expression too long");
                return None;
            }
            scratch[sn] = b;
            sn += 1;
            self.pos += 1;
        }
        self.fail("unterminated command");
        None
    }

    /* Read replacement text raw until unescaped delimiter. */
    fn read_repl_segment(&mut self, delim: u8) -> Option<(usize, usize)> {
        let start = self.pos;
        while self.pos < self.buf.len() {
            let b = self.buf[self.pos];
            if b == delim {
                let len = self.pos - start;
                self.pos += 1;
                return Some((start, len));
            }
            if b == b'\n' {
                self.fail("unterminated `s' command");
                return None;
            }
            if b == b'\\' && self.pos + 1 < self.buf.len() {
                self.pos += 2;
            } else {
                self.pos += 1;
            }
        }
        self.fail("unterminated command");
        None
    }

    fn parse_addr(&mut self, allow_rel: bool) -> Option<Addr> {
        while self.pos < self.buf.len() && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t') {
            self.pos += 1;
        }
        if self.pos >= self.buf.len() {
            return None;
        }
        let b = self.buf[self.pos];
        if allow_rel && (b == b'+' || b == b'~') {
            if self.posix {
                self.fail("unexpected `,'");
                return None;
            }
            self.pos += 1;
            let mut n: u32 = 0;
            while self.pos < self.buf.len() && self.buf[self.pos].is_ascii_digit() {
                n = n.saturating_mul(10).saturating_add((self.buf[self.pos] - b'0') as u32);
                self.pos += 1;
            }
            let kind = if b == b'+' { A_REL_PLUS } else { A_REL_TILDE };
            return Some(Addr { kind, num: n, re: 0, ic: false, ml: false, step: 0 });
        }
        if b.is_ascii_digit() {
            let mut v: u32 = 0;
            while self.pos < self.buf.len() && self.buf[self.pos].is_ascii_digit() {
                v = v.saturating_mul(10).saturating_add((self.buf[self.pos] - b'0') as u32);
                self.pos += 1;
            }
            if !self.posix && self.pos < self.buf.len() && self.buf[self.pos] == b'~' {
                self.pos += 1;
                let mut st: u32 = 0;
                while self.pos < self.buf.len() && self.buf[self.pos].is_ascii_digit() {
                    st = st.saturating_mul(10).saturating_add((self.buf[self.pos] - b'0') as u32);
                    self.pos += 1;
                }
                return Some(Addr { kind: A_STEP, num: v, re: 0, ic: false, ml: false, step: st });
            }
            return Some(Addr { kind: A_LINE, num: v, re: 0, ic: false, ml: false, step: 0 });
        }
        if b == b'$' {
            self.pos += 1;
            return Some(Addr { kind: A_LAST, num: 0, re: 0, ic: false, ml: false, step: 0 });
        }
        if b == b'/' {
            self.pos += 1;
            return self.parse_regex_addr(b'/');
        }
        if b == b'\\' && self.pos + 1 < self.buf.len() {
            let delim = self.buf[self.pos + 1];
            if delim == b'\\' || delim == b'\n' || delim == b'\r' {
                self.fail("invalid regular expression");
                return None;
            }
            self.pos += 2;
            return self.parse_regex_addr(delim);
        }
        None
    }

    fn parse_regex_addr(&mut self, delim: u8) -> Option<Addr> {
        let mut pat = [0u8; 512];
        let (raw_s, raw_l, plen) = self.read_reg_segment(delim, &mut pat, "unterminated address regex")?;
        let _ = (raw_s, raw_l);
        let empty_pat = plen == 0;
        let mut ic = false;
        let mut ml = false;
        let mut any = false;
        if !self.posix {
            let save = self.pos;
            loop {
                while self.pos < self.buf.len()
                    && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                {
                    self.pos += 1;
                }
                if self.pos < self.buf.len() && self.buf[self.pos] == b'I' {
                    ic = true;
                    any = true;
                    self.pos += 1;
                } else if self.pos < self.buf.len() && self.buf[self.pos] == b'M' {
                    ml = true;
                    any = true;
                    self.pos += 1;
                } else {
                    break;
                }
            }
            if !any {
                self.pos = save;
            }
        }
        if empty_pat && any {
            self.fail("cannot specify modifiers on empty regexp");
            return None;
        }
        let re = if empty_pat {
            EMPTY_RE
        } else {
            match self.alloc_re(&pat[..plen]) {
                Some(r) => r,
                None => return None,
            }
        };
        Some(Addr { kind: A_RE, num: 0, re, ic, ml, step: 0 })
    }

    fn parse_text_arg(&mut self) -> Option<(usize, usize, bool)> {
        while self.pos < self.buf.len()
            && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
        {
            self.pos += 1;
        }
        if self.pos >= self.buf.len() || self.buf[self.pos] == b'\n' {
            self.fail("expected \\ after `a', `c' or `i'");
            return None;
        }
        if self.posix && self.buf[self.pos] != b'\\' {
            self.fail("expected \\ after `a', `c' or `i'");
            return None;
        }
        let mut no_text = false;
        if self.buf[self.pos] == b'\\' {
            self.pos += 1;
            if self.pos >= self.buf.len() {
                if self.posix {
                    self.fail("incomplete command");
                    return None;
                }
                no_text = true;
            } else if self.buf[self.pos] == b'\n' {
                self.pos += 1;
            }
        }
        let start = self.pos;
        while self.pos < self.buf.len() && self.buf[self.pos] != b'\n' {
            if self.buf[self.pos] == b'\\' && self.pos + 1 < self.buf.len() {
                self.pos += 2;
            } else {
                self.pos += 1;
            }
        }
        Some((start, self.pos - start, no_text))
    }

    fn decode_y(&self, raw: &[u8], delim: u8, out: &mut [u8; 256]) -> Option<usize> {
        let mut n = 0usize;
        let mut i = 0usize;
        while i < raw.len() {
            let b = raw[i];
            if b == b'\\' && i + 1 < raw.len() {
                let c = raw[i + 1];
                if c == delim {
                    out[n] = delim;
                    i += 2;
                } else {
                    match gnu_escape(raw, i + 1) {
                        Some((v, adv)) => {
                            out[n] = v;
                            i += 1 + adv;
                        }
                        None => {
                            out[n] = c;
                            i += 2;
                        }
                    }
                }
            } else {
                out[n] = b;
                i += 1;
            }
            n += 1;
            if n > 255 {
                return None;
            }
        }
        Some(n)
    }

    fn parse_all(&mut self) -> bool {
        while self.pos < self.buf.len() {
            self.skip_blanks_seps();
            if self.pos >= self.buf.len() {
                break;
            }
            if self.buf[self.pos] == b'#' {
                while self.pos < self.buf.len() && self.buf[self.pos] != b'\n' {
                    self.pos += 1;
                }
                continue;
            }
            if self.script.ncmd >= MAX_CMDS {
                self.fail("too many sed commands");
                return false;
            }
            let mut cmd = SedCmd::none();
            cmd.posix = self.posix;
            let a1 = self.parse_addr(false);
            if self.err {
                return false;
            }
            if let Some(a) = a1 {
                cmd.a1 = a;
                if a.kind == A_STEP && a.num == 0 && a.step == 0 {
                    self.fail("invalid line address 0");
                    return false;
                }
                let zero_first = a.kind == A_LINE && a.num == 0;
                if self.posix && zero_first {
                    self.fail("invalid line address 0");
                    return false;
                }
                while self.pos < self.buf.len() && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t') {
                    self.pos += 1;
                }
                if self.pos < self.buf.len() && self.buf[self.pos] == b',' {
                    self.pos += 1;
                    match self.parse_addr(true) {
                        Some(a2) => {
                            let bad_zero = zero_first && a2.kind != A_RE;
                            if bad_zero {
                                self.fail("invalid line address 0");
                                return false;
                            }
                            cmd.a2 = a2;
                        }
                        None => {
                            if !self.err {
                                self.fail("missing second address");
                            }
                            return false;
                        }
                    }
                } else if zero_first {
                    self.fail("invalid line address 0");
                    return false;
                }
            }
            if a1.is_none() && self.pos < self.buf.len()
                && (self.buf[self.pos] == b'+' || self.buf[self.pos] == b'~')
            {
                self.fail("invalid usage of +N or ~N as first address");
                return false;
            }
            while self.pos < self.buf.len() && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t') {
                self.pos += 1;
            }
            if self.pos < self.buf.len() && self.buf[self.pos] == b'!' {
                cmd.neg = true;
                self.pos += 1;
                while self.pos < self.buf.len() && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t') {
                    self.pos += 1;
                }
            }
            if self.pos >= self.buf.len() {
                self.fail("missing command");
                return false;
            }
            let c = self.buf[self.pos];
            self.pos += 1;
            if self.posix
                && (c == b'Q' || c == b'T' || c == b'F' || c == b'W'
                    || c == b'R' || c == b'z' || c == b'e' || c == b'v')
            {
                self.fail("unsupported command");
                return false;
            }
            cmd.depth = self.group_depth;
            match c {
                b':' | b'b' | b't' | b'T' => {
                    cmd.kind = if c == b':' {
                        C_LABEL
                    } else if c == b'b' {
                        C_BRANCH
                    } else if c == b't' {
                        C_BRANCH_T
                    } else {
                        C_BRANCH_T_NOT
                    };
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    let start = self.pos;
                    while self.pos < self.buf.len()
                        && self.buf[self.pos] != b';'
                        && self.buf[self.pos] != b'\n'
                        && self.buf[self.pos] != b'}'
                        && self.buf[self.pos] != b' '
                        && self.buf[self.pos] != b'\t'
                        && self.buf[self.pos] != b'\r'
                    {
                        self.pos += 1;
                    }
                    let mut end = self.pos;
                    while end > start
                        && (self.buf[end - 1] == b' ' || self.buf[end - 1] == b'\t')
                    {
                        end -= 1;
                    }
                    if c == b':' && end == start {
                        self.fail("missing label");
                        return false;
                    }
                    if start > u16::MAX as usize || end - start > u16::MAX as usize {
                        self.fail("label too long");
                        return false;
                    }
                    if c == b':' && (cmd.a1.kind != A_NONE || cmd.a2.kind != A_NONE) {
                        self.fail(": doesn't want any addresses");
                        return false;
                    }
                    cmd.label_off = start as u16;
                    cmd.label_len = (end - start) as u16;
                }
                b'{' => {
                    cmd.kind = C_BLOCK_OPEN;
                    self.group_depth += 1;
                }
                b'}' => {
                    if cmd.a1.kind != A_NONE || cmd.neg {
                        self.fail("`}' doesn't want any addresses");
                        return false;
                    }
                    if self.group_depth == 0 {
                        self.fail("unexpected `}'");
                        return false;
                    }
                    self.group_depth -= 1;
                    cmd.kind = C_BLOCK_CLOSE;
                }
                b'r' | b'w' | b'R' | b'W' => {
                    if self.sandbox {
                        self.fail("e/r/w commands disabled in sandbox mode");
                        return false;
                    }
                    cmd.kind = if c == b'r' {
                        C_READ
                    } else if c == b'w' {
                        C_WRITE
                    } else if c == b'R' {
                        C_READ_LINE
                    } else {
                        C_WRITE_FIRST
                    };
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    let start = self.pos;
                    while self.pos < self.buf.len() && self.buf[self.pos] != b'\n' {
                        self.pos += 1;
                    }
                    let mut end = self.pos;
                    while end > start
                        && (self.buf[end - 1] == b' '
                            || self.buf[end - 1] == b'\t'
                            || self.buf[end - 1] == b'\r')
                    {
                        end -= 1;
                    }
                    if end == start {
                        self.fail("missing filename in r/R/w/W commands");
                        return false;
                    }
                    cmd.text_off = start as u16;
                    cmd.text_len = (end - start) as u16;
                }
                b'e' => {
                    if self.sandbox {
                        self.fail("e/r/w commands disabled in sandbox mode");
                        return false;
                    }
                    cmd.kind = C_EXEC;
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    let start = self.pos;
                    while self.pos < self.buf.len() && self.buf[self.pos] != b'\n' {
                        self.pos += 1;
                    }
                    let mut end = self.pos;
                    while end > start
                        && (self.buf[end - 1] == b' '
                            || self.buf[end - 1] == b'\t'
                            || self.buf[end - 1] == b'\r')
                    {
                        end -= 1;
                    }
                    if end - start > u16::MAX as usize {
                        self.fail("command too long");
                        return false;
                    }
                    cmd.text_off = start as u16;
                    cmd.text_len = (end - start) as u16;
                }
                b'l' => {
                    cmd.kind = C_LIST;
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    if !self.posix {
                        let start = self.pos;
                        let mut w: u64 = 0;
                        while self.pos < self.buf.len() && self.buf[self.pos].is_ascii_digit() {
                            w = w.saturating_mul(10).saturating_add((self.buf[self.pos] - b'0') as u64);
                            if w > u32::MAX as u64 {
                                w = u32::MAX as u64;
                            }
                            self.pos += 1;
                        }
                        if self.pos > start {
                            cmd.line_len = w as u32;
                        }
                    }
                }
                b'v' => {
                    cmd.kind = C_VERSION;
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    let start = self.pos;
                    while self.pos < self.buf.len()
                        && self.buf[self.pos] != b';'
                        && self.buf[self.pos] != b'\n'
                        && self.buf[self.pos] != b' '
                        && self.buf[self.pos] != b'\t'
                        && self.buf[self.pos] != b'\r'
                        && self.buf[self.pos] != b'#'
                    {
                        self.pos += 1;
                    }
                    if version_too_new(&self.buf[start..self.pos]) {
                        self.fail("expected newer version of sed");
                        return false;
                    }
                }
                b'z' => cmd.kind = C_ZAP,
                b'F' => cmd.kind = C_FILENAME,
                b'p' => cmd.kind = C_PRINT,
                b'P' => cmd.kind = C_PRINT_FIRST,
                b'D' => cmd.kind = C_DELETE_FIRST,
                b'n' => cmd.kind = C_NEXT,
                b'N' => cmd.kind = C_APPEND_NEXT,
                b'd' => cmd.kind = C_DELETE,
                b'q' | b'Q' => {
                    if cmd.a2.kind != A_NONE {
                        self.fail("command only uses one address");
                        return false;
                    }
                    cmd.kind = if c == b'q' { C_QUIT } else { C_QUITS };
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    let mut code: u32 = 0;
                    while self.pos < self.buf.len() && self.buf[self.pos].is_ascii_digit() {
                        code = (code * 10 + (self.buf[self.pos] - b'0') as u32) & 255;
                        self.pos += 1;
                    }
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    if self.pos < self.buf.len() {
                        let d = self.buf[self.pos];
                        if d != b';' && d != b'\n' && d != b'\r' && d != b'#' && d != b'}' {
                            self.fail("extra characters after command");
                            return false;
                        }
                    }
                    cmd.exit_code = code as u8;
                }
                b'=' => cmd.kind = C_NUM,
                b'h' => cmd.kind = C_HOLD,
                b'H' => cmd.kind = C_HOLD_APPEND,
                b'g' => cmd.kind = C_GET_HOLD,
                b'G' => cmd.kind = C_GET_HOLD_APPEND,
                b'x' => cmd.kind = C_EXCHANGE,
                b'a' | b'i' | b'c' => {
                    cmd.kind = if c == b'a' {
                        C_APPEND
                    } else if c == b'i' {
                        C_INSERT
                    } else {
                        C_CHANGE
                    };
                    let (so, sl, no_text) = match self.parse_text_arg() {
                        Some(v) => v,
                        None => return false,
                    };
                    if so > u16::MAX as usize || sl > u16::MAX as usize {
                        self.fail("text too long");
                        return false;
                    }
                    cmd.text_off = so as u16;
                    cmd.text_len = sl as u16;
                    if no_text {
                        cmd.flags |= 128;
                    }
                }
                b's' => {
                    cmd.kind = C_SUB;
                    if self.pos >= self.buf.len() {
                        self.fail("unterminated `s' command");
                        return false;
                    }
                    let delim = self.buf[self.pos];
                    if delim == b'\\' || delim == b'\n' {
                        self.fail("unterminated `s' command");
                        return false;
                    }
                    self.pos += 1;
                    let mut pat = [0u8; 512];
                    let (_, _, plen) = match self.read_reg_segment(delim, &mut pat, "unterminated `s' command") {
                        Some(v) => v,
                        None => return false,
                    };
                    let (roff, rlen) = match self.read_repl_segment(delim) {
                        Some(v) => v,
                        None => return false,
                    };
                    let empty_pat = plen == 0;
                    let re = if empty_pat {
                        0
                    } else {
                        match self.alloc_re(&pat[..plen]) {
                            Some(r) => r,
                            None => return false,
                        }
                    };
                    let mut ri = 0usize;
                    while ri < rlen && !empty_pat {
                        if self.buf[roff + ri] == b'\\' && ri + 1 < rlen {
                            let rc = self.buf[roff + ri + 1];
                            if rc >= b'1' && rc <= b'9' {
                                let g = (rc - b'0') as usize;
                                let ng = unsafe { (*re_ptr(re as usize)).ngroups as usize };
                                if g > ng {
                                    return self.fail(INVALID_RHS_REF[g]);
                                }
                            }
                            ri += 2;
                        } else {
                            ri += 1;
                        }
                    }
                    if roff > u16::MAX as usize || rlen > u16::MAX as usize {
                        self.fail("replacement too long");
                        return false;
                    }
                    cmd.repl_off = roff as u16;
                    cmd.repl_len = rlen as u16;
                    let mut nth: u32 = 0;
                    let mut seen_nth = false;
                    while self.pos < self.buf.len() {
                        let f = self.buf[self.pos];
                        if f == b' ' || f == b'\t' {
                            self.pos += 1;
                            continue;
                        }
                        if f == b';' || f == b'\n' || f == b'}' {
                            break;
                        }
                        if f == b'#' {
                            while self.pos < self.buf.len() && self.buf[self.pos] != b'\n' {
                                self.pos += 1;
                            }
                            break;
                        }
                        self.pos += 1;
                        match f {
                            b'g' => {
                                if (cmd.flags & 1) != 0 {
                                    self.fail("multiple `g' options to `s' command");
                                    return false;
                                }
                                cmd.flags |= 1;
                            }
                            b'p' => {
                                if (cmd.flags & 2) != 0 {
                                    self.fail("multiple `p' options to `s' command");
                                    return false;
                                }
                                if (cmd.flags & 8) != 0 {
                                    /* p after e: print after shell evaluation. */
                                    cmd.flags |= 64;
                                }
                                cmd.flags |= 2;
                            }
                            b'i' | b'I' => {
                                if self.posix {
                                    self.fail("unknown option to `s'");
                                    return false;
                                }
                                cmd.flags |= 4;
                            }
                            b'm' | b'M' => {
                                if self.posix {
                                    self.fail("unknown option to `s'");
                                    return false;
                                }
                                cmd.flags |= 16;
                            }
                            b'e' => {
                                if self.posix {
                                    self.fail("unknown option to `s'");
                                    return false;
                                }
                                if self.sandbox {
                                    self.fail("e/r/w commands disabled in sandbox mode");
                                    return false;
                                }
                                cmd.flags |= 8;
                            }
                            b'w' => {
                                if self.sandbox {
                                    self.fail("e/r/w commands disabled in sandbox mode");
                                    return false;
                                }
                                cmd.flags |= 32;
                                while self.pos < self.buf.len()
                                    && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                                {
                                    self.pos += 1;
                                }
                                let start = self.pos;
                                while self.pos < self.buf.len() && self.buf[self.pos] != b'\n' {
                                    self.pos += 1;
                                }
                                if self.pos == start {
                                    self.fail("missing filename in r/R/w/W commands");
                                    return false;
                                }
                                if start > u16::MAX as usize || self.pos - start > u16::MAX as usize {
                                    self.fail("filename too long");
                                    return false;
                                }
                                cmd.text_off = start as u16;
                                cmd.text_len = (self.pos - start) as u16;
                            }
                            b'0'..=b'9' => {
                                if seen_nth {
                                    self.fail("multiple number options to `s' command");
                                    return false;
                                }
                                seen_nth = true;
                                nth = (f - b'0') as u32;
                                while self.pos < self.buf.len()
                                    && self.buf[self.pos].is_ascii_digit()
                                {
                                    nth = nth.saturating_mul(10).saturating_add((self.buf[self.pos] - b'0') as u32);
                                    self.pos += 1;
                                }
                                if nth == 0 {
                                    self.fail("number option to `s' command may not be zero");
                                    return false;
                                }
                                if nth > 65535 {
                                    nth = 65535;
                                }
                            }
                            _ => {
                                self.fail("unknown option to `s'");
                                return false;
                            }
                        }
                    }
                    cmd.nth = nth as u16;
                    if empty_pat {
                        if (cmd.flags & (4 | 16)) != 0 {
                            self.fail("cannot specify modifiers on empty regexp");
                            return false;
                        }
                        cmd.re = EMPTY_RE;
                    } else {
                        cmd.re = re;
                    }
                }
                b'y' => {
                    cmd.kind = C_TRANS;
                    if self.pos >= self.buf.len() {
                        self.fail("unterminated `y' command");
                        return false;
                    }
                    let delim = self.buf[self.pos];
                    if delim == b'\\' || delim == b'\n' {
                        self.fail("unterminated `y' command");
                        return false;
                    }
                    self.pos += 1;
                    let s_start = self.pos;
                    let mut src_raw_end = 0usize;
                    while self.pos < self.buf.len() {
                        let b = self.buf[self.pos];
                        if b == delim {
                            src_raw_end = self.pos;
                            self.pos += 1;
                            break;
                        }
                        if b == b'\n' {
                            self.fail("unterminated `y' command");
                            return false;
                        }
                        if b == b'\\' && self.pos + 1 < self.buf.len() {
                            self.pos += 2;
                        } else {
                            self.pos += 1;
                        }
                    }
                    if src_raw_end == 0 && (self.pos == 0 || self.buf[self.pos - 1] != delim) {
                        self.fail("unterminated `y' command");
                        return false;
                    }
                    let d_start = self.pos;
                    let mut dst_raw_end = 0usize;
                    while self.pos < self.buf.len() {
                        let b = self.buf[self.pos];
                        if b == delim {
                            dst_raw_end = self.pos;
                            self.pos += 1;
                            break;
                        }
                        if b == b'\n' {
                            self.fail("unterminated `y' command");
                            return false;
                        }
                        if b == b'\\' && self.pos + 1 < self.buf.len() {
                            self.pos += 2;
                        } else {
                            self.pos += 1;
                        }
                    }
                    if dst_raw_end == 0 && self.buf[self.pos - 1] != delim {
                        self.fail("unterminated `y' command");
                        return false;
                    }
                    while self.pos < self.buf.len()
                        && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                    {
                        self.pos += 1;
                    }
                    if self.pos < self.buf.len() {
                        let d = self.buf[self.pos];
                        if d != b';' && d != b'\n' && d != b'#' && d != b'}' {
                            self.fail("extra characters after command");
                            return false;
                        }
                    }
                    let mut sb = [0u8; 256];
                    let mut db = [0u8; 256];
                    let sn = self.decode_y(&self.buf[s_start..src_raw_end], delim, &mut sb);
                    let dn = self.decode_y(&self.buf[d_start..dst_raw_end], delim, &mut db);
                    let sn = match sn {
                        Some(v) => v,
                        None => {
                            self.fail("y source too long");
                            return false;
                        }
                    };
                    let dn = match dn {
                        Some(v) => v,
                        None => {
                            self.fail("y target too long");
                            return false;
                        }
                    };
                    if sn != dn {
                        self.fail("strings for `y' command are different lengths");
                        return false;
                    }
                    if self.nmaps >= MAX_MAPS {
                        self.fail("too many y commands");
                        return false;
                    }
                    let mi = self.nmaps;
                    self.nmaps += 1;
                    let mp = map_ptr(mi);
                    let mut k = 0usize;
                    while k < 256 {
                        unsafe {
                            *mp.add(k) = k as u8;
                        }
                        k += 1;
                    }
                    k = 0;
                    while k < sn {
                        unsafe {
                            *mp.add(sb[k] as usize) = db[k];
                        }
                        k += 1;
                    }
                    cmd.map_idx = mi as u8;
                }
                _ => {
                    self.err = true;
                    self.err_msg = "unsupported command";
                    return false;
                }
            }
            self.script.cmds[self.script.ncmd] = cmd;
            self.script.ncmd += 1;
            if c != b'{' && c != b'v' && c != b':' && c != b'b' && c != b't' && c != b'T' {
                while self.pos < self.buf.len()
                    && (self.buf[self.pos] == b' ' || self.buf[self.pos] == b'\t')
                {
                    self.pos += 1;
                }
                if self.pos < self.buf.len() {
                    let d = self.buf[self.pos];
                    if d != b';' && d != b'\n' && d != b'\r' && d != b'#' && d != b'}' {
                        self.fail("extra characters after command");
                        return false;
                    }
                }
            }
        }
        if self.group_depth != 0 {
            self.fail("unmatched `{'");
            return false;
        }
        true
    }
}

fn label_bytes(c: &SedCmd) -> &'static [u8] {
    unsafe {
        core::slice::from_raw_parts(
            script_ptr().add(c.label_off as usize),
            c.label_len as usize,
        )
    }
}

fn resolve_labels(script: &mut Script, out: &mut dyn Sink) -> bool {
    let mut j = 0usize;
    while j < script.ncmd {
        let c = script.cmds[j];
        if c.kind == C_BRANCH || c.kind == C_BRANCH_T || c.kind == C_BRANCH_T_NOT {
            if c.label_len == 0 {
                script.cmds[j].target = script.ncmd as u16;
            } else {
                let name = label_bytes(&c);
                let mut found: Option<usize> = None;
                let mut i = 0usize;
                while i < script.ncmd {
                    let d = script.cmds[i];
                    if d.kind == C_LABEL {
                        let cand = label_bytes(&d);
                        if cand.len() == name.len() && cand == name {
                            found = Some(i);
                            break;
                        }
                    }
                    i += 1;
                }
                match found {
                    Some(i) => script.cmds[j].target = i as u16,
                    None => {
                        puts(out, "sed: can't find label for jump to `");
                        putb(out, name);
                        puts(out, "'\n");
                        return false;
                    }
                }
            }
        }
        j += 1;
    }
    true
}

/* ---- input loading ----------------------------------------------------- */

#[derive(Clone, Copy)]
struct Loaded {
    nlines: usize,
    rc: i32,
}

fn load_input(
    shell: &mut Shell,
    cmd: &ShellCmd,
    operands: &[usize],
    stdin: &mut Stdin,
    term: u8,
    out: &mut dyn Sink,
    no_stdin: bool,
) -> Result<Loaded, i32> {
    let mut dlen = 0usize;
    let mut nlines = 0usize;
    let mut rc = 0i32;
    let mut overflow = false;

    let mut oi = 0usize;
    let single_stdin = operands.is_empty();
    loop {
        if !single_stdin && oi >= operands.len() {
            break;
        }
        let name: &[u8] = if single_stdin { b"-" } else { cmd.argv[operands[oi]] };
        oi += 1;
        let from_stdin = !no_stdin && name == b"-";
        let src: u16 = if single_stdin { NONE16 } else { operands[oi - 1] as u16 };
        let mut fd: Option<u64> = None;
        if !from_stdin {
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(name, &mut abs);
            if an == 0 {
                puts(out, "sed: can't read ");
                putb(out, name);
                puts(out, ": Invalid argument\n");
                rc = 2;
                continue;
            }
            let ap = to_str(&abs[..an]);
            match fs::stat(ap) {
                None => {
                    puts(out, "sed: can't read ");
                    putb(out, name);
                    puts(out, ": No such file or directory\n");
                    rc = 2;
                    continue;
                }
                Some(v) if v.mode == fs::MODE_DIR => {
                    puts(out, "sed: read error on ");
                    putb(out, name);
                    puts(out, ": Is a directory\n");
                    return Err(4);
                }
                Some(_) => {}
            }
            match fs::open(ap, false) {
                Some(d) => fd = Some(d),
                None => {
                    puts(out, "sed: can't read ");
                    putb(out, name);
                    puts(out, ": Permission denied\n");
                    rc = 2;
                    continue;
                }
            }
        }
        let mut cur_off = dlen;
        let mut cur_len = 0usize;
        let mut has_any = false;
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
                    puts(out, "sed: read error\n");
                    return Err(4);
                }
                r as usize
            };
            if n == 0 {
                break;
            }
            has_any = true;
            let mut k = 0usize;
            while k < n {
                let b = buf[k];
                k += 1;
                if b == term {
                    if nlines >= MAX_LINES || dlen >= INPUT_MAX {
                        overflow = true;
                    } else {
                        set_line(nlines, SedLine { off: cur_off as u32, len: cur_len as u32, nl: true, src });
                        nlines += 1;
                    }
                    cur_off = dlen;
                    cur_len = 0;
                } else if !overflow {
                    if dlen >= INPUT_MAX {
                        overflow = true;
                    } else {
                        unsafe {
                            *data_ptr().add(dlen) = b;
                        }
                        dlen += 1;
                        cur_len += 1;
                    }
                }
            }
        }
        if let Some(d) = fd {
            fs::close(d);
        }
        if cur_len > 0 || (has_any && cur_off < dlen) {
            if nlines >= MAX_LINES || dlen + cur_len > INPUT_MAX {
                overflow = true;
            } else {
                set_line(nlines, SedLine { off: cur_off as u32, len: cur_len as u32, nl: false, src });
                nlines += 1;
            }
        }
        if single_stdin {
            break;
        }
    }
    if overflow {
        puts(out, "sed: input too large (limit 98304 bytes or 2048 lines)\n");
        return Err(1);
    }
    /* sed inserts a newline between files when an earlier file lacked one. */
    let mut i = 0usize;
    while i + 1 < nlines {
        let mut r = get_line(i);
        if !r.nl {
            r.nl = true;
            set_line(i, r);
        }
        i += 1;
    }
    Ok(Loaded { nlines, rc })
}

/* ---- substitution and execution --------------------------------------- */

struct RunCtx {
    no_auto: bool,
    term: u8,
    lineno: usize,
    is_last: bool,
    nl: bool,
    src: u16,
    deleted: bool,
    quit: bool,
    error: bool,
}

fn append_bytes(dst: *mut u8, len: &mut usize, data: &[u8]) -> bool {
    if *len + data.len() > PAT_MAX {
        return false;
    }
    unsafe {
        core::ptr::copy_nonoverlapping(data.as_ptr(), dst.add(*len), data.len());
    }
    *len += data.len();
    true
}

fn append_repl_chunk(
    dst: *mut u8,
    len: &mut usize,
    data: &[u8],
    mode: &mut u8,
    once: &mut u8,
) -> bool {
    let mut k = 0usize;
    while k < data.len() {
        let mut c = data[k];
        if *mode == 1 {
            c = c.to_ascii_uppercase();
        } else if *mode == 2 {
            c = c.to_ascii_lowercase();
        }
        if *once == 1 {
            c = c.to_ascii_uppercase();
            *once = 0;
        } else if *once == 2 {
            c = c.to_ascii_lowercase();
            *once = 0;
        }
        if !append_bytes(dst, len, &[c]) {
            return false;
        }
        k += 1;
    }
    true
}

fn append_repl(
    dst: *mut u8,
    len: &mut usize,
    repl: &[u8],
    line: &[u8],
    caps: &Caps,
    posix: bool,
) -> bool {
    let mut i = 0usize;
    let mut mode = 0u8;
    let mut once = 0u8;
    while i < repl.len() {
        let b = repl[i];
        if b == b'&' {
            if let Some((ms, me)) = caps.pair(0) {
                if ms <= line.len() && me <= line.len() && ms <= me {
                    if !append_repl_chunk(dst, len, &line[ms..me], &mut mode, &mut once) {
                        return false;
                    }
                }
            }
            i += 1;
        } else if b == b'\\' && i + 1 < repl.len() {
            let code = i + 1;
            let c = repl[code];
            if !posix && c == b'U' {
                mode = 1;
                once = 0;
                i = code + 1;
            } else if !posix && c == b'L' {
                mode = 2;
                once = 0;
                i = code + 1;
            } else if !posix && c == b'u' {
                once = 1;
                i = code + 1;
            } else if !posix && c == b'l' {
                once = 2;
                i = code + 1;
            } else if !posix && c == b'E' {
                mode = 0;
                once = 0;
                i = code + 1;
            } else if c >= b'0' && c <= b'9' {
                i = code + 1;
                let g = (c - b'0') as usize;
                if let Some((s, e)) = caps.pair(g) {
                    if s <= line.len() && e <= line.len() && s <= e {
                        if !append_repl_chunk(dst, len, &line[s..e], &mut mode, &mut once) {
                            return false;
                        }
                    }
                }
            } else {
                let (outb, adv) = match gnu_escape(repl, code) {
                    Some(v) => v,
                    None => (c, 1),
                };
                i = code + adv;
                if !append_repl_chunk(dst, len, &[outb], &mut mode, &mut once) {
                    return false;
                }
            }
        } else {
            if !append_repl_chunk(dst, len, &[b], &mut mode, &mut once) {
                return false;
            }
            i += 1;
        }
    }
    true
}

fn do_substitute(
    prog: &ReProg,
    line: &[u8],
    repl: &[u8],
    cmd: &SedCmd,
    ic: bool,
    ml: bool,
    out_len: &mut usize,
) -> Option<bool> {
    let global = (cmd.flags & 1) != 0;
    let nth = cmd.nth as usize;
    let dst = tmp_ptr();
    let mut olen = 0usize;
    let mut search = 0usize;
    let mut copy_pos = 0usize;
    let mut changed = false;
    let mut occ = 0usize;
    let mut prev_nonempty_end = usize::MAX;
    loop {
        if search > line.len() {
            break;
        }
        let m = re_search(prog, line, search, ic, ml);
        let (ms, me, caps) = match m {
            Some(v) => v,
            None => break,
        };
        if ms == me && ms == prev_nonempty_end {
            prev_nonempty_end = usize::MAX;
            search = ms + 1;
            continue;
        }
        let replace = if nth > 0 {
            occ += 1;
            if global {
                occ >= nth
            } else {
                occ == nth
            }
        } else {
            true
        };
        if olen + (ms - copy_pos) > PAT_MAX {
            return None;
        }
        if ms > copy_pos && !append_bytes(dst, &mut olen, &line[copy_pos..ms]) {
            return None;
        }
        if replace {
            if !append_repl(dst, &mut olen, repl, line, &caps, cmd.posix) {
                return None;
            }
            copy_pos = me;
            changed = true;
        } else {
            if me > ms && !append_bytes(dst, &mut olen, &line[ms..me]) {
                return None;
            }
            copy_pos = me;
        }
        let empty = ms == me;
        prev_nonempty_end = if empty { usize::MAX } else { me };
        if nth > 0 && !global && occ >= nth {
            break;
        }
        if empty {
            if !global && nth == 0 {
                break;
            }
            if me < line.len() {
                if !append_bytes(dst, &mut olen, &line[me..me + 1]) {
                    return None;
                }
                copy_pos = me + 1;
                search = me + 1;
            } else {
                copy_pos = me;
                break;
            }
        } else {
            search = me;
            if !global && nth == 0 {
                break;
            }
        }
    }
    if copy_pos < line.len() {
        if !append_bytes(dst, &mut olen, &line[copy_pos..]) {
            return None;
        }
    }
    *out_len = olen;
    Some(changed)
}

#[derive(Clone, Copy)]
struct LastRe {
    valid: bool,
    idx: u8,
    ic: bool,
    ml: bool,
    err: bool,
}

impl LastRe {
    fn new() -> LastRe {
        LastRe { valid: false, idx: 0, ic: false, ml: false, err: false }
    }
}

fn addr_matches(a: &Addr, line: &[u8], lineno: usize, is_last: bool, last: &mut LastRe) -> bool {
    match a.kind {
        A_LINE => lineno == a.num as usize,
        A_STEP => {
            let first = a.num as usize;
            let step = a.step as usize;
            if first == 0 && step == 0 {
                true
            } else if step == 0 {
                lineno == first
            } else {
                lineno >= first && (lineno - first) % step == 0
            }
        }
        A_LAST => is_last,
        A_RE => {
            if a.re == EMPTY_RE {
                if !last.valid {
                    last.err = true;
                    return false;
                }
                let prog = unsafe { &*re_ptr(last.idx as usize) };
                re_search(prog, line, 0, last.ic, last.ml).is_some()
            } else {
                last.valid = true;
                last.idx = a.re;
                last.ic = a.ic;
                last.ml = a.ml;
                let prog = unsafe { &*re_ptr(a.re as usize) };
                re_search(prog, line, 0, a.ic, a.ml).is_some()
            }
        }
        _ => true,
    }
}

fn range_end_matches(c: &SedCmd, line: &[u8], lineno: usize, is_last: bool, end_line: usize, last: &mut LastRe) -> bool {
    match c.a2.kind {
        A_LINE => lineno >= c.a2.num as usize,
        A_REL_PLUS | A_REL_TILDE => lineno >= end_line,
        _ => addr_matches(&c.a2, line, lineno, is_last, last),
    }
}


fn emit_line_text(out: &mut dyn Sink, buf: &[u8], with_term: bool, term: u8) {
    if !buf.is_empty() {
        out.write(buf);
    }
    if with_term {
        out.write(&[term]);
    }
}

struct OutState {
    started: bool,
    ended_term: bool,
    term: u8,
}

fn emit_list(out: &mut dyn Sink, st: &mut OutState, pat: &[u8], width: u32) {
    if st.started && !st.ended_term {
        out.write(&[st.term]);
    }
    st.started = true;
    st.ended_term = true;
    let mut col = 0usize;
    let mut k = 0usize;
    while k < pat.len() {
        let b = pat[k];
        let mut tok = [0u8; 4];
        let tlen = match b {
            b'\\' => {
                tok[0] = b'\\';
                tok[1] = b'\\';
                2
            }
            7 => {
                tok[0] = b'\\';
                tok[1] = b'a';
                2
            }
            8 => {
                tok[0] = b'\\';
                tok[1] = b'b';
                2
            }
            9 => {
                tok[0] = b'\\';
                tok[1] = b't';
                2
            }
            10 => {
                tok[0] = b'\\';
                tok[1] = b'n';
                2
            }
            11 => {
                tok[0] = b'\\';
                tok[1] = b'v';
                2
            }
            12 => {
                tok[0] = b'\\';
                tok[1] = b'f';
                2
            }
            13 => {
                tok[0] = b'\\';
                tok[1] = b'r';
                2
            }
            0x20..=0x7e => {
                tok[0] = b;
                1
            }
            _ => {
                tok[0] = b'\\';
                tok[1] = b'0' + (b >> 6);
                tok[2] = b'0' + ((b >> 3) & 7);
                tok[3] = b'0' + (b & 7);
                4
            }
        };
        if width != 0 && col + tlen >= width as usize {
            out.write(b"\\");
            out.write(&[st.term]);
            col = 0;
        }
        out.write(&tok[..tlen]);
        col += tlen;
        k += 1;
    }
    out.write(b"$");
    out.write(&[st.term]);
}

fn emit_piece(out: &mut dyn Sink, st: &mut OutState, buf: &[u8], with_term: bool) {
    /* Even an empty piece without a terminator updates the output state:
       GNU sed follows it with a terminator before the next piece (e.g.
       `z;p` on an unterminated line yields one output delimiter). */
    if st.started && !st.ended_term {
        out.write(&[st.term]);
        st.ended_term = true;
    }
    if !buf.is_empty() {
        out.write(buf);
    }
    if with_term {
        out.write(&[st.term]);
        st.ended_term = true;
    } else {
        st.ended_term = false;
    }
    st.started = true;
}

fn emit_text(out: &mut dyn Sink, st: &mut OutState, raw: &[u8], term: u8, with_term: bool) {
    if !raw.is_empty() || with_term {
        if st.started && !st.ended_term {
            out.write(&[st.term]);
            st.ended_term = true;
        }
        let mut trail = 0usize;
        let mut tk = raw.len();
        while tk > 0 && raw[tk - 1] == b'\\' {
            trail += 1;
            tk -= 1;
        }
        if (trail & 1) == 1 {
            /* GNU sed 4.8 quirk: a text argument ending at EOF with an odd
               run of backslashes skips all escape decoding and drops the
               final backslash (e.g. `1a a\x41\` emits literal `a\x41`). */
            out.write(&raw[..raw.len() - 1]);
        } else {
            let mut i = 0usize;
            while i < raw.len() {
                if raw[i] == b'\\' {
                    if i + 1 < raw.len() {
                        match gnu_escape(raw, i + 1) {
                            Some((v, adv)) => {
                                out.write(&[v]);
                                i += 1 + adv;
                            }
                            None => {
                                out.write(&[b'\\']);
                                i += 1;
                            }
                        }
                    } else {
                        /* An unescaped trailing backslash at end of script is dropped. */
                        i += 1;
                    }
                } else {
                    out.write(&raw[i..i + 1]);
                    i += 1;
                }
            }
        }
        if with_term {
            out.write(&[term]);
            st.ended_term = true;
        } else {
            st.ended_term = false;
        }
        st.started = true;
    }
}

pub(super) fn cmd_sed(
    shell: &mut Shell,
    cmd: &ShellCmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut no_auto = false;
    let mut extended = false;
    let mut term = b'\n';
    let mut line_len: u32 = 70;
    let mut in_place = false;
    let mut separate = false;
    let mut sandbox = false;
    let mut posix = false;
    let mut in_suffix: Option<&[u8]> = None;
    let mut script_entries = [0usize; 0]; /* placeholder to keep arrays simple */
    let _ = &mut script_entries;
    let mut expr_idx = [0usize; 32];
    let mut expr_off = [0usize; 32];
    let mut expr_kind = [0u8; 32]; /* 0 = -e inline, 1 = -f file */
    let mut nexpr = 0usize;
    let mut operands = [0usize; 32];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut literal = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        i += 1;
        if literal || a.len() == 0 || a[0] != b'-' || a == b"-" {
            if nops < operands.len() {
                operands[nops] = i - 1;
            }
            nops += 1;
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
            let name_in = match eq {
                Some(at) => &raw[..at],
                None => raw,
            };
            const LONG_NAMES: [&[u8]; 17] = [
                b"expression",
                b"file",
                b"in-place",
                b"line-length",
                b"quiet",
                b"silent",
                b"null-data",
                b"zero-terminated",
                b"regexp-extended",
                b"separate",
                b"sandbox",
                b"unbuffered",
                b"binary",
                b"follow-symlinks",
                b"posix",
                b"help",
                b"version",
            ];
            let mut canon: Option<&[u8]> = None;
            let mut ambig = false;
            if name_in.len() > 0 {
                let mut oi = 0usize;
                while oi < LONG_NAMES.len() {
                    let cand = LONG_NAMES[oi];
                    if cand == name_in {
                        canon = Some(cand);
                        ambig = false;
                        break;
                    }
                    if cand.len() > name_in.len() && &cand[..name_in.len()] == name_in {
                        if canon.is_some() {
                            ambig = true;
                        } else {
                            canon = Some(cand);
                        }
                    }
                    oi += 1;
                }
            }
            if ambig {
                puts(out, "sed: option '--");
                putb(out, name_in);
                puts(out, "' is ambiguous\n");
                return 1;
            }
            let name = match canon {
                Some(v) => v,
                None => {
                    puts(out, "sed: unrecognized option '--");
                    putb(out, raw);
                    puts(out, "'\n");
                    return 1;
                }
            };
            if let Some(at) = eq {
                let val = &raw[at + 1..];
                if name == b"expression" {
                    if nexpr < expr_idx.len() {
                        expr_idx[nexpr] = i - 1;
                        expr_off[nexpr] = 2 + at + 1;
                        expr_kind[nexpr] = 0;
                        nexpr += 1;
                    }
                } else if name == b"file" {
                    if nexpr < expr_idx.len() {
                        expr_idx[nexpr] = i - 1;
                        expr_off[nexpr] = 2 + at + 1;
                        expr_kind[nexpr] = 1;
                        nexpr += 1;
                    }
                } else if name == b"in-place" {
                    in_place = true;
                    in_suffix = Some(val);
                } else if name == b"line-length" {
                    line_len = parse_line_len(val);
                } else {
                    puts(out, "sed: option '--");
                    putb(out, name);
                    puts(out, "' doesn't allow an argument\n");
                    return 1;
                }
                let _ = val;
                continue;
            }
            if name == b"quiet" || name == b"silent" {
                no_auto = true;
            } else if name == b"regexp-extended" {
                extended = true;
            } else if name == b"null-data" || name == b"zero-terminated" {
                term = 0;
            } else if name == b"separate" {
                separate = true;
            } else if name == b"sandbox" {
                sandbox = true;
            } else if name == b"posix" {
                posix = true;
            } else if name == b"unbuffered" {
                /* output is unbuffered in nsh; accept for compatibility */
            } else if name == b"binary" {
                /* no text/binary distinction on Novus-OS */
            } else if name == b"follow-symlinks" {
                /* nsh VFS has no symlinks; accept as a no-op for GNU compat */
            } else if name == b"line-length" {
                if i >= cmd.argc {
                    puts(out, "sed: option requires an argument\n");
                    return 1;
                }
                line_len = parse_line_len(cmd.argv[i]);
                i += 1;
            } else if name == b"in-place" {
                in_place = true;
                in_suffix = None;
            } else if name == b"expression" || name == b"file" {
                if i >= cmd.argc {
                    puts(out, "sed: option requires an argument\n");
                    return 1;
                }
                if nexpr < expr_idx.len() {
                    expr_idx[nexpr] = i;
                    expr_off[nexpr] = 0;
                    expr_kind[nexpr] = if name == b"file" { 1 } else { 0 };
                    nexpr += 1;
                }
                i += 1;
            } else if name == b"help" {
                puts(out, "usage: sed [-nErz] [-e SCRIPT] [-f FILE] [SCRIPT] [FILE...]\n");
                return 0;
            } else if name == b"version" {
                puts(out, "sed (Novus OS nsh) 1.0\n");
                return 0;
            } else {
                puts(out, "sed: unrecognized option '--");
                putb(out, raw);
                puts(out, "'\n");
                return 1;
            }
            continue;
        }
        let mut j = 1usize;
        while j < a.len() {
            let c = a[j];
            j += 1;
            match c {
                b'n' => no_auto = true,
                b'E' | b'r' => extended = true,
                b'z' => term = 0,
                b's' => separate = true,
                b'u' => { /* unbuffered is already the nsh default */ }
                b'b' => { /* binary mode: no text/binary distinction on Novus-OS */ }
                b'l' => {
                    let val: &[u8];
                    if j < a.len() {
                        val = &a[j..];
                        j = a.len();
                    } else {
                        if i >= cmd.argc {
                            puts(out, "sed: option requires an argument -- 'l'\n");
                            return 1;
                        }
                        val = cmd.argv[i];
                        i += 1;
                    }
                    line_len = parse_line_len(val);
                }
                b'i' => {
                    in_place = true;
                    if j < a.len() {
                        in_suffix = Some(&a[j..]);
                        j = a.len();
                    } else {
                        in_suffix = None;
                    }
                }
                b'e' | b'f' => {
                    let val_idx: usize;
                    let val_off: usize;
                    if j < a.len() {
                        val_idx = i - 1;
                        val_off = j;
                        j = a.len();
                    } else {
                        if i >= cmd.argc {
                            puts(out, "sed: option requires an argument -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                            return 1;
                        }
                        val_idx = i;
                        val_off = 0;
                        i += 1;
                    }
                    if nexpr < expr_idx.len() {
                        expr_idx[nexpr] = val_idx;
                        expr_off[nexpr] = val_off;
                        expr_kind[nexpr] = if c == b'f' { 1 } else { 0 };
                        nexpr += 1;
                    }
                }
                _ => {
                    puts(out, "sed: invalid option -- '");
                    out.write(&[c]);
                    puts(out, "'\n");
                    return 1;
                }
            }
        }
    }

    /* If no -e/-f was given, the first operand is the inline script. */
    let mut file_ops = [0usize; 32];
    let mut nfile_ops = 0usize;
    let mut op_start = 0usize;
    if nexpr == 0 {
        if nops == 0 {
            puts(out, "sed: missing script\n");
            puts(out, "usage: sed [-nErz] [-e SCRIPT] [-f FILE] [SCRIPT] [FILE...]\n");
            return 1;
        }
        expr_idx[0] = operands[0];
        expr_off[0] = 0;
        expr_kind[0] = 0;
        nexpr = 1;
        op_start = 1;
    }
    if nops > op_start {
        let mut k = op_start;
        while k < nops && nfile_ops < file_ops.len() {
            file_ops[nfile_ops] = operands[k];
            nfile_ops += 1;
            k += 1;
        }
    }

    /* Assemble scripts into the static script buffer. */
    let sp = script_ptr();
    let mut slen = 0usize;
    let mut ei = 0usize;
    while ei < nexpr {
        if expr_kind[ei] == 0 {
            let arg = cmd.argv[expr_idx[ei]];
            let text = &arg[expr_off[ei]..];
            if slen + text.len() + 1 > SCRIPT_MAX {
                puts(out, "sed: script too large (limit 8192 bytes)\n");
                return 1;
            }
            unsafe {
                core::ptr::copy_nonoverlapping(text.as_ptr(), sp.add(slen), text.len());
            }
            slen += text.len();
            /* GNU joins -e/-f expressions with a newline, but does not append
               one after the final expression (a trailing `a\` stays EOF). */
            if ei + 1 < nexpr {
                unsafe {
                    *sp.add(slen) = b'\n';
                }
                slen += 1;
            }
        } else {
            let arg = cmd.argv[expr_idx[ei]];
            let name = &arg[expr_off[ei]..];
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(name, &mut abs);
            let ap = if an > 0 { to_str(&abs[..an]) } else { "" };
            let fd = if an > 0 { fs::open(ap, false) } else { None };
            match fd {
                None => {
                    puts(out, "sed: couldn't open file ");
                    putb(out, name);
                    puts(out, ": No such file or directory\n");
                    return 4;
                }
                Some(f) => {
                    let mut tmpb = [0u8; 512];
                    loop {
                        let r = fs::read(f, &mut tmpb);
                        if r < 0 {
                            fs::close(f);
                            puts(out, "sed: couldn't read script file\n");
                            return 4;
                        }
                        if r == 0 {
                            break;
                        }
                        let n = r as usize;
                        if slen + n + 1 > SCRIPT_MAX {
                            fs::close(f);
                            puts(out, "sed: script too large (limit 8192 bytes)\n");
                            return 1;
                        }
                        unsafe {
                            core::ptr::copy_nonoverlapping(tmpb.as_ptr(), sp.add(slen), n);
                        }
                        slen += n;
                    }
                    fs::close(f);
                    if ei + 1 < nexpr {
                        if slen >= SCRIPT_MAX {
                            puts(out, "sed: script too large (limit 8192 bytes)\n");
                            return 1;
                        }
                        unsafe {
                            *sp.add(slen) = b'\n';
                        }
                        slen += 1;
                    }
                }
            }
        }
        ei += 1;
    }

    /* POSIX/GNU: a script whose first two characters are exactly `#n`
       disables automatic printing, even when the script came from -f. */
    if slen >= 2 && unsafe { *sp == b'#' && *sp.add(1) == b'n' } {
        no_auto = true;
    }
    let mut ctx = ParseCtx {
        buf: unsafe { core::slice::from_raw_parts(sp, slen) },
        pos: 0,
        extended,
        sandbox,
        posix,
        nre: 0,
        nmaps: 0,
        group_depth: 0,
        script: Script::new(),
        err: false,
        err_msg: "",
    };
    if !ctx.parse_all() {
        puts(out, "sed: ");
        puts(out, ctx.err_msg);
        puts(out, "\n");
        return 1;
    }
    let mut script = ctx.script;
    if !resolve_labels(&mut script, out) {
        return 4;
    }
    let mut wt = WTable::new();
    if !wt.open_all(shell, &mut script, out) {
        return 4;
    }
    let mut rt = RTable::new();
    if in_place {
        return run_in_place(
            shell,
            cmd,
            stdin,
            out,
            &script,
            no_auto,
            term,
            line_len,
            &file_ops[..nfile_ops],
            in_suffix,
            &mut wt,
            &mut rt,
        );
    }
    let loaded = match load_input(shell, cmd, &file_ops[..nfile_ops], stdin, term, out, false) {
        Ok(v) => v,
        Err(rc) => return rc,
    };
    if separate {
        let total = loaded.nlines;
        let mut overall = loaded.rc;
        let mut seg_start = 0usize;
        while seg_start < total {
            let src = get_line(seg_start).src;
            let mut seg_end = seg_start + 1;
            while seg_end < total && get_line(seg_end).src == src {
                seg_end += 1;
            }
            rt.rewind();
            let seg = Loaded { nlines: total, rc: 0 };
            let mut qall = false;
            let st = run_script(
                shell,
                &script,
                seg,
                no_auto,
                term,
                line_len,
                out,
                &mut wt,
                &mut rt,
                cmd,
                seg_start,
                seg_end - seg_start,
                &mut qall,
            );
            if st > overall {
                overall = st;
            }
            if qall {
                break;
            }
            seg_start = seg_end;
        }
        return overall;
    }
    let mut qall = false;
    return run_script(
        shell,
        &script,
        loaded,
        no_auto,
        term,
        line_len,
        out,
        &mut wt,
        &mut rt,
        cmd,
        0,
        loaded.nlines,
        &mut qall,
    );
}

fn text_bytes(c: &SedCmd) -> &'static [u8] {
    unsafe {
        core::slice::from_raw_parts(script_ptr().add(c.text_off as usize), c.text_len as usize)
    }
}

const MAX_WFILES: usize = MAX_CMDS;

struct WTable {
    fds: [u64; MAX_WFILES],
    open: [bool; MAX_WFILES],
    special: [u8; MAX_WFILES],
    name_cmds: [u16; MAX_WFILES],
    n: usize,
    last_re: LastRe,
}

fn wt_write(wt: &WTable, out: &mut dyn Sink, wi: usize, data: &[u8]) -> bool {
    if wi >= wt.n || !wt.open[wi] {
        return false;
    }
    if wt.special[wi] != 0 {
        out.write(data);
        return true;
    }
    fs::write_all(wt.fds[wi], data)
}

impl WTable {
    fn new() -> WTable {
        WTable {
            fds: [0; MAX_WFILES],
            open: [false; MAX_WFILES],
            special: [0; MAX_WFILES],
            name_cmds: [0; MAX_WFILES],
            n: 0,
            last_re: LastRe::new(),
        }
    }

    fn close_all(&mut self) {
        let mut i = 0usize;
        while i < self.n {
            if self.open[i] {
                if self.special[i] == 0 {
                    fs::close(self.fds[i]);
                }
                self.open[i] = false;
            }
            i += 1;
        }
        self.n = 0;
    }

    fn open_all(&mut self, shell: &Shell, script: &mut Script, out: &mut dyn Sink) -> bool {
        let mut j = 0usize;
        while j < script.ncmd {
            let c = script.cmds[j];
            if c.kind == C_WRITE || c.kind == C_WRITE_FIRST
                || (c.kind == C_SUB && (c.flags & 32) != 0)
            {
                let name = text_bytes(&c);
                let mut found: Option<usize> = None;
                let mut k = 0usize;
                while k < self.n {
                    let prev = script.cmds[self.name_cmds[k] as usize];
                    if text_bytes(&prev) == name {
                        found = Some(k);
                        break;
                    }
                    k += 1;
                }
                if let Some(k) = found {
                    script.cmds[j].w_idx = k as u8;
                } else if name == b"/dev/stdout" || name == b"/dev/stderr" {
                    if self.n >= MAX_WFILES {
                        puts(out, "sed: too many w files\n");
                        return false;
                    }
                    let idx = self.n;
                    self.fds[idx] = 0;
                    self.open[idx] = true;
                    self.special[idx] = 1; /* both map to the shell output sink */
                    self.name_cmds[idx] = j as u16;
                    self.n += 1;
                    script.cmds[j].w_idx = idx as u8;
                } else {
                    if self.n >= MAX_WFILES {
                        puts(out, "sed: too many w files\n");
                        return false;
                    }
                    let mut abs = [0u8; PATH_MAX];
                    let an = shell.abs_path(name, &mut abs);
                    if an == 0 {
                        puts(out, "sed: couldn't open file ");
                        putb(out, name);
                        puts(out, ": Invalid argument\n");
                        return false;
                    }
                    let ap = to_str(&abs[..an]);
                    let mut reason: Option<&'static str> = None;
                    if let Some(v) = fs::stat(ap) {
                        if v.mode == fs::MODE_DIR {
                            reason = Some("Is a directory");
                        }
                    }
                    if reason.is_none() {
                        match fs::openat(
                            fs::AT_FDCWD,
                            ap,
                            fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC,
                        ) {
                            Ok(fd) => {
                                let idx = self.n;
                                self.fds[idx] = fd;
                                self.open[idx] = true;
                                self.name_cmds[idx] = j as u16;
                                self.n += 1;
                                script.cmds[j].w_idx = idx as u8;
                            }
                            Err(_) => {
                                reason = Some(if fs::stat(ap).is_none() {
                                    "No such file or directory"
                                } else {
                                    "Permission denied"
                                });
                            }
                        }
                    }
                    if let Some(r) = reason {
                        puts(out, "sed: couldn't open file ");
                        putb(out, name);
                        puts(out, ": ");
                        puts(out, r);
                        puts(out, "\n");
                        return false;
                    }
                }
            }
            j += 1;
        }
        true
    }
}

impl Drop for WTable {
    fn drop(&mut self) {
        self.close_all();
    }
}

const MAX_RFILES: usize = MAX_CMDS;

struct RTable {
    fds: [u64; MAX_RFILES],
    open: [bool; MAX_RFILES],
    name_cmds: [u16; MAX_RFILES],
    cmd_map: [u8; MAX_CMDS],
    n: usize,
}

impl RTable {
    fn new() -> RTable {
        RTable {
            fds: [0; MAX_RFILES],
            open: [false; MAX_RFILES],
            name_cmds: [0; MAX_RFILES],
            cmd_map: [0xFF; MAX_CMDS],
            n: 0,
        }
    }

    fn close_all(&mut self) {
        let mut i = 0usize;
        while i < self.n {
            if self.open[i] {
                fs::close(self.fds[i]);
                self.open[i] = false;
            }
            i += 1;
        }
        self.n = 0;
        let mut k = 0usize;
        while k < MAX_CMDS {
            self.cmd_map[k] = 0xFF;
            k += 1;
        }
    }

    fn rewind(&mut self) {
        let mut i = 0usize;
        while i < self.n {
            if self.open[i] {
                fs::lseek(self.fds[i], 0, fs::SEEK_SET);
            }
            i += 1;
        }
    }

    /* Returns entry index, -1 when file is missing/unreadable, -2 after
       reporting a directory read error. */
    fn ensure(
        &mut self,
        shell: &Shell,
        script: &Script,
        ci: usize,
        out: &mut dyn Sink,
    ) -> i32 {
        if self.cmd_map[ci] != 0xFF {
            let idx = self.cmd_map[ci] as usize;
            return if self.open[idx] { idx as i32 } else { -1 };
        }
        let c = script.cmds[ci];
        let name = text_bytes(&c);
        let mut k = 0usize;
        while k < self.n {
            let prev = script.cmds[self.name_cmds[k] as usize];
            if text_bytes(&prev) == name {
                self.cmd_map[ci] = k as u8;
                return if self.open[k] { k as i32 } else { -1 };
            }
            k += 1;
        }
        if self.n >= MAX_RFILES {
            return -1;
        }
        let idx = self.n;
        self.n += 1;
        self.name_cmds[idx] = ci as u16;
        self.cmd_map[ci] = idx as u8;
        let mut abs = [0u8; PATH_MAX];
        let an = shell.abs_path(name, &mut abs);
        if an == 0 {
            return -1;
        }
        let ap = to_str(&abs[..an]);
        match fs::stat(ap) {
            None => return -1,
            Some(v) if v.mode == fs::MODE_DIR => {
                puts(out, "sed: read error on ");
                putb(out, name);
                puts(out, ": Is a directory\n");
                return -2;
            }
            Some(_) => {}
        }
        match fs::open(ap, false) {
            Some(fd) => {
                self.fds[idx] = fd;
                self.open[idx] = true;
                idx as i32
            }
            None => -1,
        }
    }
}

impl Drop for RTable {
    fn drop(&mut self) {
        self.close_all();
    }
}

fn jump_group_stack(
    script: &Script,
    target: usize,
    gdepth: &mut usize,
    grp_active: &mut [bool; MAX_CMDS],
) {
    if target >= script.ncmd {
        *gdepth = 0;
        return;
    }
    let td = script.cmds[target].depth as usize;
    while *gdepth > td {
        *gdepth -= 1;
    }
    while *gdepth < td {
        grp_active[*gdepth] = true;
        *gdepth += 1;
    }
}

struct ExecSink<'a> {
    buf: *mut u8,
    len: usize,
    max: usize,
    err: &'a mut dyn Sink,
}

impl<'a> Sink for ExecSink<'a> {
    fn write(&mut self, data: &[u8]) {
        let mut i = 0usize;
        while i < data.len() && self.len < self.max {
            unsafe {
                *self.buf.add(self.len) = data[i];
            }
            self.len += 1;
            i += 1;
        }
    }
    fn write_err(&mut self, data: &[u8]) {
        self.err.write_err(data);
    }
}

fn exec_replace_pattern(
    shell: &mut Shell,
    cmdline: &[u8],
    pat: *mut u8,
    plen: &mut usize,
    term: u8,
    out: &mut dyn Sink,
) {
    let dst = tmp_ptr();
    let mut sink = ExecSink { buf: dst, len: 0, max: PAT_MAX, err: out };
    let _ = shell.run_subst(cmdline, &mut sink);
    let mut n = sink.len;
    drop(sink);
    if n > 0 && unsafe { *dst.add(n - 1) } == term {
        n -= 1;
    }
    unsafe {
        if n > 0 {
            core::ptr::copy_nonoverlapping(dst, pat, n);
        }
    }
    *plen = n;
}

fn flush_pending(
    shell: &Shell,
    script: &Script,
    pending: &[u16],
    npending: usize,
    out: &mut dyn Sink,
    ost: &mut OutState,
    rt: &mut RTable,
    runtime_rc: &mut i32,
) {
    let mut pi = 0usize;
    while pi < npending {
        let pend_ci = pending[pi] as usize;
            let c = script.cmds[pend_ci];
            if c.kind == C_READ_LINE {
                let ri = rt.ensure(shell, script, pend_ci, out);
                if ri == -2 {
                    *runtime_rc = 4;
                } else if ri >= 0 {
                    let fd = rt.fds[ri as usize];
                    let mut any = false;
                    loop {
                        let mut one = [0u8; 1];
                        let nr = fs::read(fd, &mut one);
                        if nr < 0 {
                            puts(out, "sed: read error on ");
                            putb(out, text_bytes(&c));
                            puts(out, "\n");
                            *runtime_rc = 4;
                            break;
                        }
                        if nr == 0 {
                            break;
                        }
                        if !any {
                            if ost.started && !ost.ended_term {
                                out.write(&[ost.term]);
                                ost.ended_term = true;
                            }
                            ost.started = true;
                            any = true;
                        }
                        out.write(&one[..1]);
                        if one[0] == ost.term {
                            break;
                        }
                    }
                    if any {
                        ost.ended_term = true;
                    }
                }
            } else if c.kind == C_READ {
                let name = unsafe {
                    core::slice::from_raw_parts(script_ptr().add(c.text_off as usize), c.text_len as usize)
                };
                let mut abs = [0u8; PATH_MAX];
                let an = shell.abs_path(name, &mut abs);
                if an > 0 {
                    /* GNU r always ends any pending unterminated output,
                       even when the file is missing, empty, or unreadable. */
                    if ost.started && !ost.ended_term {
                        out.write(&[ost.term]);
                        ost.ended_term = true;
                    }
                    let ap = to_str(&abs[..an]);
                    let mut is_dir = false;
                    match fs::stat(ap) {
                        None => {
                            pi += 1;
                            continue;
                        }
                        Some(v) if v.mode == fs::MODE_DIR => is_dir = true,
                        Some(_) => {}
                    }
                    if is_dir {
                        puts(out, "sed: read error on ");
                        putb(out, name);
                        puts(out, ": Is a directory\n");
                        *runtime_rc = 4;
                        pi += 1;
                        continue;
                    }
                    if let Some(fd) = fs::open(ap, false) {
                        let mut rbuf = [0u8; 1024];
                        let mut started_raw = false;
                        loop {
                            let nr = fs::read(fd, &mut rbuf);
                            if nr < 0 {
                                fs::close(fd);
                                puts(out, "sed: read error on ");
                                putb(out, name);
                                puts(out, "\n");
                                *runtime_rc = 4;
                                break;
                            }
                            if nr == 0 {
                                break;
                            }
                            let n = nr as usize;
                            if !started_raw {
                                if ost.started && !ost.ended_term {
                                    out.write(&[ost.term]);
                                    ost.ended_term = true;
                                }
                                ost.started = true;
                                started_raw = true;
                            }
                            out.write(&rbuf[..n]);
                        }
                        fs::close(fd);
                        if started_raw {
                            ost.ended_term = true;
                        }
                    }
                }
            } else if c.text_len > 0 {
                let tx = unsafe {
                    core::slice::from_raw_parts(script_ptr().add(c.text_off as usize), c.text_len as usize)
                };
                /* GNU `a` text is always terminated by a newline, even with -z. */
                let tterm = if c.kind == C_APPEND { b'\n' } else { ost.term };
                emit_text(out, ost, tx, tterm, true);
            } else if (c.flags & 128) == 0 {
                emit_piece(out, ost, b"", true);
            }
            pi += 1;
        }
}

fn run_script(
    shell: &mut Shell,
    script: &Script,
    loaded: Loaded,
    no_auto: bool,
    term: u8,
    list_width: u32,
    out: &mut dyn Sink,
    wt: &mut WTable,
    rt: &mut RTable,
    cmd: &ShellCmd,
    line_start: usize,
    line_count: usize,
    quit_all: &mut bool,
) -> i32 {
    let mut ost = OutState { started: false, ended_term: true, term };

    /* Runtime per-command range state and pending append list. */
    let mut in_range = [false; MAX_CMDS];
    let mut range_done = [false; MAX_CMDS];
    let mut range_end_line = [0usize; MAX_CMDS];
    let mut zero_started = [false; MAX_CMDS];
    let mut pending = [0u16; MAX_CMDS];
    let hp = hold_ptr();
    let mut hlen = 0usize;
    /* GNU tracks whether the hold space ends in a record delimiter; the
       initial empty hold space is "terminated" just like a fresh line. */
    let mut hnl = true;
    let mut runtime_rc = loaded.rc;

    let line_end = line_start + line_count;
    let mut li = line_start;
    while li < line_end {
        let rec = get_line(li);
        let line_len = rec.len as usize;
        let pat = pat_ptr();
        unsafe {
            if line_len > 0 {
                core::ptr::copy_nonoverlapping(data_ptr().add(rec.off as usize), pat, line_len);
            }
        }
        let mut plen = line_len;
        let mut r = RunCtx {
            no_auto,
            term,
            lineno: li - line_start + 1,
            is_last: li + 1 == line_end,
            nl: rec.nl,
            src: rec.src,
            deleted: false,
            quit: false,
            error: false,
        };
        let mut npending = 0usize;
        let mut subst_flag = false;
        let mut grp_active = [false; MAX_CMDS];
        let mut gdepth = 0usize;
        let mut ci = 0usize;
        while ci < script.ncmd && !r.deleted && !r.quit {
            let c = script.cmds[ci];
            let mut next_ci = ci + 1;
            if c.kind == C_BLOCK_CLOSE {
                if gdepth > 0 {
                    gdepth -= 1;
                }
                ci += 1;
                continue;
            }
            let parent_active = gdepth == 0 || grp_active[gdepth - 1];
            let has_a1 = c.a1.kind != A_NONE;
            let has_a2 = c.a2.kind != A_NONE;
            let line_bytes = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
            let mut matched = false;
            let mut range_end_now = true;
            if parent_active {
                if has_a2 {
                    let a1_numeric = c.a1.kind == A_LINE && c.a1.num != 0;
                    if !in_range[ci] && range_done[ci] {
                        matched = false;
                    } else if !in_range[ci] {
                        if c.a1.kind == A_LINE && c.a1.num == 0 && !zero_started[ci] {
                            zero_started[ci] = true;
                            matched = true;
                            let end = addr_matches(&c.a2, line_bytes, r.lineno, r.is_last, &mut wt.last_re);
                            if end {
                                in_range[ci] = false;
                                range_end_now = true;
                            } else {
                                in_range[ci] = true;
                                range_end_now = false;
                            }
                        } else {
                            let start_ok = if a1_numeric {
                                /* N/n may consume the line carrying the start
                                   address; GNU still treats the range as
                                   started on the following current line. */
                                if c.a2.kind == A_LINE
                                    && r.lineno > c.a1.num as usize
                                    && r.lineno > c.a2.num as usize
                                {
                                    range_done[ci] = true;
                                    false
                                } else {
                                    r.lineno >= c.a1.num as usize
                                }
                            } else if has_a1 {
                                addr_matches(&c.a1, line_bytes, r.lineno, r.is_last, &mut wt.last_re)
                            } else {
                                true
                            };
                            if has_a1 && start_ok {
                                matched = true;
                                let immediate = match c.a2.kind {
                                    A_LINE => r.lineno >= c.a2.num as usize,
                                    A_LAST => r.is_last,
                                    A_STEP => addr_matches(&c.a2, line_bytes, r.lineno, r.is_last, &mut wt.last_re),
                                    A_REL_PLUS => {
                                        let end = r.lineno.saturating_add(c.a2.num as usize);
                                        range_end_line[ci] = end;
                                        r.lineno >= end
                                    }
                                    A_REL_TILDE => {
                                        let n = c.a2.num as usize;
                                        let end = if n == 0 {
                                            r.lineno
                                        } else {
                                            r.lineno.saturating_add(n - (r.lineno % n))
                                        };
                                        range_end_line[ci] = end;
                                        r.lineno >= end
                                    }
                                    _ => false,
                                };
                                if immediate {
                                    in_range[ci] = false;
                                    if a1_numeric {
                                        range_done[ci] = true;
                                    }
                                    range_end_now = true;
                                } else {
                                    in_range[ci] = true;
                                    range_end_now = false;
                                }
                            } else {
                                matched = false;
                            }
                        }
                    } else if c.a2.kind == A_LINE && r.lineno > c.a2.num as usize {
                        /* n/N may have consumed the numeric end line; a
                           numeric range does not match lines past its end. */
                        matched = false;
                        in_range[ci] = false;
                        if a1_numeric {
                            range_done[ci] = true;
                        }
                    } else {
                        matched = true;
                        let end = range_end_matches(&c, line_bytes, r.lineno, r.is_last, range_end_line[ci], &mut wt.last_re);
                        range_end_now = end;
                        if end {
                            in_range[ci] = false;
                            if a1_numeric {
                                range_done[ci] = true;
                            }
                        }
                    }
                } else if has_a1 {
                    matched = addr_matches(&c.a1, line_bytes, r.lineno, r.is_last, &mut wt.last_re);
                } else {
                    matched = true;
                }
                if c.neg {
                    matched = !matched;
                }
                if wt.last_re.err {
                    out.write_err(b"sed: no previous regular expression\n");
                    return 1;
                }
            }
            if c.kind == C_BLOCK_OPEN {
                grp_active[gdepth] = matched;
                gdepth += 1;
                ci = next_ci;
                continue;
            }
            if matched {
                match c.kind {
                    C_SUB => {
                        let (re_idx, ic, ml) = if c.re == EMPTY_RE {
                            if !wt.last_re.valid {
                                out.write_err(b"sed: no previous regular expression\n");
                                return 1;
                            }
                            (wt.last_re.idx, wt.last_re.ic, wt.last_re.ml)
                        } else {
                            wt.last_re.valid = true;
                            wt.last_re.idx = c.re;
                            wt.last_re.ic = (c.flags & 4) != 0;
                            wt.last_re.ml = (c.flags & 16) != 0;
                            (c.re, wt.last_re.ic, wt.last_re.ml)
                        };
                        let prog = unsafe { &*re_ptr(re_idx as usize) };
                        let repl = unsafe {
                            core::slice::from_raw_parts(script_ptr().add(c.repl_off as usize), c.repl_len as usize)
                        };
                        let mut new_len = plen;
                        let res = do_substitute(prog, line_bytes, repl, &c, ic, ml, &mut new_len);
                        match res {
                            None => {
                                out.write_err(b"sed: output line too long (limit 16384 bytes)\n");
                                return 1;
                            }
                            Some(true) => {
                                unsafe {
                                    core::ptr::copy_nonoverlapping(tmp_ptr(), pat, new_len);
                                }
                                plen = new_len;
                                let run_e = (c.flags & 8) != 0;
                                let do_p = (c.flags & 2) != 0;
                                let p_before_e = do_p && (c.flags & 64) == 0;
                                if run_e && !p_before_e {
                                    let cur = unsafe {
                                        core::slice::from_raw_parts(pat_cast(), plen)
                                    };
                                    exec_replace_pattern(
                                        shell,
                                        cur,
                                        pat,
                                        &mut plen,
                                        r.term,
                                        out,
                                    );
                                }
                                subst_flag = true;
                                if do_p {
                                    let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                                    emit_piece(out, &mut ost, cur, r.nl);
                                }
                                if run_e && p_before_e {
                                    let cur = unsafe {
                                        core::slice::from_raw_parts(pat_cast(), plen)
                                    };
                                    exec_replace_pattern(
                                        shell,
                                        cur,
                                        pat,
                                        &mut plen,
                                        r.term,
                                        out,
                                    );
                                }
                                if (c.flags & 32) != 0 {
                                    let wi = c.w_idx as usize;
                                    if wi < wt.n && wt.open[wi] {
                                        let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                                        let mut ok = wt_write(&wt, out, wi, cur);
                                        if ok && r.nl {
                                            ok = wt_write(&wt, out, wi, &[r.term]);
                                        }
                                        if !ok {
                                            runtime_rc = 4;
                                        }
                                    }
                                }
                            }
                            Some(false) => {}
                        }
                    }
                    C_ZAP => {
                        plen = 0;
                    }
                    C_FILENAME => {
                        let name: &[u8] = if r.src == NONE16 {
                            b"-"
                        } else {
                            cmd.argv[r.src as usize]
                        };
                        emit_piece(out, &mut ost, name, true);
                    }
                    C_LIST => {
                        let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                        let w = if c.line_len == u32::MAX { list_width } else { c.line_len };
                        emit_list(out, &mut ost, cur, w);
                    }
                    C_PRINT => {
                        let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                        emit_piece(out, &mut ost, cur, r.nl);
                    }
                    C_DELETE => {
                        r.deleted = true;
                    }
                    C_QUIT => {
                        if !r.no_auto {
                            let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                            emit_piece(out, &mut ost, cur, true);
                        } else if ost.started && !ost.ended_term {
                            /* GNU q terminates any pending unterminated output
                               even under -n (e.g. -n 'p;q' on a no-newline line). */
                            out.write(&[ost.term]);
                            ost.ended_term = true;
                        }
                        if runtime_rc == 0 && c.exit_code != 0 {
                            runtime_rc = c.exit_code as i32;
                        }
                        r.deleted = true;
                        r.quit = true;
                        *quit_all = true;
                    }
                    C_QUITS => {
                        if runtime_rc == 0 && c.exit_code != 0 {
                            runtime_rc = c.exit_code as i32;
                        }
                        r.deleted = true;
                        r.quit = true;
                        *quit_all = true;
                    }
                    C_NUM => {
                        let mut nb = [0u8; 24];
                        let nn = fmt_dec(r.lineno, &mut nb);
                        emit_piece(out, &mut ost, &nb[nn..], true);
                    }
                    C_APPEND | C_READ | C_READ_LINE => {
                        if npending < pending.len() {
                            pending[npending] = ci as u16;
                            npending += 1;
                        }
                    }
                    C_WRITE => {
                        let wi = c.w_idx as usize;
                        if wi < wt.n && wt.open[wi] {
                            let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                            let mut ok = wt_write(&wt, out, wi, cur);
                            if ok && r.nl {
                                ok = wt_write(&wt, out, wi, &[r.term]);
                            }
                            if !ok {
                                runtime_rc = 4;
                            }
                        }
                    }
                    C_WRITE_FIRST => {
                        let wi = c.w_idx as usize;
                        if wi < wt.n && wt.open[wi] {
                            let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                            let mut cut = plen;
                            let mut has_sep = false;
                            let mut k = 0usize;
                            while k < plen {
                                if cur[k] == r.term {
                                    cut = k + 1;
                                    has_sep = true;
                                    break;
                                }
                                k += 1;
                            }
                            let mut ok = wt_write(&wt, out, wi, &cur[..cut]);
                            if ok && !has_sep && r.nl {
                                ok = wt_write(&wt, out, wi, &[r.term]);
                            }
                            if !ok {
                                runtime_rc = 4;
                            }
                        }
                    }
                    C_INSERT => {
                        if c.text_len > 0 {
                            let tx = unsafe {
                                core::slice::from_raw_parts(script_ptr().add(c.text_off as usize), c.text_len as usize)
                            };
                            let tterm = ost.term;
                            emit_text(out, &mut ost, tx, tterm, true);
                        } else if (c.flags & 128) == 0 {
                            emit_piece(out, &mut ost, b"", true);
                        }
                    }
                    C_CHANGE => {
                        if range_end_now {
                            if c.text_len > 0 {
                                let tx = unsafe {
                                    core::slice::from_raw_parts(script_ptr().add(c.text_off as usize), c.text_len as usize)
                                };
                                let tterm = ost.term;
                                emit_text(out, &mut ost, tx, tterm, true);
                            } else if (c.flags & 128) == 0 {
                                emit_piece(out, &mut ost, b"", true);
                            }
                        }
                        r.deleted = true;
                    }
                    C_TRANS => {
                        let mp = map_ptr(c.map_idx as usize);
                        let cur = unsafe { core::slice::from_raw_parts_mut(pat_ptr(), plen) };
                        let mut k = 0usize;
                        while k < cur.len() {
                            cur[k] = unsafe { *mp.add(cur[k] as usize) };
                            k += 1;
                        }
                    }
                    C_HOLD | C_HOLD_APPEND | C_GET_HOLD | C_GET_HOLD_APPEND | C_EXCHANGE => {
                        match c.kind {
                            C_HOLD => {
                                if plen > PAT_MAX {
                                    out.write_err(b"sed: hold space too long (limit 16384 bytes)\n");
                                    return 1;
                                }
                                unsafe {
                                    if plen > 0 {
                                        core::ptr::copy_nonoverlapping(pat, hp, plen);
                                    }
                                }
                                hlen = plen;
                                hnl = r.nl;
                            }
                            C_HOLD_APPEND => {
                                if hlen + 1 + plen > PAT_MAX {
                                    out.write_err(b"sed: hold space too long (limit 16384 bytes)\n");
                                    return 1;
                                }
                                unsafe {
                                    *hp.add(hlen) = r.term;
                                    if plen > 0 {
                                        core::ptr::copy_nonoverlapping(pat, hp.add(hlen + 1), plen);
                                    }
                                }
                                hlen += 1 + plen;
                                hnl = r.nl;
                            }
                            C_GET_HOLD => {
                                unsafe {
                                    if hlen > 0 {
                                        core::ptr::copy_nonoverlapping(hp, pat, hlen);
                                    }
                                }
                                plen = hlen;
                                r.nl = hnl;
                            }
                            C_GET_HOLD_APPEND => {
                                if plen + 1 + hlen > PAT_MAX {
                                    out.write_err(b"sed: pattern space too long (limit 16384 bytes)\n");
                                    return 1;
                                }
                                unsafe {
                                    *pat.add(plen) = r.term;
                                    if hlen > 0 {
                                        core::ptr::copy_nonoverlapping(hp, pat.add(plen + 1), hlen);
                                    }
                                }
                                plen += 1 + hlen;
                                r.nl = hnl;
                            }
                            C_EXCHANGE => {
                                if plen > PAT_MAX || hlen > PAT_MAX {
                                    out.write_err(b"sed: hold space too long (limit 16384 bytes)\n");
                                    return 1;
                                }
                                let tp = tmp_ptr();
                                unsafe {
                                    if plen > 0 {
                                        core::ptr::copy_nonoverlapping(pat, tp, plen);
                                    }
                                    if hlen > 0 {
                                        core::ptr::copy_nonoverlapping(hp, pat, hlen);
                                    }
                                    if plen > 0 {
                                        core::ptr::copy_nonoverlapping(tp, hp, plen);
                                    }
                                }
                                let old_plen = plen;
                                plen = hlen;
                                hlen = old_plen;
                                let old_nl = r.nl;
                                r.nl = hnl;
                                hnl = old_nl;
                            }
                            _ => {}
                        }
                    }
                    C_EXEC => {
                        if c.text_len == 0 {
                            let cur = unsafe {
                                core::slice::from_raw_parts(pat_cast(), plen)
                            };
                            exec_replace_pattern(
                                shell,
                                cur,
                                pat,
                                &mut plen,
                                r.term,
                                out,
                            );
                        } else {
                            let cmdline = text_bytes(&c);
                            let _ = shell.run_subst(cmdline, out);
                        }
                    }
                    C_PRINT_FIRST => {
                        let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                        let mut sep_at: Option<usize> = None;
                        let mut k = 0usize;
                        while k < plen {
                            if cur[k] == r.term {
                                sep_at = Some(k);
                                break;
                            }
                            k += 1;
                        }
                        match sep_at {
                            Some(k) => emit_piece(out, &mut ost, &cur[..k], true),
                            None => emit_piece(out, &mut ost, cur, r.nl),
                        }
                    }
                    C_DELETE_FIRST => {
                        let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                        let mut sep_at: Option<usize> = None;
                        let mut k = 0usize;
                        while k < plen {
                            if cur[k] == r.term {
                                sep_at = Some(k);
                                break;
                            }
                            k += 1;
                        }
                        match sep_at {
                            Some(k) => {
                                let drop_n = k + 1;
                                let remain = plen - drop_n;
                                unsafe {
                                    if remain > 0 {
                                        core::ptr::copy(pat.add(drop_n), pat, remain);
                                    }
                                }
                                plen = remain;
                                flush_pending(
                                    shell,
                                    script,
                                    &pending[..npending],
                                    npending,
                                    out,
                                    &mut ost,
                                    rt,
                                    &mut runtime_rc,
                                );
                                npending = 0;
                                subst_flag = false;
                                gdepth = 0;
                                next_ci = 0;
                            }
                            None => {
                                r.deleted = true;
                            }
                        }
                    }
                    C_NEXT => {
                        if !r.no_auto {
                            let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
                            emit_piece(out, &mut ost, cur, r.nl);
                        }
                        flush_pending(
                            shell,
                            script,
                            &pending[..npending],
                            npending,
                            out,
                            &mut ost,
                            rt,
                            &mut runtime_rc,
                        );
                        npending = 0;
                        if li + 1 < line_end {
                            li += 1;
                            let rec2 = get_line(li);
                            let ll = rec2.len as usize;
                            unsafe {
                                if ll > 0 {
                                    core::ptr::copy_nonoverlapping(
                                        data_ptr().add(rec2.off as usize),
                                        pat,
                                        ll,
                                    );
                                }
                            }
                            plen = ll;
                            r.lineno = li - line_start + 1;
                            r.is_last = li + 1 == line_end;
                            r.nl = rec2.nl;
                            r.src = rec2.src;
                            subst_flag = false;
                        } else {
                            r.deleted = true;
                            r.quit = true;
                        }
                    }
                    C_APPEND_NEXT => {
                        if li + 1 < line_end {
                            let rec2 = get_line(li + 1);
                            let add = rec2.len as usize;
                            if plen + 1 + add > PAT_MAX {
                                out.write_err(b"sed: pattern space too long (limit 16384 bytes)\n");
                                return 1;
                            }
                            unsafe {
                                *pat.add(plen) = r.term;
                                plen += 1;
                                if add > 0 {
                                    core::ptr::copy_nonoverlapping(
                                        data_ptr().add(rec2.off as usize),
                                        pat.add(plen),
                                        add,
                                    );
                                }
                            }
                            plen += add;
                            li += 1;
                            r.lineno = li - line_start + 1;
                            r.is_last = li + 1 == line_end;
                            r.nl = rec2.nl;
                            r.src = rec2.src;
                            subst_flag = false;
                        } else {
                            if c.posix {
                                /* POSIX: N at EOF exits without auto-printing. */
                                r.deleted = true;
                            }
                            r.quit = true;
                        }
                    }
                    C_LABEL => {}
                    C_BRANCH => {
                        next_ci = c.target as usize;
                        jump_group_stack(script, next_ci, &mut gdepth, &mut grp_active);
                    }
                    C_BRANCH_T => {
                        let take = subst_flag;
                        subst_flag = false;
                        if take {
                            next_ci = c.target as usize;
                            jump_group_stack(script, next_ci, &mut gdepth, &mut grp_active);
                        }
                    }
                    C_BRANCH_T_NOT => {
                        let take = !subst_flag;
                        subst_flag = false;
                        if take {
                            next_ci = c.target as usize;
                            jump_group_stack(script, next_ci, &mut gdepth, &mut grp_active);
                        }
                    }
                    _ => {}
                }
            }
            ci = next_ci;
        }
        let cur = unsafe { core::slice::from_raw_parts(pat_cast(), plen) };
        if !r.deleted && !r.no_auto {
            emit_piece(out, &mut ost, cur, r.nl);
        }
        flush_pending(
            shell,
            script,
            &pending[..npending],
            npending,
            out,
            &mut ost,
            rt,
            &mut runtime_rc,
        );
        if r.quit {
            break;
        }
        li += 1;
    }
    runtime_rc
}

/// Sink that writes transformed data to an in-place temporary file while
/// keeping diagnostics on the shell's real output sink.
struct FdSink<'a> {
    fd: u64,
    failed: bool,
    err: &'a mut dyn Sink,
}

impl<'a> Sink for FdSink<'a> {
    fn write(&mut self, data: &[u8]) {
        if !self.failed && !fs::write_all(self.fd, data) {
            self.failed = true;
        }
    }
    fn write_err(&mut self, data: &[u8]) {
        self.err.write(data);
    }
}

fn build_appended(base: &[u8], extra: &[u8], buf: &mut [u8; PATH_MAX]) -> Option<usize> {
    if base.len() + extra.len() > buf.len() {
        return None;
    }
    buf[..base.len()].copy_from_slice(base);
    buf[base.len()..base.len() + extra.len()].copy_from_slice(extra);
    Some(base.len() + extra.len())
}

fn expand_star_suffix(name: &[u8], sfx: &[u8], buf: &mut [u8; PATH_MAX]) -> Option<usize> {
    let mut len = 0usize;
    for &b in sfx {
        if b == b'*' {
            if len + name.len() > buf.len() {
                return None;
            }
            buf[len..len + name.len()].copy_from_slice(name);
            len += name.len();
        } else {
            if len >= buf.len() {
                return None;
            }
            buf[len] = b;
            len += 1;
        }
    }
    Some(len)
}

fn run_in_place(
    shell: &mut Shell,
    cmd: &ShellCmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    script: &Script,
    no_auto: bool,
    term: u8,
    line_len: u32,
    file_ops: &[usize],
    suffix: Option<&[u8]>,
    wt: &mut WTable,
    rt: &mut RTable,
) -> i32 {
    if file_ops.is_empty() {
        puts(out, "sed: no input files\n");
        return 4;
    }
    let mut overall = 0i32;
    let mut fi = 0usize;
    while fi < file_ops.len() {
        let op_idx = file_ops[fi];
        let name = cmd.argv[op_idx];
        let single = [op_idx];
        let loaded = match load_input(shell, cmd, &single, stdin, term, out, true) {
            Ok(v) => v,
            Err(rc) => {
                if rc > overall {
                    overall = rc;
                }
                fi += 1;
                continue;
            }
        };
        if loaded.rc != 0 {
            if loaded.rc > overall {
                overall = loaded.rc;
            }
            fi += 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let an = shell.abs_path(name, &mut abs);
        if an == 0 {
            puts(out, "sed: can't read ");
            putb(out, name);
            puts(out, ": Invalid argument\n");
            overall = 4;
            fi += 1;
            continue;
        }
        let abs_bytes = &abs[..an];

        /* Pick a fresh temp name next to the original so rename() stays on
         * the same filesystem.  O_EXCL guarantees we never clobber a file. */
        let mut tpath = [0u8; PATH_MAX];
        let mut tlen = 0usize;
        let mut tfd: Option<u64> = None;
        let mut attempt = 0u64;
        while attempt < 1000 {
            let mut tail = [0u8; 32];
            let mut tn = 0usize;
            let seed = b".nshsedtmp";
            let mut z = 0usize;
            while z < seed.len() {
                tail[tn] = seed[z];
                tn += 1;
                z += 1;
            }
            if attempt > 0 {
                tail[tn] = b'.';
                tn += 1;
                let mut digits = [0u8; 20];
                let mut dn = 0usize;
                let mut v = attempt;
                loop {
                    digits[dn] = b'0' + (v % 10) as u8;
                    dn += 1;
                    v /= 10;
                    if v == 0 {
                        break;
                    }
                }
                while dn > 0 {
                    dn -= 1;
                    tail[tn] = digits[dn];
                    tn += 1;
                }
            }
            let tl = match build_appended(abs_bytes, &tail[..tn], &mut tpath) {
                Some(v) => v,
                None => break,
            };
            tlen = tl;
            let tp = to_str(&tpath[..tlen]);
            if fs::stat(tp).is_none() {
                tfd = fs::openat(
                    fs::AT_FDCWD,
                    tp,
                    fs::O_WRONLY | fs::O_CREAT | fs::O_EXCL | fs::O_TRUNC,
                )
                .ok();
                if tfd.is_some() {
                    break;
                }
            }
            attempt += 1;
        }
        let fd = match tfd {
            Some(d) => d,
            None => {
                puts(out, "sed: couldn't edit ");
                putb(out, name);
                puts(out, ": cannot create temporary file\n");
                overall = 4;
                fi += 1;
                continue;
            }
        };

        let status;
        let write_failed;
        {
            rt.rewind();
            let mut fsink = FdSink { fd, failed: false, err: &mut *out };
            let mut qall = false;
            status = run_script(
                shell,
                script,
                loaded,
                no_auto,
                term,
                line_len,
                &mut fsink,
                wt,
                rt,
                cmd,
                0,
                loaded.nlines,
                &mut qall,
            );
            write_failed = fsink.failed;
        }
        let _ = fs::close(fd);
        let tp = to_str(&tpath[..tlen]);
        if status != 0 || write_failed {
            let _ = fs::unlink(tp);
            if status != 0 && status > overall {
                overall = status;
            }
            fi += 1;
            continue;
        }

        /* Optional backup: rename the original out of the way first. */
        let mut backup = [0u8; PATH_MAX];
        let mut backup_len = 0usize;
        let mut has_backup = false;
        if let Some(sfx) = suffix {
            if !sfx.is_empty() {
                let mut bl_opt: Option<usize> = None;
                if sfx.contains(&b'*') {
                    let mut expanded = [0u8; PATH_MAX];
                    if let Some(el) = expand_star_suffix(name, sfx, &mut expanded) {
                        let al = shell.abs_path(&expanded[..el], &mut backup);
                        if al != 0 {
                            bl_opt = Some(al);
                        }
                    }
                } else {
                    bl_opt = build_appended(abs_bytes, sfx, &mut backup);
                }
                match bl_opt {
                    Some(bl) => {
                        backup_len = bl;
                        let bp = to_str(&backup[..backup_len]);
                        let ap = to_str(abs_bytes);
                        if fs::rename_code(ap, bp) != 0 {
                            putb(out, b"sed: cannot rename ");
                            putb(out, name);
                            puts(out, "\n");
                            let _ = fs::unlink(tp);
                            overall = 4;
                            fi += 1;
                            continue;
                        }
                        has_backup = true;
                    }
                    None => {
                        puts(out, "sed: couldn't edit ");
                        putb(out, name);
                        puts(out, ": File name too long\n");
                        let _ = fs::unlink(tp);
                        overall = 4;
                        fi += 1;
                        continue;
                    }
                }
            }
        }
        let ap = to_str(abs_bytes);
        if fs::rename_code(tp, ap) != 0 {
            if has_backup {
                let bp = to_str(&backup[..backup_len]);
                let _ = fs::rename_code(bp, ap);
            }
            let _ = fs::unlink(tp);
            puts(out, "sed: couldn't edit ");
            putb(out, name);
            puts(out, ": cannot rename temporary file\n");
            overall = 4;
        }
        fi += 1;
    }
    overall
}

fn pat_cast() -> *const u8 {
    pat_ptr() as *const u8
}

fn fmt_dec(mut v: usize, b: &mut [u8; 24]) -> usize {
    let mut at = b.len();
    if v == 0 {
        at -= 1;
        b[at] = b'0';
    } else {
        while v > 0 {
            at -= 1;
            b[at] = b'0' + (v % 10) as u8;
            v /= 10;
        }
    }
    at
}
