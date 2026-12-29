//! `awk`: a compact, no-heap awk subset for scripting and text reports.
//!
//! Supported language:
//!   - patterns: `/regex/`, any comparison/arithmetic expression, `BEGIN`, `END`
//!   - rules without an action default to printing `$0`
//!   - statements: `print [expr, ...]`, `var = expr`, `var += expr`, `next`
//!   - fields `$0`..`$127`, `NF`, `NR`, `FNR`, variables, `-v var=value`
//!   - expressions: numbers, "strings" (\\n \\t \\\\ \\"), + - * / %, comparisons,
//!     parentheses; comparisons are numeric when both sides look numeric
//!   - input: files or stdin (`-`), `-F sep` single-byte field separator
//!   - regex engine shared with grep/sed (`sed::compile_grep_re`)
//!
//! The implementation deliberately uses static arenas (no allocator) and
//! bounds every table so it is safe inside the kernel-less `nsh` host build.

use core::cell::UnsafeCell;
use super::sed::{compile_grep_re, re_is_match, ReProg};
use super::{Cmd, Sink, Stdin};
use crate::fs;

const AWK_HELP: &str =
"Usage: awk [-F fs] [-v var=val]... 'program' [file ...]\n\
Pattern scanning and processing language (compact Novus nsh subset).\n\
\n\
Supported: BEGIN/END blocks, /regex/ and expression patterns, print,\n\
assignments, next, $0/$n fields, NF/NR/FNR, -F and -v options.\n\
  -F fs           set the field separator to a single byte\n\
  -v var=val      set an initial variable value\n\
  --help          display this help and exit\n\
  --version       output version information and exit\n";

const PROG_MAX: usize = 4096;
const LINE_MAX: usize = 16384;
const MAX_RULES: usize = 16;
const MAX_RE: usize = 4;
const MAX_VARS: usize = 16;
const MAX_FIELDS: usize = 128;
const VAR_NAME: usize = 16;
const VAR_BUF: usize = 64;

struct Buf<const N: usize> { data: UnsafeCell<[u8; N]> }
unsafe impl<const N: usize> Sync for Buf<N> {}

static PROG: Buf<PROG_MAX> = Buf { data: UnsafeCell::new([0u8; PROG_MAX]) };
static LINE: Buf<LINE_MAX> = Buf { data: UnsafeCell::new([0u8; LINE_MAX]) };
struct ReStore { data: UnsafeCell<[ReProg; MAX_RE]> }
unsafe impl Sync for ReStore {}
static RES: ReStore = ReStore { data: UnsafeCell::new([ReProg::blank(false); MAX_RE]) };

#[derive(Clone, Copy)]
struct Var {
    name: [u8; VAR_NAME],
    nlen: u8,
    is_num: bool,
    num: i64,
    buf: [u8; VAR_BUF],
    blen: u8,
}

impl Var {
    const fn blank() -> Var {
        Var { name: [0u8; VAR_NAME], nlen: 0, is_num: false, num: 0,
              buf: [0u8; VAR_BUF], blen: 0 }
    }
}

struct State {
    vars: [Var; MAX_VARS],
    nvars: usize,
    rec: &'static [u8],
    fields: [(u16, u16); MAX_FIELDS],
    nf: usize,
    nr: i64,
    fnr: i64,
    fs: u8,
    ofs: [u8; 16],
    ofs_len: u8,
    ors: [u8; 16],
    ors_len: u8,
    next: bool,
}

