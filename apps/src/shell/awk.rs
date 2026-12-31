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
use super::sed::{compile_grep_re, re_find, re_is_match, ReProg};
use super::{Cmd, Sink, Stdin};
use crate::fs;

const AWK_HELP: &str =
"Usage: awk [-F fs] [-v var=val]... [-f progfile] 'program' [file ...]\n\
Pattern scanning and processing language (compact Novus nsh subset).\n\
\n\
Supported: BEGIN/END blocks, /regex/ and expression patterns, print/printf,\n\
if/else, for/while/do, break/continue/next, ?: and &&/||, assignments,\n\
$0/$n fields, FS/OFS/ORS/RS/NF/NR/FNR, -F and -v options.\n\
  -F fs           set the field separator to a single byte\n\
  -v var=val      set an initial variable value\n\
  --help          display this help and exit\n\
  --version       output version information and exit\n";

const PROG_MAX: usize = 4096;
const LINE_MAX: usize = 16384;
const MAX_RULES: usize = 16;
const MAX_RE: usize = 8;
const MAX_VARS: usize = 16;
const MAX_FIELDS: usize = 128;
const VAR_NAME: usize = 16;
const VAR_BUF: usize = 64;

struct Buf<const N: usize> { data: UnsafeCell<[u8; N]> }
unsafe impl<const N: usize> Sync for Buf<N> {}

static PROG: Buf<PROG_MAX> = Buf { data: UnsafeCell::new([0u8; PROG_MAX]) };
static LINE: Buf<LINE_MAX> = Buf { data: UnsafeCell::new([0u8; LINE_MAX]) };
/* Rewritten records alternate between these two buffers, so rebuilding a
 * record after `$n = ...` never overwrites field bytes it is still reading. */