impl State {
    fn new() -> State {
        let mut ofs = [0u8; 16];
        ofs[0] = b' ';
        let mut ors = [0u8; 16];
        ors[0] = b'\n';
        State {
            vars: [Var::blank(); MAX_VARS],
            nvars: 0,
            rec: b"",
            fields: [(0, 0); MAX_FIELDS],
            nf: 0,
            nr: 0,
            fnr: 0,
            fs: b' ',
            ofs,
            ofs_len: 1,
            ors,
            ors_len: 1,
            next: false,
        }
    }
    fn find_var(&self, name: &[u8]) -> Option<usize> {
        for i in 0..self.nvars {
            let v = &self.vars[i];
            if v.nlen as usize == name.len() && &v.name[..name.len()] == name {
                return Some(i);
            }
        }
        None
    }
    fn set_user(&mut self, name: &[u8], val: Val) {
        if name == b"OFS" || name == b"ORS" {
            let mut tmp = [0u8; 16];
            let n = decode_into(val, &mut tmp);
            if name == b"OFS" {
                self.ofs = tmp; self.ofs_len = n as u8;
            } else {
                self.ors = tmp; self.ors_len = n as u8;
            }
            return;
        }
        if name == b"FS" {
            let mut tmp = [0u8; 1];
            let n = decode_into(val, &mut tmp);
            if n > 0 { self.fs = tmp[0]; }
            return;
        }
        if name == b"NR" || name == b"FNR" || name == b"NF" {
            return;
        }
        let idx = if let Some(i) = self.find_var(name) {
            i
        } else {
            if self.nvars >= MAX_VARS { return; }
            let i = self.nvars;
            self.nvars += 1;
            let v = &mut self.vars[i];
            *v = Var::blank();
            let n = name.len().min(VAR_NAME - 1);
            v.name[..n].copy_from_slice(&name[..n]);
            v.nlen = n as u8;
            i
        };
        let v = &mut self.vars[idx];
        match val {
            Val::Num(n) => { v.is_num = true; v.num = n; }
            Val::Str(s) => {
                let n = s.len().min(VAR_BUF);
                v.buf[..n].copy_from_slice(&s[..n]);
                v.blen = n as u8;
                v.is_num = false;
            }
        }
    }
    fn get_var(&self, name: &[u8]) -> Val {
        if name == b"NR" { return Val::Num(self.nr); }
        if name == b"FNR" { return Val::Num(self.fnr); }
        if name == b"NF" { return Val::Num(self.nf as i64); }
        if name == b"OFS" {
            return Val::Str(unsafe { core::mem::transmute::<&[u8], &'static [u8]>(&self.ofs[..self.ofs_len as usize]) });
        }
        if name == b"ORS" {
            return Val::Str(unsafe { core::mem::transmute::<&[u8], &'static [u8]>(&self.ors[..self.ors_len as usize]) });
        }
        if let Some(i) = self.find_var(name) {
            let v = &self.vars[i];
            if v.is_num { Val::Num(v.num) }
            else {
                Val::Str(unsafe { core::mem::transmute::<&[u8], &'static [u8]>(&v.buf[..v.blen as usize]) })
            }
        } else {
            Val::Num(0)
        }
    }
    fn field(&self, n: usize) -> &'static [u8] {
        if n == 0 { return self.rec; }
        if n > self.nf || n > MAX_FIELDS { return b""; }
        let (s, l) = self.fields[n - 1];
        let a = s as usize;
        let b = a + l as usize;
        if b > self.rec.len() { return b""; }
        unsafe { core::mem::transmute::<&[u8], &'static [u8]>(&self.rec[a..b]) }
    }
    fn set_record(&mut self, line: &'static [u8], fs_sep: u8) {
        self.rec = line;
        self.nf = 0;
        if fs_sep == b' ' || fs_sep == b'\t' {
            let mut i = 0usize;
            while i < line.len() && self.nf < MAX_FIELDS {
                while i < line.len() && (line[i] == b' ' || line[i] == b'\t') { i += 1; }
                if i >= line.len() { break; }
                let s = i;
                while i < line.len() && line[i] != b' ' && line[i] != b'\t' { i += 1; }
                self.fields[self.nf] = (s as u16, (i - s) as u16);
                self.nf += 1;
            }
        } else if fs_sep == 0 {
            /* empty separator: every byte is a field */
            for i in 0..line.len().min(MAX_FIELDS) {
                self.fields[self.nf] = (i as u16, 1);
                self.nf += 1;
            }
        } else {
            let mut s = 0usize;
            let mut i = 0usize;
            loop {
                if i == line.len() || line[i] == fs_sep {
                    if self.nf < MAX_FIELDS {
                        self.fields[self.nf] = (s as u16, (i - s) as u16);
                        self.nf += 1;
                    }
                    if i == line.len() { break; }
                    s = i + 1;
                }
                i += 1;
            }
        }
    }
}

#[derive(Clone, Copy)]
enum Val { Num(i64), Str(&'static [u8]) }

fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }
fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }

fn decode_into(v: Val, dst: &mut [u8]) -> usize {
    match v {
        Val::Num(n) => {
            let mut tmp = [0u8; 24];
            let l = fmt_i64(n, &mut tmp);
            let k = l.min(dst.len());
            dst[..k].copy_from_slice(&tmp[..k]);
            k
        }
        Val::Str(s) => {
            let mut k = 0usize;
            let mut i = 0usize;
            while i < s.len() && k < dst.len() {
                if s[i] == b'\\' && i + 1 < s.len() {
                    let c = match s[i + 1] {
                        b'n' => b'\n', b't' => b'\t', b'r' => b'\r',
                        b'\\' => b'\\', b'"' => b'"',
                        other => other,
                    };
                    dst[k] = c; k += 1; i += 2;
                } else {
                    dst[k] = s[i]; k += 1; i += 1;
                }
            }
            k
        }
    }
}

fn emit_val(out: &mut dyn Sink, v: Val) {
    match v {
        Val::Num(n) => {
            let mut tmp = [0u8; 24];
            let l = fmt_i64(n, &mut tmp);
            out.write(&tmp[..l]);
        }
        Val::Str(s) => {
            let mut chunk = [0u8; 256];
            let mut k = 0usize;
            let mut i = 0usize;
            while i < s.len() {
                if s[i] == b'\\' && i + 1 < s.len() {
                    let c = match s[i + 1] {
                        b'n' => b'\n', b't' => b'\t', b'r' => b'\r',
                        b'\\' => b'\\', b'"' => b'"', other => other,
                    };
                    if k == chunk.len() { out.write(&chunk[..k]); k = 0; }
                    chunk[k] = c; k += 1; i += 2;
                } else {
                    if k == chunk.len() { out.write(&chunk[..k]); k = 0; }
                    chunk[k] = s[i]; k += 1; i += 1;
                }
            }
            if k > 0 { out.write(&chunk[..k]); }
        }
    }
}

fn fmt_i64(n: i64, dst: &mut [u8; 24]) -> usize {
    let mut i = dst.len();
    let neg = n < 0;
    let mut u = if neg { (n as i64).wrapping_neg() as u64 } else { n as u64 };
    if u == 0 { i -= 1; dst[i] = b'0'; }
    while u > 0 { i -= 1; dst[i] = b'0' + (u % 10) as u8; u /= 10; }
    if neg { i -= 1; dst[i] = b'-'; }
    let l = dst.len() - i;
    if i > 0 { dst.copy_within(i.., 0); }
    l
}

fn is_ident_start(c: u8) -> bool { c == b'_' || c.is_ascii_alphabetic() }
fn is_ident_ch(c: u8) -> bool { c == b'_' || c.is_ascii_alphanumeric() }

fn trim(s: &[u8]) -> &[u8] {
    let mut a = 0usize; let mut b = s.len();
    while a < b && (s[a] == b' ' || s[a] == b'\t' || s[a] == b'\n' || s[a] == b'\r') { a += 1; }
    while b > a && (s[b - 1] == b' ' || s[b - 1] == b'\t' || s[b - 1] == b'\n' || s[b - 1] == b'\r') { b -= 1; }
    &s[a..b]
}

fn parse_i64(s: &[u8]) -> (i64, bool) {
    let t = trim(s);
    if t.is_empty() { return (0, false); }
    let mut i = 0usize; let mut neg = false;
    if t[0] == b'-' { neg = true; i = 1; }
    if i >= t.len() { return (0, false); }
    let mut seen = false; let mut n: i64 = 0;
    while i < t.len() {
        if !t[i].is_ascii_digit() { return (0, false); }
        seen = true;
        n = n.saturating_mul(10).saturating_add((t[i] - b'0') as i64);
        i += 1;
    }
    if !seen { return (0, false); }
    (if neg { -n } else { n }, true)
}

fn to_num(v: Val) -> i64 {
    match v {
        Val::Num(n) => n,
        Val::Str(s) => {
            let (n, ok) = parse_i64(s);
            if ok { n } else { 0 }
        }
    }
}

fn val_eq(a: Val, b: Val) -> bool {
    match (a, b) {
        (Val::Num(x), Val::Num(y)) => x == y,
        (Val::Num(x), Val::Str(s)) | (Val::Str(s), Val::Num(x)) => parse_i64(s) == (x, true),
        (Val::Str(x), Val::Str(y)) => x == y,
    }
}

struct Parser<'a> {
    s: &'a [u8],
    i: usize,
}

impl<'a> Parser<'a> {
    fn skip_ws(&mut self) {
        while self.i < self.s.len() && (self.s[self.i] == b' ' || self.s[self.i] == b'\t') { self.i += 1; }
    }
    fn peek(&self) -> u8 { if self.i < self.s.len() { self.s[self.i] } else { 0 } }
    fn eat(&mut self, pat: &[u8]) -> bool {
        self.skip_ws();
        if self.s[self.i..].starts_with(pat) { self.i += pat.len(); true } else { false }
    }
    fn parse_expr(&mut self, st: &mut State) -> Val {
        self.parse_cmp(st)
    }
    fn parse_cmp(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_add(st);
        loop {
            self.skip_ws();
            let (op, len) = if self.s[self.i..].starts_with(b"==") { (b'=', 2) }
                else if self.s[self.i..].starts_with(b"!=") { (b'!', 2) }
                else if self.s[self.i..].starts_with(b"<=") { (b'l', 2) }
                else if self.s[self.i..].starts_with(b">=") { (b'g', 2) }
                else if self.peek() == b'<' { (b'<', 1) }
                else if self.peek() == b'>' { (b'>', 1) }
                else { break; };
            self.i += len;
            let r = self.parse_add(st);
            let res = match op {
                b'=' => val_eq(l, r),
                b'!' => !val_eq(l, r),
                b'<' => match (l, r) {
                    (Val::Num(x), Val::Num(y)) => x < y,
                    (Val::Num(x), Val::Str(s)) => x < to_num(Val::Str(s)),
                    (Val::Str(s), Val::Num(y)) => to_num(Val::Str(s)) < y,
                    (Val::Str(x), Val::Str(y)) => x < y,
                },
                b'>' => match (l, r) {
                    (Val::Num(x), Val::Num(y)) => x > y,
                    (Val::Num(x), Val::Str(s)) => x > to_num(Val::Str(s)),
                    (Val::Str(s), Val::Num(y)) => to_num(Val::Str(s)) > y,
                    (Val::Str(x), Val::Str(y)) => x > y,
                },
                b'l' => match (l, r) {
                    (Val::Num(x), Val::Num(y)) => x <= y,
                    (Val::Num(x), Val::Str(s)) => x <= to_num(Val::Str(s)),
                    (Val::Str(s), Val::Num(y)) => to_num(Val::Str(s)) <= y,
                    (Val::Str(x), Val::Str(y)) => x <= y,
                },
                _ => match (l, r) {
                    (Val::Num(x), Val::Num(y)) => x >= y,
                    (Val::Num(x), Val::Str(s)) => x >= to_num(Val::Str(s)),
                    (Val::Str(s), Val::Num(y)) => to_num(Val::Str(s)) >= y,
                    (Val::Str(x), Val::Str(y)) => x >= y,
                },
            };
            l = Val::Num(if res { 1 } else { 0 });
        }
        l
    }
    fn parse_add(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_mul(st);
        loop {
            self.skip_ws();
            if self.peek() == b'+' && !self.s[self.i..].starts_with(b"+=") {
                self.i += 1; let r = self.parse_mul(st); l = Val::Num(to_num(l).wrapping_add(to_num(r)));
            } else if self.peek() == b'-' {
                self.i += 1; let r = self.parse_mul(st); l = Val::Num(to_num(l).wrapping_sub(to_num(r)));
            } else { break; }
        }
        l
    }
    fn parse_mul(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_unary(st);
        loop {
            self.skip_ws();
            let c = self.peek();
            if c == b'*' || c == b'/' || c == b'%' {
                self.i += 1;
                let r = self.parse_unary(st);
                let a = to_num(l); let b = to_num(r);
                l = Val::Num(match c {
                    b'*' => a.wrapping_mul(b),
                    b'/' => if b == 0 { 0 } else { a / b },
                    _ => if b == 0 { 0 } else { a % b },
                });
            } else { break; }
        }
        l
    }
    fn parse_unary(&mut self, st: &mut State) -> Val {
        self.skip_ws();
        if self.peek() == b'-' { self.i += 1; return Val::Num(to_num(self.parse_unary(st)).wrapping_neg()); }
        if self.peek() == b'+' { self.i += 1; return self.parse_unary(st); }
        if self.peek() == b'!' { self.i += 1; let v = self.parse_unary(st); return Val::Num(if to_num(v) == 0 { 1 } else { 0 }); }
        self.parse_primary(st)
    }
    fn parse_primary(&mut self, st: &mut State) -> Val {
        self.skip_ws();
        if self.i >= self.s.len() { return Val::Num(0); }
        let c = self.s[self.i];
        if c == b'(' {
            self.i += 1;
            let v = self.parse_expr(st);
            self.skip_ws();
            if self.peek() == b')' { self.i += 1; }
            return v;
        }
        if c == b'"' {
            self.i += 1;
            let start = self.i;
            while self.i < self.s.len() {
                if self.s[self.i] == b'\\' && self.i + 1 < self.s.len() { self.i += 2; continue; }
                if self.s[self.i] == b'"' { break; }
                self.i += 1;
            }
            let end = self.i;
            if self.peek() == b'"' { self.i += 1; }
            return Val::Str(unsafe { core::mem::transmute::<&[u8], &'static [u8]>(&self.s[start..end]) });
        }
        if c == b'$' {
            self.i += 1;
            let idx: i64;
            self.skip_ws();
            if self.peek() == b'(' {
                self.i += 1;
                let v = self.parse_expr(st);
                self.skip_ws();
                if self.peek() == b')' { self.i += 1; }
                idx = to_num(v);
            } else if self.peek().is_ascii_digit() {
                let mut n: i64 = 0;
                while self.i < self.s.len() && self.s[self.i].is_ascii_digit() {
                    n = n.saturating_mul(10).saturating_add((self.s[self.i] - b'0') as i64);
                    self.i += 1;
                }
                idx = n;
            } else {
                let v = self.get_ident_val(st);
                idx = to_num(v);
            }
            let n = if idx < 0 { 0usize } else { idx as usize };
            return Val::Str(st.field(n));
        }
        if c.is_ascii_digit() {
            let mut n: i64 = 0;
            while self.i < self.s.len() && self.s[self.i].is_ascii_digit() {
                n = n.saturating_mul(10).saturating_add((self.s[self.i] - b'0') as i64);
                self.i += 1;
            }
            return Val::Num(n);
        }
        if is_ident_start(c) {
            return self.get_ident_val(st);
        }
        /* skip an unexpected byte so callers make progress */
        self.i += 1;
        Val::Num(0)
    }
    fn get_ident_val(&mut self, st: &State) -> Val {
        self.skip_ws();
        let start = self.i;
        while self.i < self.s.len() && is_ident_ch(self.s[self.i]) { self.i += 1; }
        if self.i == start { return Val::Num(0); }
        let name = &self.s[start..self.i];
        st.get_var(name)
    }
}

fn exec_block(st: &mut State, s: &'static [u8], start: usize, end: usize, out: &mut dyn Sink) {
    let mut p = Parser { s, i: start };
    while p.i < end && !st.next {
        while p.i < end && (s[p.i] == b' ' || s[p.i] == b'\t' || s[p.i] == b'\n' || s[p.i] == b'#' || s[p.i] == b';') {
            if s[p.i] == b'#' { while p.i < end && s[p.i] != b'\n' { p.i += 1; } }
            else { p.i += 1; }
        }
        if p.i >= end { break; }
        let stmt_start = p.i;
        /* keyword `next` */
        if s[p.i..end].starts_with(b"next") && (p.i + 4 >= end || !is_ident_ch(s[p.i + 4])) {
            st.next = true;
            return;
        }
        /* keyword `print` */
        if s[p.i..end].starts_with(b"print") && (p.i + 5 >= end || !is_ident_ch(s[p.i + 5])) {
            p.i += 5;
            /* print with no operand prints $0 */
            while p.i < end && (s[p.i] == b' ' || s[p.i] == b'\t') { p.i += 1; }
            let has_arg = p.i < end && s[p.i] != b'\n' && s[p.i] != b';' && s[p.i] != b'}' && s[p.i] != b'#';
            if !has_arg {
                emit_val(out, Val::Str(st.rec));
            } else {
                let mut first_arg = true;
                'args: loop {
                    p.skip_ws();
                    if !first_arg { out.write(&st.ofs[..st.ofs_len as usize]); }
                    first_arg = false;
                    /* adjacent primaries concatenate: `print NR ":" $0` */
                    loop {
                        let before = p.i;
                        let v = p.parse_expr(st);
                        emit_val(out, v);
                        p.skip_ws();
                        if p.i < end && s[p.i] == b',' { p.i += 1; continue 'args; }
                        if p.i < end && p.i > before {
                            let c = s[p.i];
                            if c == b'"' || c == b'$' || c == b'(' || c == b'_' || c.is_ascii_alphanumeric() {
                                continue;
                            }
                        }
                        break 'args;
                    }
                }
            }
            out.write(&st.ors[..st.ors_len as usize]);
            continue;
        }
        /* assignment: IDENT (=|+=) expr */
        if is_ident_start(p.peek()) {
            let save = p.i;
            let start_i = p.i;
            while p.i < end && is_ident_ch(s[p.i]) { p.i += 1; }
            let name = &s[start_i..p.i];
            p.skip_ws();
            let op = if p.i < end && s[p.i] == b'=' && !(p.i + 1 < end && s[p.i + 1] == b'=') {
                p.i += 1; 1u8
            } else if p.i + 1 < end && s[p.i] == b'+' && s[p.i + 1] == b'=' {
                p.i += 2; 2u8
            } else { 0u8 };
            if op != 0 {
                let v = p.parse_expr(st);
                let v = if op == 2 {
                    Val::Num(to_num(st.get_var(name)).wrapping_add(to_num(v)))
                } else { v };
                st.set_user(name, v);
                continue;
            }
            p.i = save;
        }
        /* expression statement: evaluate for side-effect-free scripts */
        if p.i < end && s[p.i] != b'\n' && s[p.i] != b';' && s[p.i] != b'}' {
            let _ = p.parse_expr(st);
        }
        /* guarantee progress */
        if p.i == stmt_start { p.i += 1; }
    }
}

#[derive(Clone, Copy)]
struct Rule {
    kind: u8, /* 0 normal, 1 BEGIN, 2 END */
    pat: (usize, usize),
    act: (usize, usize),
    re_idx: i32,
    has_act: bool,
}

fn find_block_end(s: &[u8], open: usize) -> Option<usize> {
    let mut depth = 0usize;
    let mut i = open;
    let mut in_str = false;
    while i < s.len() {
        let c = s[i];
        if in_str {
            if c == b'\\' && i + 1 < s.len() { i += 2; continue; }
            if c == b'"' { in_str = false; }
        } else if c == b'"' {
            in_str = true;
        } else if c == b'{' {
            depth += 1;
        } else if c == b'}' {
            depth -= 1;
            if depth == 0 { return Some(i); }
        }
        i += 1;
    }
    None
}

fn parse_prog(prog: &'static [u8], out: &mut dyn Sink) -> Option<([Rule; MAX_RULES], usize)> {
    let mut rules = [Rule { kind: 0, pat: (0, 0), act: (0, 0), re_idx: -1, has_act: false }; MAX_RULES];
    let mut nr = 0usize;
    let mut i = 0usize;
    let re_cell = unsafe { &mut *RES.data.get() };
    while i < prog.len() && nr < MAX_RULES {
        while i < prog.len() && (prog[i] == b' ' || prog[i] == b'\t' || prog[i] == b'\n' || prog[i] == b';' || prog[i] == b'#') {
            if prog[i] == b'#' { while i < prog.len() && prog[i] != b'\n' { i += 1; } }
            else { i += 1; }
        }
        if i >= prog.len() { break; }
        let mut kind = 0u8;
        if prog[i..].starts_with(b"BEGIN") && (i + 5 >= prog.len() || !is_ident_ch(prog[i + 5])) {
            kind = 1; i += 5;
        } else if prog[i..].starts_with(b"END") && (i + 3 >= prog.len() || !is_ident_ch(prog[i + 3])) {
            kind = 2; i += 3;
        }
        let pat_start;
        let pat_end;
        if kind != 0 {
            while i < prog.len() && (prog[i] == b' ' || prog[i] == b'\t' || prog[i] == b'\n') { i += 1; }
            pat_start = i; pat_end = i;
        } else {
            pat_start = i;
            let mut in_str = false;
            let mut in_re = false;
            let mut j = i;
            while j < prog.len() {
                let c = prog[j];
                if in_str {
                    if c == b'\\' && j + 1 < prog.len() { j += 2; continue; }
                    if c == b'"' { in_str = false; }
                } else if in_re {
                    if c == b'\\' && j + 1 < prog.len() { j += 2; continue; }
                    if c == b'/' { in_re = false; }
                } else if c == b'"' { in_str = true; }
                else if c == b'/' && j == pat_start { in_re = true; }
                else if c == b'{' || c == b'\n' || c == b';' { break; }
                j += 1;
            }
            pat_end = j;
            i = j;
        }
        if i < prog.len() && prog[i] == b'{' {
            let open = i;
            let Some(close) = find_block_end(prog, open) else {
                puts(out, "awk: syntax error: missing '}'\n");
                return None;
            };
            let mut re_idx = -1i32;
            if kind == 0 {
                let p = trim(&prog[pat_start..pat_end]);
                if p.len() >= 2 && p[0] == b'/' && p[p.len() - 1] == b'/' {
                    let slot = nr_with_re(&rules, nr);
                    if slot >= MAX_RE {
                        puts(out, "awk: too many regex patterns\n");
                        return None;
                    }
                    if let Err(e) = compile_grep_re(&p[1..p.len() - 1], false, &mut re_cell[slot] as *mut ReProg) {
                        puts(out, "awk: invalid regex: ");
                        puts(out, e);
                        puts(out, "\n");
                        return None;
                    }
                    re_idx = slot as i32;
                }
            }
            rules[nr] = Rule { kind, pat: (pat_start, pat_end), act: (open + 1, close), re_idx, has_act: true };
            nr += 1;
            i = close + 1;
        } else {
            /* no action block: default print (only meaningful for non-BEGIN) */
            if kind != 0 {
                puts(out, "awk: BEGIN/END requires an action block\n");
                return None;
            }
            let p = trim(&prog[pat_start..pat_end]);
            if p.is_empty() {
                puts(out, "awk: empty pattern\n");
                return None;
            }
            let mut re_idx = -1i32;
            if p.len() >= 2 && p[0] == b'/' && p[p.len() - 1] == b'/' {
                let slot = nr_with_re(&rules, nr);
                if slot >= MAX_RE {
                    puts(out, "awk: too many regex patterns\n");
                    return None;
                }
                if let Err(e) = compile_grep_re(&p[1..p.len() - 1], false, &mut re_cell[slot] as *mut ReProg) {
                    puts(out, "awk: invalid regex: ");
                    puts(out, e);
                    puts(out, "\n");
                    return None;
                }
                re_idx = slot as i32;
            }
            rules[nr] = Rule { kind: 0, pat: (pat_start, pat_end), act: (pat_start, pat_start), re_idx, has_act: false };
            nr += 1;
            i += 1;
        }
    }
    if nr == 0 { puts(out, "awk: empty program\n"); return None; }
    Some((rules, nr))
}

fn nr_with_re(rules: &[Rule; MAX_RULES], nr: usize) -> usize {
    let mut c = 0usize;
    for r in rules.iter().take(nr) {
        if r.re_idx >= 0 { c += 1; }
    }
    c
}

fn pattern_true(st: &mut State, rule: &Rule, prog: &'static [u8]) -> bool {
    if rule.re_idx >= 0 {
        let re_cell = unsafe { &*RES.data.get() };
        return re_is_match(&re_cell[rule.re_idx as usize], st.rec);
    }
    let p = trim(&prog[rule.pat.0..rule.pat.1]);
    if p.is_empty() { return true; }
    let mut parser = Parser { s: p, i: 0 };
    let v = parser.parse_expr(st);
    match v {
        Val::Num(n) => n != 0,
        Val::Str(s) => !s.is_empty(),
    }
}

fn process_record(st: &mut State, rules: &[Rule; MAX_RULES], nr: usize,
                  prog: &'static [u8], line: &[u8], out: &mut dyn Sink) {
    let line_static: &'static [u8] = unsafe { core::mem::transmute::<&[u8], &'static [u8]>(line) };
    st.set_record(line_static, st.fs);
    st.nr += 1;
    st.fnr += 1;
    st.next = false;
    for idx in 0..nr {
        if st.next { break; }
        let rule = rules[idx];
        if rule.kind != 0 { continue; }
        if !pattern_true(st, &rule, prog) { continue; }
        if rule.has_act {
            exec_block(st, prog, rule.act.0, rule.act.1, out);
        } else {
            emit_val(out, Val::Str(st.rec));
            out.write(&st.ors[..st.ors_len as usize]);
        }
    }
}

fn run_begin_end(st: &mut State, rules: &[Rule; MAX_RULES], nr: usize,
                 prog: &'static [u8], want_end: bool, out: &mut dyn Sink) {
    for idx in 0..nr {
        let rule = rules[idx];
        if (want_end && rule.kind == 2) || (!want_end && rule.kind == 1) {
            st.next = false;
            exec_block(st, prog, rule.act.0, rule.act.1, out);
        }
    }
}

fn read_stream_fd(fd: u64, st: &mut State, rules: &[Rule; MAX_RULES], nr: usize,
                  prog: &'static [u8], out: &mut dyn Sink) -> i32 {
    let mut chunk = [0u8; fs::IO_MAX];
    let line_buf = unsafe { &mut *LINE.data.get() };
    let mut used = 0usize;
    let mut rc = 0i32;
    loop {
        let r = fs::read(fd, &mut chunk);
        if r < 0 {
            rc = 2;
            break;
        }
        if r == 0 { break; }
        for &b in &chunk[..r as usize] {
            if b == b'\n' {
                process_record(st, rules, nr, prog, &line_buf[..used], out);
                used = 0;
            } else if used < LINE_MAX {
                line_buf[used] = b;
                used += 1;
            } else {
                puts(out, "awk: line too long\n");
                return 2;
            }
        }
    }
    if rc == 0 && used > 0 {
        process_record(st, rules, nr, prog, &line_buf[..used], out);
    }
    rc
}

fn read_stream_stdin(stdin: &mut Stdin, st: &mut State, rules: &[Rule; MAX_RULES], nr: usize,
                     prog: &'static [u8], out: &mut dyn Sink) -> i32 {
    let mut chunk = [0u8; 4096];
    let line_buf = unsafe { &mut *LINE.data.get() };
    let mut used = 0usize;
    loop {
        let r = stdin.read(&mut chunk);
        if r <= 0 { break; }
        for &b in &chunk[..r as usize] {
            if b == b'\n' {
                process_record(st, rules, nr, prog, &line_buf[..used], out);
                used = 0;
            } else if used < LINE_MAX {
                line_buf[used] = b;
                used += 1;
            } else {
                puts(out, "awk: line too long\n");
                return 2;
            }
        }
    }
    if used > 0 {
        process_record(st, rules, nr, prog, &line_buf[..used], out);
    }
    0
}

pub(super) fn cmd_awk(
    shell: &mut super::Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let _ = shell;
    let mut fs_sep = b' ';
    let mut st = State::new();
    let mut ops = [0usize; super::MAX_ARGS];
    let mut nops = 0usize;
    let mut prog_arg: Option<&[u8]> = None;
    let mut i = 1usize;
    let mut opts_done = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" {
            opts_done = true; i += 1; continue;
        }
        if !opts_done && a == b"--help" {
            puts(out, AWK_HELP);
            return 0;
        }
        if !opts_done && a == b"--version" {
            puts(out, "awk (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opts_done && a.len() >= 2 && a[0] == b'-' && a != b"-" {
            if a[1] == b'F' {
                let val = if a.len() > 2 { &a[2..] } else if i + 1 < cmd.argc {
                    i += 1; cmd.argv[i]
                } else {
                    puts(out, "awk: option requires an argument -- 'F'\n");
                    return 2;
                };
                if val.len() >= 2 && val[0] == b'\\' {
                    fs_sep = match val[1] { b't' => b'\t', b'n' => b'\n', other => other };
                } else if !val.is_empty() {
                    fs_sep = val[0];
                }
                i += 1; continue;
            }
            if a[1] == b'v' {
                let val = if a.len() > 2 { &a[2..] } else if i + 1 < cmd.argc {
                    i += 1; cmd.argv[i]
                } else {
                    puts(out, "awk: option requires an argument -- 'v'\n");
                    return 2;
                };
                if let Some(eq) = val.iter().position(|&c| c == b'=') {
                    let name = &val[..eq];
                    let raw = &val[eq + 1..];
                    let (num, isnum) = parse_i64(raw);
                    let owned: &'static [u8] = unsafe {
                        core::mem::transmute::<&[u8], &'static [u8]>(raw)
                    };
                    let v = if isnum { Val::Num(num) } else { Val::Str(owned) };
                    st.set_user(name, v);
                }
                i += 1; continue;
            }
            puts(out, "awk: unrecognized option '");
            putb(out, a);
            puts(out, "'\nTry 'awk --help' for more information.\n");
            return 2;
        }
        if prog_arg.is_none() {
            prog_arg = Some(a);
        } else if nops < super::MAX_ARGS {
            ops[nops] = i; nops += 1;
        }
        i += 1;
    }
    let Some(prog_in) = prog_arg else {
        puts(out, "Usage: awk [-F fs] [-v var=value] 'program' [file ...]\n");
        puts(out, "Try 'awk --help' for more information.\n");
        return 2;
    };
    if prog_in.len() > PROG_MAX - 1 {
        puts(out, "awk: program too long\n");
        return 2;
    }
    st.fs = fs_sep;
    let prog_static: &'static [u8] = unsafe {
        let p = &mut *PROG.data.get();
        p[..prog_in.len()].copy_from_slice(prog_in);
        core::mem::transmute::<&[u8], &'static [u8]>(&p[..prog_in.len()])
    };
    let Some((rules, nr)) = parse_prog(prog_static, out) else { return 2; };
    run_begin_end(&mut st, &rules, nr, prog_static, false, out);
    let mut status = 0i32;
    if nops == 0 {
        status = read_stream_stdin(stdin, &mut st, &rules, nr, prog_static, out);
    } else {
        for k in 0..nops {
            let fname = cmd.argv[ops[k]];
            st.fnr = 0;
            if fname == b"-" {
                let r = read_stream_stdin(stdin, &mut st, &rules, nr, prog_static, out);
                if r != 0 { status = r; }
            } else {
                let path = super::to_str(fname);
                match fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY) {
                    Ok(fd) => {
                        let r = read_stream_fd(fd, &mut st, &rules, nr, prog_static, out);
                        fs::close(fd);
                        if r != 0 { status = r; }
                    }
                    Err(code) => {
                        puts(out, "awk: can't open file ");
                        putb(out, fname);
                        puts(out, " (");
                        puts(out, super::csplit::errno_text(code));
                        puts(out, ")\n");
                        status = 2;
                    }
                }
            }
        }
    }
    run_begin_end(&mut st, &rules, nr, prog_static, true, out);
    status
}