static REC_A: Buf<LINE_MAX> = Buf { data: UnsafeCell::new([0u8; LINE_MAX]) };
static REC_B: Buf<LINE_MAX> = Buf { data: UnsafeCell::new([0u8; LINE_MAX]) };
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
    flow: u8,
    concat: [[u8; 128]; 8],
    concat_next: usize,
    rec_which: u8, /* 0 = LINE, 1 = REC_A, 2 = REC_B */
    argc: i64,
    rstart: i64,
    rlength: i64,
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
            flow: 0,
            concat: [[0u8; 128]; 8],
            concat_next: 0,
            rec_which: 0,
            argc: 1,
            rstart: 0,
            rlength: -1,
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
        if name == b"ARGC" { return Val::Num(self.argc); }
        if name == b"RSTART" { return Val::Num(self.rstart); }
        if name == b"RLENGTH" { return Val::Num(self.rlength); }
        if name == b"FS" {
            return Val::Str(unsafe { core::mem::transmute::<&[u8], &'static [u8]>(core::slice::from_ref(&self.fs)) });
        }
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
            match name {
                b"RS" => Val::Str(b"\n"),
                b"SUBSEP" => Val::Str(b"\x1c"),
                b"OFMT" | b"CONVFMT" => Val::Str(b"%.6g"),
                _ => Val::Num(0),
            }
        }
    }
    fn stash(&mut self, bytes: &[u8]) -> Val {
        let slot = self.concat_next % self.concat.len();
        self.concat_next = self.concat_next.wrapping_add(1);
        let n = bytes.len().min(128);
        self.concat[slot][..n].copy_from_slice(&bytes[..n]);
        let s: &'static [u8] = unsafe {
            core::mem::transmute::<&[u8], &'static [u8]>(&self.concat[slot][..n])
        };
        Val::Str(s)
    }
    fn concat_vals(&mut self, a: Val, b: Val) -> Val {
        let mut ab = [0u8; 128];
        let mut bb = [0u8; 128];
        let an = val_raw_into(a, &mut ab);
        let bn = val_raw_into(b, &mut bb);
        let mut out = [0u8; 128];
        let n = (an + bn).min(128);
        out[..an.min(n)].copy_from_slice(&ab[..an.min(n)]);
        if n > an {
            out[an..n].copy_from_slice(&bb[..n - an]);
        }
        self.stash(&out[..n])
    }
    fn call_func(&mut self, name: &[u8], args: &[Val]) -> Val {
        let mut tmp = [0u8; 256];
        match name {
            b"length" => {
                if args.is_empty() {
                    Val::Num(self.rec.len() as i64)
                } else {
                    Val::Num(decode_into(args[0], &mut tmp) as i64)
                }
            }
            b"int" => Val::Num(to_num(if args.is_empty() { Val::Num(0) } else { args[0] })),
            b"toupper" | b"tolower" => {
                let n = decode_into(if args.is_empty() { Val::Num(0) } else { args[0] }, &mut tmp);
                for b in tmp[..n].iter_mut() {
                    if name == b"toupper" { *b = b.to_ascii_uppercase(); }
                    else { *b = b.to_ascii_lowercase(); }
                }
                self.stash(&tmp[..n])
            }
            b"substr" => {
                if args.len() < 2 { return Val::Str(b""); }
                let n = decode_into(args[0], &mut tmp);
                let mut start = to_num(args[1]);
                if start < 1 { start = 1; }
                let idx = (start - 1) as usize;
                if idx >= n { return Val::Str(b""); }
                let mut len = n - idx;
                if args.len() >= 3 {
                    let l = to_num(args[2]);
                    if l < 0 { len = 0; }
                    else { len = (l as usize).min(len); }
                }
                self.stash(&tmp[idx..idx + len])
            }
            b"index" => {
                if args.len() < 2 { return Val::Num(0); }
                let mut sb = [0u8; 256];
                let mut tb = [0u8; 256];
                let sn = decode_into(args[0], &mut sb);
                let tn = decode_into(args[1], &mut tb);
                if tn == 0 { return Val::Num(1); }
                let mut pos = 0usize;
                let mut found = 0i64;
                while pos + tn <= sn {
                    if &sb[pos..pos + tn] == &tb[..tn] {
                        found = pos as i64 + 1;
                        break;
                    }
                    pos += 1;
                }
                Val::Num(found)
            }
            b"match" => {
                if args.len() < 2 {
                    self.rstart = 0; self.rlength = -1;
                    return Val::Num(0);
                }
                let mut sb = [0u8; 256];
                let mut pb = [0u8; 128];
                let sn = decode_into(args[0], &mut sb);
                let pn = decode_into(args[1], &mut pb);
                let re_cell = unsafe { &mut *RES.data.get() };
                let slot = MAX_RE - 1;
                if compile_grep_re(&pb[..pn], false, &mut re_cell[slot] as *mut ReProg).is_ok() {
                    if let Some((s, e)) = re_find(&re_cell[slot], &sb[..sn]) {
                        self.rstart = s as i64 + 1;
                        self.rlength = (e - s) as i64;
                        return Val::Num(self.rstart);
                    }
                }
                self.rstart = 0;
                self.rlength = -1;
                Val::Num(0)
            }
            _ => Val::Num(0),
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
        self.rec_which = 0;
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

    /// Assign `$n = value`. Rebuild `$0` from all fields separated by the
    /// current OFS, grow NF when assigning past the end, and re-split when
    /// assigning `$0`. This is what makes `OFS="-"; $1=$1; print` work.
    fn set_field(&mut self, idx: usize, val: Val) {
        let mut tmp = [0u8; VAR_BUF];
        let vn = decode_into(val, &mut tmp);
        if idx > MAX_FIELDS { return; }
        if idx == 0 {
            let which = if self.rec_which == 1 { 2u8 } else { 1u8 };
            let ptr = unsafe {
                let cell = if which == 1 { &mut *REC_A.data.get() } else { &mut *REC_B.data.get() };
                cell.as_mut_ptr()
            };
            let n = vn.min(LINE_MAX);
            for j in 0..n { unsafe { *ptr.add(j) = tmp[j]; } }
            let line: &'static [u8] = unsafe {
                core::mem::transmute::<&[u8], &'static [u8]>(core::slice::from_raw_parts(ptr, n))
            };
            self.rec_which = which;
            self.set_record(line, self.fs);
            /* set_record resets rec_which to 0 because LINE is its usual
             * source; this record lives in the alternate buffer instead. */
            self.rec_which = which;
            return;
        }
        let which = if self.rec_which == 1 { 2u8 } else { 1u8 };
        let ptr = unsafe {
            let cell = if which == 1 { &mut *REC_A.data.get() } else { &mut *REC_B.data.get() };
            cell.as_mut_ptr()
        };
        let new_nf = if idx > self.nf { idx } else { self.nf };
        let mut nf_meta = [(0u16, 0u16); MAX_FIELDS];
        let mut out = 0usize;
        let copy = |src: &[u8], out: &mut usize| {
            for &b in src {
                if *out < LINE_MAX {
                    unsafe { *ptr.add(*out) = b; }
                    *out += 1;
                }
            }
        };
        for i in 1..=new_nf {
            if i > 1 {
                for &b in &self.ofs[..self.ofs_len as usize] {
                    if out < LINE_MAX {
                        unsafe { *ptr.add(out) = b; }
                        out += 1;
                    }
                }
            }
            let start = out;
            if i == idx {
                copy(&tmp[..vn], &mut out);
            } else if i <= self.nf {
                let f = self.field(i);
                copy(f, &mut out);
            }
            let len = out - start;
            nf_meta[i - 1] = (start as u16, len as u16);
        }
        let rec: &'static [u8] = unsafe {
            core::mem::transmute::<&[u8], &'static [u8]>(core::slice::from_raw_parts(ptr, out))
        };
        self.rec = rec;
        self.rec_which = which;
        self.nf = new_nf;
        self.fields[..new_nf].copy_from_slice(&nf_meta[..new_nf]);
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

fn val_raw_into(v: Val, dst: &mut [u8]) -> usize {
    match v {
        Val::Num(n) => {
            let mut tmp = [0u8; 24];
            let l = fmt_i64(n, &mut tmp);
            let k = l.min(dst.len());
            dst[..k].copy_from_slice(&tmp[..k]);
            k
        }
        Val::Str(s) => {
            let k = s.len().min(dst.len());
            dst[..k].copy_from_slice(&s[..k]);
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

fn runtime_re_match(pat: &[u8], text: &[u8]) -> bool {
    let re_cell = unsafe { &mut *RES.data.get() };
    let slot = MAX_RE - 1;
    if compile_grep_re(pat, false, &mut re_cell[slot] as *mut ReProg).is_err() {
        return false;
    }
    re_is_match(&re_cell[slot], text)
}

fn kw_at(s: &[u8], i: usize, end: usize, kw: &[u8]) -> bool {
    i + kw.len() <= end && &s[i..i + kw.len()] == kw
        && (i + kw.len() >= end || !is_ident_ch(s[i + kw.len()]))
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

fn truthy(v: Val) -> bool {
    match v {
        Val::Num(n) => n != 0,
        Val::Str(s) => !s.is_empty(),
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
        let cond = self.parse_or(st);
        self.skip_ws();
        if self.peek() == b'?' {
            self.i += 1;
            let t = self.parse_expr(st);
            self.skip_ws();
            if self.peek() == b':' { self.i += 1; }
            let f = self.parse_expr(st);
            return if truthy(cond) { t } else { f };
        }
        cond
    }
    fn parse_or(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_and(st);
        loop {
            self.skip_ws();
            if self.s[self.i..].starts_with(b"||") {
                self.i += 2;
                let r = self.parse_and(st);
                l = Val::Num(if truthy(l) || truthy(r) { 1 } else { 0 });
            } else { break; }
        }
        l
    }
    fn parse_and(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_cmp(st);
        loop {
            self.skip_ws();
            if self.s[self.i..].starts_with(b"&&") {
                self.i += 2;
                let r = self.parse_cmp(st);
                l = Val::Num(if truthy(l) && truthy(r) { 1 } else { 0 });
            } else { break; }
        }
        l
    }
    fn parse_cmp(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_concat(st);
        loop {
            self.skip_ws();
            if self.s[self.i..].starts_with(b"!~") || self.peek() == b'~' {
                let neg = self.s[self.i..].starts_with(b"!~");
                self.i += if neg { 2 } else { 1 };
                self.skip_ws();
                let mut pat = [0u8; 128];
                let plen;
                if self.peek() == b'/' {
                    self.i += 1;
                    let start = self.i;
                    while self.i < self.s.len() {
                        if self.s[self.i] == b'\\' && self.i + 1 < self.s.len() { self.i += 2; continue; }
                        if self.s[self.i] == b'/' { break; }
                        self.i += 1;
                    }
                    let end = self.i;
                    if self.peek() == b'/' { self.i += 1; }
                    plen = (end - start).min(128);
                    pat[..plen].copy_from_slice(&self.s[start..start + plen]);
                } else {
                    let rv = self.parse_concat(st);
                    plen = decode_into(rv, &mut pat);
                }
                let mut txt = [0u8; VAR_BUF];
                let tlen = decode_into(l, &mut txt);
                let hit = runtime_re_match(&pat[..plen], &txt[..tlen]);
                l = Val::Num(if hit != neg { 1 } else { 0 });
                continue;
            }
            let (op, len) = if self.s[self.i..].starts_with(b"==") { (b'=', 2) }
                else if self.s[self.i..].starts_with(b"!=") { (b'!', 2) }
                else if self.s[self.i..].starts_with(b"<=") { (b'l', 2) }
                else if self.s[self.i..].starts_with(b">=") { (b'g', 2) }
                else if self.peek() == b'<' { (b'<', 1) }
                else if self.peek() == b'>' { (b'>', 1) }
                else { break; };
            self.i += len;
            let r = self.parse_concat(st);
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
    fn parse_concat(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_add(st);
        loop {
            self.skip_ws();
            if self.i >= self.s.len() { break; }
            let c = self.peek();
            let starts = c == b'"' || c == b'$' || c == b'('
                || c.is_ascii_digit() || is_ident_start(c);
            if !starts { break; }
            let before = self.i;
            let r = self.parse_add(st);
            if self.i == before { break; }
            l = st.concat_vals(l, r);
        }
        l
    }
    fn parse_add(&mut self, st: &mut State) -> Val {
        let mut l = self.parse_mul(st);
        loop {
            self.skip_ws();
            if self.peek() == b'+' && !self.s[self.i..].starts_with(b"+=") {
                self.i += 1; let r = self.parse_mul(st); l = Val::Num(to_num(l).wrapping_add(to_num(r)));
            } else if self.peek() == b'-' && !self.s[self.i..].starts_with(b"-=") {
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
            if c == b'*' && self.s[self.i..].starts_with(b"**") { break; }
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
    fn parse_pow(&mut self, st: &mut State) -> Val {
        let l = self.parse_primary(st);
        self.skip_ws();
        if self.peek() == b'^' || self.s[self.i..].starts_with(b"**") {
            if self.peek() == b'^' { self.i += 1; } else { self.i += 2; }
            let r = self.parse_unary(st);
            return Val::Num(ipow(to_num(l), to_num(r)));
        }
        l
    }
    fn parse_unary(&mut self, st: &mut State) -> Val {
        self.skip_ws();
        if self.peek() == b'-' && !self.s[self.i..].starts_with(b"--") {
            self.i += 1;
            return Val::Num(to_num(self.parse_unary(st)).wrapping_neg());
        }
        if self.peek() == b'+' && !self.s[self.i..].starts_with(b"++") {
            self.i += 1;
            return self.parse_unary(st);
        }
        if self.peek() == b'!' {
            self.i += 1;
            let v = self.parse_unary(st);
            return Val::Num(if truthy(v) { 0 } else { 1 });
        }
        if self.peek() == b'+' && self.s[self.i..].starts_with(b"++") {
            self.i += 2;
            self.parse_inc(st, 1);
            return Val::Num(0);
        }
        self.parse_pow(st)
    }
    fn parse_inc(&mut self, st: &mut State, delta: i64) -> Val {
        self.skip_ws();
        let start = self.i;
        while self.i < self.s.len() && is_ident_ch(self.s[self.i]) { self.i += 1; }
        if self.i == start { return Val::Num(0); }
        let name = &self.s[start..self.i];
        let old = to_num(st.get_var(name));
        st.set_user(name, Val::Num(old.wrapping_add(delta)));
        Val::Num(old)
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
            if self.i < self.s.len() && self.s[self.i] == b'.' {
                self.i += 1;
                while self.i < self.s.len() && self.s[self.i].is_ascii_digit() {
                    self.i += 1;
                }
            }
            return Val::Num(n);
        }
        if is_ident_start(c) {
            let save = self.i;
            let start = self.i;
            while self.i < self.s.len() && is_ident_ch(self.s[self.i]) { self.i += 1; }
            let end = self.i;
            let name = &self.s[start..end];
            self.skip_ws();
            if self.peek() == b'(' {
                self.i += 1;
                let mut args = [Val::Num(0); 4];
                let mut nargs = 0usize;
                loop {
                    self.skip_ws();
                    if self.peek() == b')' { self.i += 1; break; }
                    if self.i >= self.s.len() { break; }
                    let v = self.parse_expr(st);
                    if nargs < 4 { args[nargs] = v; nargs += 1; }
                    self.skip_ws();
                    if self.peek() == b',' { self.i += 1; continue; }
                    if self.peek() == b')' { self.i += 1; }
                    break;
                }
                return st.call_func(name, &args[..nargs]);
            }
            if name == b"length" {
                return Val::Num(st.rec.len() as i64);
            }
            if self.i + 1 < self.s.len() && self.s[self.i] == b'+' && self.s[self.i + 1] == b'+' {
                self.i += 2;
                let old = to_num(st.get_var(name));
                st.set_user(name, Val::Num(old.wrapping_add(1)));
                return Val::Num(old);
            }
            if self.i + 1 < self.s.len() && self.s[self.i] == b'-' && self.s[self.i + 1] == b'-' {
                self.i += 2;
                let old = to_num(st.get_var(name));
                st.set_user(name, Val::Num(old.wrapping_sub(1)));
                return Val::Num(old);
            }
            self.i = save;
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

fn ipow(mut base: i64, mut exp: i64) -> i64 {
    if exp < 0 { return 0; }
    let mut r: i64 = 1;
    while exp > 0 {
        if exp & 1 != 0 { r = r.wrapping_mul(base); }
        exp >>= 1;
        base = base.wrapping_mul(base);
    }
    r
}

fn skip_stmt_gap(s: &[u8], mut i: usize, end: usize) -> usize {
    while i < end {
        match s[i] {
            b' ' | b'\t' | b'\n' | b'\r' | b';' => i += 1,
            b'#' => { while i < end && s[i] != b'\n' { i += 1; } }
            _ => break,
        }
    }
    i
}

fn find_pair(s: &[u8], open: usize, open_c: u8, close_c: u8) -> Option<usize> {
    if open >= s.len() || s[open] != open_c { return None; }
    let mut depth = 0i32;
    let mut i = open;
    let mut in_str = false;
    while i < s.len() {
        let c = s[i];
        if in_str {
            if c == b'\\' && i + 1 < s.len() { i += 2; continue; }
            if c == b'"' { in_str = false; }
        } else if c == b'"' { in_str = true; }
        else if c == open_c { depth += 1; }
        else if c == close_c {
            depth -= 1;
            if depth == 0 { return Some(i); }
        }
        i += 1;
    }
    None
}

fn stmt_range_end(s: &[u8], start: usize, end: usize) -> usize {
    let mut i = start;
    while i < end && (s[i] == b' ' || s[i] == b'\t' || s[i] == b'\n' || s[i] == b'\r') { i += 1; }
    if i >= end { return end; }
    if s[i] == b'{' {
        return match find_block_end(&s[..end], i) { Some(c) => c + 1, None => end };
    }
    let mut depth = 0i32;
    let mut in_str = false;
    while i < end {
        let c = s[i];
        if in_str {
            if c == b'\\' && i + 1 < end { i += 2; continue; }
            if c == b'"' { in_str = false; }
        } else if c == b'"' { in_str = true; }
        else if c == b'(' || c == b'[' { depth += 1; }
        else if c == b')' || c == b']' { if depth > 0 { depth -= 1; } }
        else if depth == 0 && (c == b';' || c == b'\n') { break; }
        i += 1;
    }
    i
}

fn exec_stmt_or_block(st: &mut State, s: &'static [u8], start: usize, end: usize, out: &mut dyn Sink) {
    let mut a = start;
    while a < end && (s[a] == b' ' || s[a] == b'\t' || s[a] == b'\n' || s[a] == b'\r') { a += 1; }
    if a < end && s[a] == b'{' {
        if let Some(c) = find_block_end(&s[..end], a) {
            exec_block(st, s, a + 1, c, out);
        }
    } else {
        exec_block(st, s, start, end, out);
    }
}

fn awk_fmt_argc(fmt: &[u8]) -> usize {
    let mut n = 0usize;
    let mut k = 0usize;
    while k < fmt.len() {
        if fmt[k] != b'%' { k += 1; continue; }
        k += 1;
        if k >= fmt.len() { break; }
        if fmt[k] == b'%' { k += 1; continue; }
        while k < fmt.len() && matches!(fmt[k], b'-' | b'+' | b' ' | b'#' | b'0') { k += 1; }
        if k < fmt.len() && fmt[k] == b'*' { k += 1; n += 1; }
        else { while k < fmt.len() && fmt[k].is_ascii_digit() { k += 1; } }
        if k < fmt.len() && fmt[k] == b'.' {
            k += 1;
            if k < fmt.len() && fmt[k] == b'*' { k += 1; n += 1; }
            else { while k < fmt.len() && fmt[k].is_ascii_digit() { k += 1; } }
        }
        while k < fmt.len() && matches!(fmt[k], b'h' | b'l' | b'L' | b'j' | b'z' | b't') { k += 1; }
        if k < fmt.len() { k += 1; n += 1; }
    }
    n
}

fn eval_simple(st: &mut State, src: &'static [u8], _out: &mut dyn Sink) {
    let s = trim(src);
    if s.is_empty() { return; }
    let mut p = Parser { s, i: 0 };
    p.skip_ws();
    let c = p.peek();
    if (c == b'+' && s[p.i..].starts_with(b"++")) || (c == b'-' && s[p.i..].starts_with(b"--")) {
        let delta = if c == b'+' { 1 } else { -1 };
        p.i += 2;
        p.parse_inc(st, delta);
        return;
    }
    if c == b'$' {
        p.i += 1;
        p.skip_ws();
        let idx: i64;
        if p.peek() == b'(' {
            p.i += 1;
            let v = p.parse_expr(st);
            p.skip_ws();
            if p.peek() == b')' { p.i += 1; }
            idx = to_num(v);
        } else if p.peek().is_ascii_digit() {
            let mut n: i64 = 0;
            while p.i < s.len() && s[p.i].is_ascii_digit() {
                n = n.saturating_mul(10).saturating_add((s[p.i] - b'0') as i64);
                p.i += 1;
            }
            idx = n;
        } else {
            idx = to_num(p.get_ident_val(st));
        }
        let n = if idx < 0 { 0usize } else { idx as usize };
        p.skip_ws();
        if p.i + 1 < s.len() && p.peek() == b'+' && s[p.i + 1] == b'+' {
            let old = to_num(Val::Str(st.field(n)));
            st.set_field(n, Val::Num(old.wrapping_add(1)));
            return;
        }
        if p.i + 1 < s.len() && p.peek() == b'-' && s[p.i + 1] == b'-' {
            let old = to_num(Val::Str(st.field(n)));
            st.set_field(n, Val::Num(old.wrapping_sub(1)));
            return;
        }
        if p.peek() == b'=' && !(p.i + 1 < s.len() && s[p.i + 1] == b'=') {
            p.i += 1;
            let v = p.parse_expr(st);
            st.set_field(n, v);
            return;
        }
        if p.i + 1 < s.len()
            && (p.peek() == b'+' || p.peek() == b'-' || p.peek() == b'*' || p.peek() == b'/')
            && s[p.i + 1] == b'='
        {
            let op = p.peek();
            p.i += 2;
            let v = to_num(p.parse_expr(st));
            let old = to_num(Val::Str(st.field(n)));
            let res = match op {
                b'+' => old.wrapping_add(v),
                b'-' => old.wrapping_sub(v),
                b'*' => old.wrapping_mul(v),
                _ => if v == 0 { 0 } else { old / v },
            };
            st.set_field(n, Val::Num(res));
            return;
        }
        return;
    }
    if is_ident_start(c) {
        let save = p.i;
        while p.i < s.len() && is_ident_ch(s[p.i]) { p.i += 1; }
        let name = &s[save..p.i];
        p.skip_ws();
        if p.i + 1 < s.len() && p.peek() == b'+' && s[p.i + 1] == b'+' {
            let old = to_num(st.get_var(name));
            st.set_user(name, Val::Num(old.wrapping_add(1)));
            return;
        }
        if p.i + 1 < s.len() && p.peek() == b'-' && s[p.i + 1] == b'-' {
            let old = to_num(st.get_var(name));
            st.set_user(name, Val::Num(old.wrapping_sub(1)));
            return;
        }
        if p.peek() == b'=' && !(p.i + 1 < s.len() && s[p.i + 1] == b'=') {
            p.i += 1;
            let v = p.parse_expr(st);
            st.set_user(name, v);
            return;
        }
        if p.i + 1 < s.len() && (p.peek() == b'+' || p.peek() == b'-' || p.peek() == b'*' || p.peek() == b'/')
            && s[p.i + 1] == b'=' {
            let op = p.peek();
            p.i += 2;
            let v = to_num(p.parse_expr(st));
            let old = to_num(st.get_var(name));
            let res = match op {
                b'+' => old.wrapping_add(v),
                b'-' => old.wrapping_sub(v),
                b'*' => old.wrapping_mul(v),
                _ => if v == 0 { 0 } else { old / v },
            };
            st.set_user(name, Val::Num(res));
            return;
        }
    }
    let mut p = Parser { s, i: 0 };
    let _ = p.parse_expr(st);
}

fn awk_fix_char_args(fmt: &[u8], vals: &[Val], argbufs: &mut [[u8; 128]; 8],
                     arglens: &mut [usize; 8], argc: usize) {
    let mut idx = 0usize;
    let mut k = 0usize;
    while k < fmt.len() {
        if fmt[k] != b'%' { k += 1; continue; }
        k += 1;
        if k >= fmt.len() { break; }
        if fmt[k] == b'%' { k += 1; continue; }
        while k < fmt.len() && matches!(fmt[k], b'-' | b'+' | b' ' | b'#' | b'0') { k += 1; }
        if k < fmt.len() && fmt[k] == b'*' { k += 1; idx += 1; }
        else { while k < fmt.len() && fmt[k].is_ascii_digit() { k += 1; } }
        if k < fmt.len() && fmt[k] == b'.' {
            k += 1;
            if k < fmt.len() && fmt[k] == b'*' { k += 1; idx += 1; }
            else { while k < fmt.len() && fmt[k].is_ascii_digit() { k += 1; } }
        }
        while k < fmt.len() && matches!(fmt[k], b'h' | b'l' | b'L' | b'j' | b'z' | b't') { k += 1; }
        if k < fmt.len() {
            let conv = fmt[k];
            k += 1;
            if conv == b'c' && idx < argc {
                if let Val::Num(n) = vals[idx] {
                    argbufs[idx][0] = (n & 0xff) as u8;
                    arglens[idx] = 1;
                }
            }
            idx += 1;
        }
    }
}

fn exec_block(st: &mut State, s: &'static [u8], start: usize, end: usize, out: &mut dyn Sink) {
    let mut p = Parser { s, i: start };
    while p.i < end && !st.next && st.flow == 0 {
        p.i = skip_stmt_gap(s, p.i, end);
        if p.i >= end { break; }
        let stmt_start = p.i;
        if kw_at(s, p.i, end, b"next") {
            st.next = true;
            return;
        }
        if kw_at(s, p.i, end, b"break") {
            st.flow = 1;
            return;
        }
        if kw_at(s, p.i, end, b"continue") {
            st.flow = 2;
            return;
        }
        if kw_at(s, p.i, end, b"printf") {
            p.i += 6;
            p.skip_ws();
            if p.i >= end || s[p.i] == b'\n' || s[p.i] == b';' || s[p.i] == b'}' {
                continue;
            }
            let fv = p.parse_expr(st);
            let mut fbuf = [0u8; 128];
            let flen = decode_into(fv, &mut fbuf);
            let mut argbufs = [[0u8; 128]; 8];
            let mut arglens = [0usize; 8];
            let mut argvals = [Val::Num(0); 8];
            let mut argc = 0usize;
            loop {
                p.skip_ws();
                if p.i < end && s[p.i] == b',' {
                    p.i += 1;
                    if argc < 8 {
                        let av = p.parse_expr(st);
                        argvals[argc] = av;
                        arglens[argc] = decode_into(av, &mut argbufs[argc]);
                        argc += 1;
                    } else {
                        let _ = p.parse_expr(st);
                    }
                } else { break; }
            }
            awk_fix_char_args(&fbuf[..flen], &argvals, &mut argbufs, &mut arglens, argc);
            let mut refs: [&[u8]; 8] = [b""; 8];
            for k in 0..argc { refs[k] = &argbufs[k][..arglens[k]]; }
            let use_args = argc.min(awk_fmt_argc(&fbuf[..flen]));
            super::cmds::printf_format(&fbuf[..flen], &refs[..use_args], out);
            continue;
        }
        if kw_at(s, p.i, end, b"print") {
            p.i += 5;
            while p.i < end && (s[p.i] == b' ' || s[p.i] == b'\t') { p.i += 1; }
            let has_arg = p.i < end && s[p.i] != b'\n' && s[p.i] != b';' && s[p.i] != b'}' && s[p.i] != b'#';
            if !has_arg {
                emit_val(out, Val::Str(st.rec));
            } else {
                let mut first_arg = true;
                loop {
                    p.skip_ws();
                    if !first_arg { out.write(&st.ofs[..st.ofs_len as usize]); }
                    first_arg = false;
                    let v = p.parse_expr(st);
                    emit_val(out, v);
                    p.skip_ws();
                    if p.i < end && s[p.i] == b',' { p.i += 1; continue; }
                    break;
                }
            }
            out.write(&st.ors[..st.ors_len as usize]);
            continue;
        }
        if kw_at(s, p.i, end, b"if") {
            p.i += 2;
            p.skip_ws();
            let close = if p.peek() == b'(' { find_pair(s, p.i, b'(', b')') } else { None };
            let close = match close { Some(c) if c < end => c, _ => { p.i = stmt_start + 2; continue; } };
            let cond_s: &'static [u8] = &s[p.i + 1..close];
            let mut cp = Parser { s: cond_s, i: 0 };
            let cond = truthy(cp.parse_expr(st));
            let body_start = close + 1;
            let body_end = stmt_range_end(s, body_start, end);
            if cond {
                exec_stmt_or_block(st, s, body_start, body_end, out);
            }
            if st.next { p.i = body_end; continue; }
            let q = skip_stmt_gap(s, body_end, end);
            if kw_at(s, q, end, b"else") {
                let es = skip_stmt_gap(s, q + 4, end);
                let ee = stmt_range_end(s, es, end);
                if !cond {
                    exec_stmt_or_block(st, s, es, ee, out);
                }
                p.i = ee;
            } else {
                p.i = body_end;
            }
            continue;
        }
        if kw_at(s, p.i, end, b"for") {
            p.i += 3;
            p.skip_ws();
            if p.peek() != b'(' { continue; }
            let close = match find_pair(s, p.i, b'(', b')') {
                Some(c) if c < end => c,
                _ => { p.i += 1; continue; }
            };
            let open = p.i + 1;
            let mut parts = [(0usize, 0usize); 3];
            let mut part = 0usize;
            let mut ps = open;
            let mut depth = 0i32;
            let mut in_str = false;
            let mut j = open;
            while j < close {
                let c = s[j];
                if in_str {
                    if c == b'\\' && j + 1 < close { j += 2; continue; }
                    if c == b'"' { in_str = false; }
                } else if c == b'"' { in_str = true; }
                else if c == b'(' { depth += 1; }
                else if c == b')' { if depth > 0 { depth -= 1; } }
                else if c == b';' && depth == 0 && part < 2 {
                    parts[part] = (ps, j);
                    part += 1;
                    ps = j + 1;
                }
                j += 1;
            }
            if part < 3 { parts[part] = (ps, close); }
            let init: &'static [u8] = &s[parts[0].0..parts[0].1];
            let cond_a: &'static [u8] = &s[parts[1].0..parts[1].1];
            let step: &'static [u8] = &s.get(parts[2].0.min(close)..parts[2].1.min(close)).unwrap_or(b"");
            let body_start = close + 1;
            let body_end = stmt_range_end(s, body_start, end);
            eval_simple(st, init, out);
            let mut guard = 0usize;
            while guard < 100000 {
                guard += 1;
                let mut cp = Parser { s: cond_a, i: 0 };
                if !truthy(cp.parse_expr(st)) { break; }
                exec_stmt_or_block(st, s, body_start, body_end, out);
                if st.next { break; }
                if st.flow == 1 { st.flow = 0; break; }
                if st.flow == 2 { st.flow = 0; }
                eval_simple(st, step, out);
            }
            p.i = body_end;
            continue;
        }
        if kw_at(s, p.i, end, b"do") {
            p.i += 2;
            let body_start = p.i;
            let body_end = stmt_range_end(s, body_start, end);
            let q = skip_stmt_gap(s, body_end, end);
            if !kw_at(s, q, end, b"while") { p.i = body_end.max(stmt_start + 2); continue; }
            let mut wp = q + 5;
            while wp < end && (s[wp] == b' ' || s[wp] == b'\t') { wp += 1; }
            if wp >= end || s[wp] != b'(' { p.i = body_end.max(stmt_start + 2); continue; }
            let close = match find_pair(&s[..end], wp, b'(', b')') {
                Some(c) => c,
                None => { p.i = body_end.max(stmt_start + 2); continue; }
            };
            let cond_a: &'static [u8] = &s[wp + 1..close];
            let mut guard = 0usize;
            loop {
                guard += 1;
                if guard > 100000 { break; }
                exec_stmt_or_block(st, s, body_start, body_end, out);
                if st.next { break; }
                if st.flow == 1 { st.flow = 0; break; }
                if st.flow == 2 { st.flow = 0; }
                let mut cp = Parser { s: cond_a, i: 0 };
                if !truthy(cp.parse_expr(st)) { break; }
            }
            p.i = close + 1;
            continue;
        }
        if kw_at(s, p.i, end, b"while") {
            p.i += 5;
            p.skip_ws();
            if p.peek() != b'(' { continue; }
            let close = match find_pair(s, p.i, b'(', b')') {
                Some(c) if c < end => c,
                _ => { p.i += 1; continue; }
            };
            let cond_a: &'static [u8] = &s[p.i + 1..close];
            let body_start = close + 1;
            let body_end = stmt_range_end(s, body_start, end);
            let mut guard = 0usize;
            while guard < 100000 {
                guard += 1;
                let mut cp = Parser { s: cond_a, i: 0 };
                if !truthy(cp.parse_expr(st)) { break; }
                exec_stmt_or_block(st, s, body_start, body_end, out);
                if st.next { break; }
                if st.flow == 1 { st.flow = 0; break; }
                if st.flow == 2 { st.flow = 0; }
            }
            p.i = body_end;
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
            } else if p.i + 1 < end && s[p.i] == b'-' && s[p.i + 1] == b'=' {
                p.i += 2; 3u8
            } else { 0u8 };
            if op != 0 {
                let v = p.parse_expr(st);
                let v = if op == 2 {
                    Val::Num(to_num(st.get_var(name)).wrapping_add(to_num(v)))
                } else if op == 3 {
                    Val::Num(to_num(st.get_var(name)).wrapping_sub(to_num(v)))
                } else { v };
                st.set_user(name, v);
                continue;
            }
            p.i = save;
        }
        let stmt_end = stmt_range_end(s, p.i, end);
        let stmt: &'static [u8] = &s[p.i..stmt_end.max(p.i)];
        eval_simple(st, stmt, out);
        p.i = stmt_end.max(p.i);
        if p.i == stmt_start { p.i += 1; }
    }
}

#[derive(Clone, Copy)]
struct Rule {
    kind: u8, /* 0 normal, 1 BEGIN, 2 END */
    pat: (usize, usize),
    act: (usize, usize),
    re_idx: i32,
    re_neg: bool,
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
    let mut rules = [Rule { kind: 0, pat: (0, 0), act: (0, 0), re_idx: -1, re_neg: false, has_act: false }; MAX_RULES];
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
            let mut re_neg = false;
            if kind == 0 {
                let mut p = trim(&prog[pat_start..pat_end]);
                if p.starts_with(b"!") {
                    re_neg = true;
                    p = trim(&p[1..]);
                }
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
                } else {
                    re_neg = false;
                }
            }
            rules[nr] = Rule { kind, pat: (pat_start, pat_end), act: (open + 1, close), re_idx, re_neg, has_act: true };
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
            let mut re_neg = false;
            let mut p = p;
            if p.starts_with(b"!") {
                re_neg = true;
                p = trim(&p[1..]);
            }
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
            } else {
                re_neg = false;
            }
            rules[nr] = Rule { kind: 0, pat: (pat_start, pat_end), act: (pat_start, pat_start), re_idx, re_neg, has_act: false };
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
        let hit = re_is_match(&re_cell[rule.re_idx as usize], st.rec);
        return hit != rule.re_neg;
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
    st.flow = 0;
    for idx in 0..nr {
        if st.next { break; }
        let rule = rules[idx];
        if rule.kind != 0 { continue; }
        if !pattern_true(st, &rule, prog) { continue; }
        if rule.has_act {
            st.flow = 0;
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
            st.flow = 0;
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
    let mut fs_sep = b' ';
    let mut st = State::new();
    let mut ops = [0usize; super::MAX_ARGS];
    let mut nops = 0usize;
    let mut prog_arg: Option<&[u8]> = None;
    let mut saw_f = false;
    let mut prog_len = 0usize;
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
            if a[1] == b'f' {
                let val = if a.len() > 2 { &a[2..] } else if i + 1 < cmd.argc {
                    i += 1; cmd.argv[i]
                } else {
                    puts(out, "awk: option requires an argument -- 'f'\n");
                    return 2;
                };
                let mut abs = [0u8; super::PATH_MAX];
                let an = shell.abs_path(val, &mut abs);
                let path = super::to_str(&abs[..an]);
                match fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY) {
                    Ok(fd) => {
                        let p = unsafe { &mut *PROG.data.get() };
                        loop {
                            let mut chunk = [0u8; 512];
                            let r = fs::read(fd, &mut chunk);
                            if r < 0 {
                                fs::close(fd);
                                puts(out, "awk: read error on ");
                                putb(out, val);
                                puts(out, "\n");
                                return 2;
                            }
                            if r == 0 { break; }
                            let rn = r as usize;
                            if prog_len + rn > PROG_MAX - 2 {
                                fs::close(fd);
                                puts(out, "awk: program too long\n");
                                return 2;
                            }
                            p[prog_len..prog_len + rn].copy_from_slice(&chunk[..rn]);
                            prog_len += rn;
                        }
                        fs::close(fd);
                        if prog_len > 0 && p[prog_len - 1] != b'\n' && prog_len < PROG_MAX - 1 {
                            p[prog_len] = b'\n';
                            prog_len += 1;
                        }
                    }
                    Err(code) => {
                        puts(out, "awk: can't open file ");
                        putb(out, val);
                        puts(out, " (");
                        puts(out, super::csplit::errno_text(code));
                        puts(out, ")\n");
                        return 2;
                    }
                }
                saw_f = true;
                i += 1; continue;
            }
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
                st.fs = fs_sep;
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
        if !saw_f && prog_arg.is_none() {
            prog_arg = Some(a);
        } else if nops < super::MAX_ARGS {
            ops[nops] = i; nops += 1;
        }
        i += 1;
    }
    let prog_static: &'static [u8];
    if saw_f {
        prog_static = unsafe {
            let p = &*PROG.data.get();
            core::mem::transmute::<&[u8], &'static [u8]>(&p[..prog_len])
        };
    } else {
        let Some(prog_in) = prog_arg else {
            puts(out, "Usage: awk [-F fs] [-v var=value] [-f progfile] 'program' [file ...]\n");
            puts(out, "Try 'awk --help' for more information.\n");
            return 2;
        };
        if prog_in.len() > PROG_MAX - 1 {
            puts(out, "awk: program too long\n");
            return 2;
        }
        prog_static = unsafe {
            let p = &mut *PROG.data.get();
            p[..prog_in.len()].copy_from_slice(prog_in);
            core::mem::transmute::<&[u8], &'static [u8]>(&p[..prog_in.len()])
        };
    }
    st.argc = 1 + nops as i64;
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
                let mut abs = [0u8; super::PATH_MAX];
                let an = shell.abs_path(fname, &mut abs);
                let path = super::to_str(&abs[..an]);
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
