//! Self-contained C/C++ compiler for the Novus OS shell (`cc` / `c++`).
//!
//! `no_std`, allocator-free, and independent of shell/kernel types except a
//! tiny `FileIo` trait for `#include "..."`.  Pipeline:
//! source -> line preprocessor -> token stream -> single-pass recursive
//! descent parser + x86_64 code generator -> frozen NUC V1.0 image.
//!
//! Generated programs use the NUC syscall ABI (`write=2`, `yield=1`,
//! `exit=60`) and a built-in runtime (`puts`, `printf`, `putchar`, `strlen`,
//! `strcmp`, `strcpy`, `memset`, `memcpy`, `atoi`, `print_int`).

#![allow(dead_code)]

pub const SRC_MAX: usize = 16384;
pub const EXP_MAX: usize = 65536;
pub const TOK_MAX: usize = 8192;
pub const TEXT_MAX: usize = 32768;
pub const DATA_MAX: usize = 16384;
pub const RO_MAX: usize = 8192;
pub const OUT_MAX: usize = 65536;
pub const PATH_MAX: usize = 240;

const TEXT_VA: u64 = 0x0040_0000;
const RODATA_VA: u64 = 0x0060_0000;
const DATA_VA: u64 = 0x0070_0000;

const TK_EOF: u8 = 0;
const TK_ID: u8 = 1;
const TK_NUM: u8 = 2;
const TK_STR: u8 = 3;
const TK_CHAR: u8 = 4;
const TK_PUNC: u8 = 5;

const B_VOID: u8 = 0;
const B_CHAR: u8 = 1;
const B_SHORT: u8 = 2;
const B_INT: u8 = 3;
const B_LONG: u8 = 4;
const B_STRUCT: u8 = 5;
const B_PTR: u8 = 6;
const B_ARRAY: u8 = 7;

const MAX_STRUCTS: usize = 32;
const MAX_FIELDS: usize = 12;
const MAX_LOCALS: usize = 96;
const MAX_FUNCS: usize = 96;
const MAX_GLOBALS: usize = 128;
const MAX_FIXUPS: usize = 512;
const MAX_MACROS: usize = 64;
const MAX_TYPEDEFS: usize = 32;

pub trait FileIo {
    fn read_file(&mut self, path: &str, out: &mut [u8]) -> Option<usize>;
}

pub trait DiagSink {
    fn diag(&mut self, msg: &[u8]);
}

#[derive(Clone, Copy)]
pub struct Ty {
    pub base: u8,
    pub size: u32,
    pub signed: bool,
    pub sid: u8,
    pub elem_base: u8,
    pub elem_size: u32,
    pub elem_sid: u8,
    pub is_array: bool,
    pub array_len: u32,
}

impl Ty {
    pub const fn zero() -> Ty {
        Ty { base: B_VOID, size: 1, signed: false, sid: 0,
             elem_base: B_VOID, elem_size: 0, elem_sid: 0,
             is_array: false, array_len: 0 }
    }
    pub const fn plain(base: u8, size: u32, signed: bool) -> Ty {
        let mut t = Ty::zero();
        t.base = base;
        t.size = size;
        t.signed = signed;
        t
    }
}

fn ptr_to(t: Ty) -> Ty {
    Ty {
        base: B_PTR, size: 8, signed: false, sid: 0,
        elem_base: if t.is_array { t.elem_base } else { t.base },
        elem_size: if t.is_array { t.elem_size } else { t.size },
        elem_sid: if t.is_array { t.elem_sid } else { t.sid },
        is_array: false, array_len: 0,
    }
}

fn ptr_to_ty(t: Ty) -> Ty {
    let mut e = Ty::zero();
    e.base = t.elem_base;
    e.size = if t.elem_size == 0 { 1 } else { t.elem_size };
    e.signed = true;
    e.sid = t.elem_sid;
    if e.base == B_PTR { e.elem_size = 8; }
    e
}

fn decay(t: Ty) -> Ty {
    if t.is_array {
        Ty { base: B_PTR, size: 8, signed: false, sid: 0,
             elem_base: t.elem_base, elem_size: t.elem_size,
             elem_sid: t.elem_sid, is_array: false, array_len: 0 }
    } else {
        t
    }
}

#[derive(Clone, Copy)]
struct Token { kind: u8, start: u32, len: u32, line: u32 }
const ZTOK: Token = Token { kind: TK_EOF, start: 0, len: 0, line: 1 };

#[derive(Clone, Copy)]
struct Macro { name: [u8; 24], nlen: u16, val: [u8; 120], vlen: u16 }
const ZMACRO: Macro = Macro { name: [0; 24], nlen: 0, val: [0; 120], vlen: 0 };

#[derive(Clone, Copy)]
struct FieldDef { name: [u8; 24], nlen: u16, ty: Ty, off: u32 }
const ZFIELD: FieldDef = FieldDef { name: [0; 24], nlen: 0, ty: Ty::zero(), off: 0 };

#[derive(Clone, Copy)]
struct StructDef {
    name: [u8; 24], nlen: u16,
    fields: [FieldDef; MAX_FIELDS], nf: u16,
    size: u32, complete: bool, used: bool,
}
const ZSTRUCT: StructDef = StructDef {
    name: [0; 24], nlen: 0, fields: [ZFIELD; MAX_FIELDS], nf: 0,
    size: 0, complete: false, used: false,
};

#[derive(Clone, Copy)]
struct VarDef { name: [u8; 24], nlen: u16, ty: Ty, off: i64, used: bool }
const ZVAR: VarDef = VarDef { name: [0; 24], nlen: 0, ty: Ty::zero(), off: 0, used: false };

#[derive(Clone, Copy)]
struct FuncDef { name: [u8; 24], nlen: u16, off: u32, size: u32, defined: bool }
const ZFUNC: FuncDef = FuncDef { name: [0; 24], nlen: 0, off: 0, size: 0, defined: false };

#[derive(Clone, Copy)]
struct Fixup { off: u32, name: [u8; 24], nlen: u16 }
const ZFIX: Fixup = Fixup { off: 0, name: [0; 24], nlen: 0 };

#[derive(Clone, Copy)]
struct TypeName { name: [u8; 24], nlen: u16, ty: Ty }
const ZTYPENAME: TypeName = TypeName { name: [0; 24], nlen: 0, ty: Ty::zero() };

#[derive(Clone, Copy)]
struct Val { ty: Ty, lval: bool }

struct Compiler {
    exp: [u8; EXP_MAX], exp_len: usize,
    toks: [Token; TOK_MAX], ntoks: usize, pos: usize,

    inc_bufs: [[u8; SRC_MAX]; 4],
    macros: [Macro; MAX_MACROS], nmacros: usize,
    cond_parent: [bool; 16], cond_taken: [bool; 16], cond_active: [bool; 16],
    cond_depth: usize,
    once_paths: [[u8; 64]; 16], once_lens: [u8; 16], nonce: usize,

    write_nr: u8,
    text: [u8; TEXT_MAX], text_len: usize,
    ro: [u8; RO_MAX], ro_len: usize,
    data: [u8; DATA_MAX], data_len: usize,
    entry_off: u32,

    structs: [StructDef; MAX_STRUCTS], nstructs: usize,
    typedefs: [TypeName; MAX_TYPEDEFS], ntypedefs: usize,
    enums: [[u8; 24]; 64], enum_vals: [i64; 64], nenum: usize,
    funcs: [FuncDef; MAX_FUNCS], nfuncs: usize,
    globals: [VarDef; MAX_GLOBALS], nglobals: usize,
    locals: [VarDef; MAX_LOCALS], nlocals: usize,
    fixups: [Fixup; MAX_FIXUPS], nfixups: usize,

    frame_size: i32,
    cur_ret_ty: Ty,
    ret_patches: [u32; 128], nret_patches: usize,
    brk_patches: [u32; 128], brk_depth: [u16; 128], nbrk: usize,
    cont_patches: [u32; 128], cont_depth: [u16; 128], ncont: usize,
    loop_depth: u16,

    err: [u8; 128], err_len: usize, err_line: u32, has_err: bool,
}

static mut CC: Compiler = Compiler {
    exp: [0; EXP_MAX], exp_len: 0,
    toks: [ZTOK; TOK_MAX], ntoks: 0, pos: 0,
    inc_bufs: [[0; SRC_MAX]; 4],
    macros: [ZMACRO; MAX_MACROS], nmacros: 0,
    cond_parent: [false; 16], cond_taken: [false; 16], cond_active: [false; 16],
    cond_depth: 0,
    once_paths: [[0; 64]; 16], once_lens: [0; 16], nonce: 0,
    write_nr: 2,
    text: [0; TEXT_MAX], text_len: 0,
    ro: [0; RO_MAX], ro_len: 0,
    data: [0; DATA_MAX], data_len: 0,
    entry_off: 0,
    structs: [ZSTRUCT; MAX_STRUCTS], nstructs: 0,
    typedefs: [ZTYPENAME; MAX_TYPEDEFS], ntypedefs: 0,
    enums: [[0; 24]; 64], enum_vals: [0; 64], nenum: 0,
    funcs: [ZFUNC; MAX_FUNCS], nfuncs: 0,
    globals: [ZVAR; MAX_GLOBALS], nglobals: 0,
    locals: [ZVAR; MAX_LOCALS], nlocals: 0,
    fixups: [ZFIX; MAX_FIXUPS], nfixups: 0,
    frame_size: 0,
    cur_ret_ty: Ty::zero(),
    ret_patches: [0; 128], nret_patches: 0,
    brk_patches: [0; 128], brk_depth: [0; 128], nbrk: 0,
    cont_patches: [0; 128], cont_depth: [0; 128], ncont: 0,
    loop_depth: 0,
    err: [0; 128], err_len: 0, err_line: 0, has_err: false,
};

const PRELUDE: &[u8] = b"\
typedef unsigned long size_t;
typedef long ssize_t;
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long int64_t;
typedef unsigned long uint64_t;
long write(long fd, char *buf, long len);
void exit(long code);
void yield();
long __raw_serial_write(long fd, char *buf, long len);
long __raw_open(char *path, long flags);
long __raw_write_fd(long fd, char *buf, long len);
char __nuc_p1[] = \"/tmp/.novus_nuc_out\";
char __nuc_p2[] = \"/temp/.novus_nuc_out\";
char __nuc_p3[] = \"/.novus_nuc_out\";
long __rt_out_fd = -1;
long __rt_write(long fd, char *buf, long len) {
    if (fd == 1) {
        if (__rt_out_fd < 0) {
            long f = 0;
            f = __raw_open(__nuc_p1, 1);
            if (f < 0) { f = __raw_open(__nuc_p2, 1); }
            if (f < 0) { f = __raw_open(__nuc_p3, 1); }
            __rt_out_fd = f;
        }
        if (__rt_out_fd >= 0) { return __raw_write_fd(__rt_out_fd, buf, len); }
        return __raw_serial_write(1, buf, len);
    }
    return __raw_serial_write(fd, buf, len);
}
long __rt_strlen(char *s) {
    long n = 0;
    while (s[n] != 0) { n = n + 1; }
    return n;
}
long __rt_puts(char *s) {
    long n = 0;
    n = __rt_strlen(s);
    write(1, s, n);
    write(1, \"\\n\", 1);
    return n + 1;
}
long __rt_putchar(long c) {
    char b = 0;
    b = c;
    write(1, &b, 1);
    return c;
}
long __rt_strcmp(char *a, char *b) {
    long i = 0;
    while (a[i] != 0 && b[i] != 0) {
        if (a[i] != b[i]) { return a[i] - b[i]; }
        i = i + 1;
    }
    return a[i] - b[i];
}
char *__rt_strcpy(char *d, char *s) {
    long i = 0;
    while (s[i] != 0) { d[i] = s[i]; i = i + 1; }
    d[i] = 0;
    return d;
}
long __rt_strncmp(char *a, char *b, long n) {
    long i = 0;
    while (i < n) {
        if (a[i] != b[i] || a[i] == 0) { return a[i] - b[i]; }
        i = i + 1;
    }
    return 0;
}
void *__rt_memset(void *p, long c, long n) {
    char *q = 0;
    long i = 0;
    q = p;
    while (i < n) { q[i] = c; i = i + 1; }
    return p;
}
void *__rt_memcpy(void *d, void *s, long n) {
    char *a = 0;
    char *b = 0;
    long i = 0;
    a = d;
    b = s;
    while (i < n) { a[i] = b[i]; i = i + 1; }
    return d;
}
long __rt_atoi(char *s) {
    long i = 0;
    long sign = 1;
    long v = 0;
    if (s[0] == '-') { sign = -1; i = 1; }
    while (s[i] >= '0' && s[i] <= '9') { v = v * 10 + (s[i] - '0'); i = i + 1; }
    return v * sign;
}
void __rt_print_int(long v) {
    char buf[24];
    long i = 0;
    if (v == 0) { __rt_putchar('0'); return; }
    if (v < 0) { __rt_putchar('-'); v = -v; }
    while (v > 0) {
        buf[i] = (char)(48 + v % 10);
        v = v / 10;
        i = i + 1;
    }
    while (i > 0) {
        i = i - 1;
        __rt_putchar(buf[i]);
    }
}
char __rt_hexdig(long v) {
    v = v & 15;
    if (v < 10) { return (char)(48 + v); }
    return (char)(87 + v);
}
void __rt_print_hex(long v) {
    char buf[24];
    long i = 0;
    if (v == 0) { __rt_putchar('0'); return; }
    while (v != 0) {
        buf[i] = __rt_hexdig(v);
        v = v >> 4;
        i = i + 1;
    }
    while (i > 0) { i = i - 1; __rt_putchar(buf[i]); }
}
long __rt_printf(char *fmt, long a0, long a1, long a2, long a3, long a4) {
    long i = 0;
    long ai = 0;
    long v = 0;
    char c = 0;
    while (fmt[i] != 0) {
        if (fmt[i] != '%') { __rt_putchar(fmt[i]); i = i + 1; }
        else {
            i = i + 2;
            c = fmt[i - 1];
            if (c == 'd' || c == 'i' || c == 'u' || c == 'x') {
                if (ai == 0) { v = a0; }
                else if (ai == 1) { v = a1; }
                else if (ai == 2) { v = a2; }
                else if (ai == 3) { v = a3; }
                else { v = a4; }
                ai = ai + 1;
                if (c == 'x') { __rt_print_hex(v); } else { __rt_print_int(v); }
            } else if (c == 's') {
                if (ai == 0) { v = a0; }
                else if (ai == 1) { v = a1; }
                else if (ai == 2) { v = a2; }
                else if (ai == 3) { v = a3; }
                else { v = a4; }
                ai = ai + 1;
                write(1, (char *)v, __rt_strlen((char *)v));
            } else if (c == 'c') {
                if (ai == 0) { v = a0; }
                else if (ai == 1) { v = a1; }
                else if (ai == 2) { v = a2; }
                else if (ai == 3) { v = a3; }
                else { v = a4; }
                ai = ai + 1;
                __rt_putchar(v);
            } else if (c == '%') { __rt_putchar('%'); }
            else { __rt_putchar(c); }
        }
    }
    return i;
}
";

const RUNTIME_MAP: &[(&[u8], &[u8])] = &[
    (b"write", b"__rt_write"),
    (b"puts", b"__rt_puts"),
    (b"putchar", b"__rt_putchar"),
    (b"strlen", b"__rt_strlen"),
    (b"strcmp", b"__rt_strcmp"),
    (b"strncmp", b"__rt_strncmp"),
    (b"strcpy", b"__rt_strcpy"),
    (b"memset", b"__rt_memset"),
    (b"memcpy", b"__rt_memcpy"),
    (b"atoi", b"__rt_atoi"),
    (b"printf", b"__rt_printf"),
    (b"print_int", b"__rt_print_int"),
];

impl Compiler {
    fn err_set(&mut self, msg: &[u8], line: u32) {
        if self.has_err { return; }
        self.has_err = true;
        self.err_line = line;
        let n = msg.len().min(self.err.len());
        self.err[..n].copy_from_slice(&msg[..n]);
        self.err_len = n;
    }
    fn tok_line(&self, i: usize) -> u32 {
        if i < self.ntoks { self.toks[i].line } else { 0 }
    }
    fn err_tok(&mut self, msg: &[u8]) {
        let line = self.tok_line(self.pos);
        self.err_set(msg, line);
    }
    fn tok_slice(&self, i: usize) -> &[u8] {
        if i >= self.ntoks { return b""; }
        let t = self.toks[i];
        let s = t.start as usize;
        let e = s + t.len as usize;
        &self.exp[s..e]
    }
    fn tok(&self) -> &[u8] { self.tok_slice(self.pos) }
    fn tok_kind(&self) -> u8 {
        if self.pos < self.ntoks { self.toks[self.pos].kind } else { TK_EOF }
    }
    fn at_eof(&self) -> bool { self.pos >= self.ntoks || self.toks[self.pos].kind == TK_EOF }
    fn is_punc(&self, s: &[u8]) -> bool { self.tok_kind() == TK_PUNC && self.tok() == s }
    fn eat_punc(&mut self, s: &[u8]) -> bool {
        if self.is_punc(s) { self.pos += 1; true } else { false }
    }
    fn expect_punc(&mut self, s: &[u8]) -> bool {
        if self.eat_punc(s) { true } else {
            let mut msg = [0u8; 96];
            let p = b"expected '";
            let mut k = 0usize;
            while k < p.len() { msg[k] = p[k]; k += 1; }
            for &c in s.iter().take(8) { msg[k] = c; k += 1; }
            msg[k] = b'\''; k += 1;
            let got = self.tok();
            let g = b" got '";
            for &c in g { msg[k] = c; k += 1; }
            let gn = got.len().min(20);
            for x in 0..gn { msg[k] = got[x]; k += 1; }
            msg[k] = b'\''; k += 1;
            self.err_set(&msg[..k], self.tok_line(self.pos));
            false
        }
    }
    fn is_id(&self, s: &[u8]) -> bool { self.tok_kind() == TK_ID && self.tok() == s }
    fn eat_id(&mut self, s: &[u8]) -> bool {
        if self.is_id(s) { self.pos += 1; true } else { false }
    }
    fn take_name(&mut self, to: &mut [u8; 24], nlen: &mut u16) -> bool {
        if self.tok_kind() != TK_ID { self.err_tok(b"expected identifier"); return false; }
        let t = self.tok();
        if t.len() > 23 { self.err_tok(b"identifier too long"); return false; }
        let n = t.len();
        let mut tmp = [0u8; 24];
        tmp[..n].copy_from_slice(t);
        *to = tmp;
        *nlen = n as u16;
        self.pos += 1;
        true
    }
    fn name_eq(name: &[u8], nlen: u16, s: &[u8]) -> bool {
        nlen as usize == s.len() && &name[..s.len()] == s
    }

    // ---------------- preprocessor ----------------
    fn exp_push(&mut self, b: u8) -> bool {
        if self.exp_len >= EXP_MAX {
            self.err_set(b"preprocessed source too large", 0);
            return false;
        }
        self.exp[self.exp_len] = b;
        self.exp_len += 1;
        true
    }
    fn exp_push_bytes(&mut self, s: &[u8]) -> bool {
        for &b in s { if !self.exp_push(b) { return false; } }
        true
    }
    fn macro_find(&self, name: &[u8]) -> Option<usize> {
        let mut i = 0;
        while i < self.nmacros {
            let m = self.macros[i];
            if m.nlen as usize == name.len() && &m.name[..name.len()] == name {
                return Some(i);
            }
            i += 1;
        }
        None
    }
    fn macro_define(&mut self, name: &[u8], val: &[u8]) {
        if name.is_empty() || name.len() > 23 { return; }
        let idx = match self.macro_find(name) {
            Some(i) => i,
            None => {
                if self.nmacros >= MAX_MACROS { return; }
                let i = self.nmacros;
                self.nmacros += 1;
                self.macros[i] = ZMACRO;
                i
            }
        };
        self.macros[idx].nlen = name.len() as u16;
        for i in 0..name.len() { self.macros[idx].name[i] = name[i]; }
        let n = val.len().min(119);
        self.macros[idx].vlen = n as u16;
        for i in 0..n { self.macros[idx].val[i] = val[i]; }
    }
    fn macro_undef(&mut self, name: &[u8]) {
        let mut i = 0;
        while i < self.nmacros {
            let m = self.macros[i];
            if m.nlen as usize == name.len() && &m.name[..name.len()] == name {
                let mut j = i;
                while j + 1 < self.nmacros { self.macros[j] = self.macros[j + 1]; j += 1; }
                self.nmacros -= 1;
                return;
            }
            i += 1;
        }
    }
    fn pp_active(&self) -> bool {
        if self.cond_depth == 0 { true } else { self.cond_active[self.cond_depth - 1] }
    }
    fn expand_line(&mut self, line: &[u8], depth: u8) -> bool {
        let mut i = 0usize;
        let n = line.len();
        while i < n {
            let c = line[i];
            if c == b'"' || c == b'\'' {
                let q = c;
                if !self.exp_push(c) { return false; }
                i += 1;
                while i < n {
                    let d = line[i];
                    if !self.exp_push(d) { return false; }
                    i += 1;
                    if d == b'\\' && i < n {
                        if !self.exp_push(line[i]) { return false; }
                        i += 1;
                    } else if d == q { break; }
                }
            } else if c == b'_' || c.is_ascii_alphabetic() {
                let start = i;
                i += 1;
                while i < n && (line[i] == b'_' || line[i].is_ascii_alphanumeric()) { i += 1; }
                let word = &line[start..i];
                if depth < 8 {
                    if let Some(mi) = self.macro_find(word) {
                        let mut body = [0u8; 120];
                        let blen = self.macros[mi].vlen as usize;
                        for k in 0..blen { body[k] = self.macros[mi].val[k]; }
                        if !self.expand_line(&body[..blen], depth + 1) { return false; }
                        continue;
                    }
                }
                if !self.exp_push_bytes(word) { return false; }
            } else {
                if !self.exp_push(c) { return false; }
                i += 1;
            }
        }
        true
    }
    fn strip_comments(buf: &mut [u8], len: usize) -> usize {
        let mut i = 0usize;
        let mut out = 0usize;
        while i < len {
            let c = buf[i];
            if c == b'"' || c == b'\'' {
                let q = c;
                buf[out] = c; out += 1; i += 1;
                while i < len {
                    let d = buf[i];
                    buf[out] = d; out += 1; i += 1;
                    if d == b'\\' && i < len { buf[out] = buf[i]; out += 1; i += 1; }
                    else if d == q { break; }
                }
            } else if c == b'/' && i + 1 < len && buf[i + 1] == b'/' {
                while i < len && buf[i] != b'\n' { i += 1; }
                buf[out] = b' '; out += 1;
            } else if c == b'/' && i + 1 < len && buf[i + 1] == b'*' {
                i += 2;
                buf[out] = b' '; out += 1;
                while i + 1 < len && !(buf[i] == b'*' && buf[i + 1] == b'/') {
                    if buf[i] == b'\n' { buf[out] = b'\n'; out += 1; }
                    i += 1;
                }
                if i + 1 < len { i += 2; }
            } else {
                buf[out] = c; out += 1; i += 1;
            }
        }
        out
    }

    fn pp_file(&mut self, depth: usize, path: &[u8], data_len: usize,
               io: &mut dyn FileIo) -> bool {
        if depth >= 4 {
            self.err_set(b"include nesting too deep", 0);
            return false;
        }
        let mut pi = 0;
        while pi < self.nonce {
            if self.once_lens[pi] as usize == path.len()
                && &self.once_paths[pi][..path.len()] == path {
                return true;
            }
            pi += 1;
        }
        let len = Self::strip_comments(&mut self.inc_bufs[depth][..data_len], data_len);
        let mut i = 0usize;
        while i < len && !self.has_err {
            let mut le = i;
            while le < len && self.inc_bufs[depth][le] != b'\n' { le += 1; }
            let mut p = i;
            while p < le && (self.inc_bufs[depth][p] == b' ' || self.inc_bufs[depth][p] == b'\t'
                             || self.inc_bufs[depth][p] == b'\r') { p += 1; }
            if p < le && self.inc_bufs[depth][p] == b'#' {
                p += 1;
                while p < le && (self.inc_bufs[depth][p] == b' ' || self.inc_bufs[depth][p] == b'\t') { p += 1; }
                let ds = p;
                while p < le && self.inc_bufs[depth][p].is_ascii_alphabetic() { p += 1; }
                let dn = (p - ds).min(15);
                let mut dname = [0u8; 16];
                for k in 0..dn { dname[k] = self.inc_bufs[depth][ds + k]; }
                let d = &dname[..dn];
                while p < le && (self.inc_bufs[depth][p] == b' ' || self.inc_bufs[depth][p] == b'\t') { p += 1; }
                let mut re = le;
                while re > p && (self.inc_bufs[depth][re - 1] == b'\r'
                                 || self.inc_bufs[depth][re - 1] == b' '
                                 || self.inc_bufs[depth][re - 1] == b'\t') { re -= 1; }
                if d == b"ifdef" || d == b"ifndef" {
                    let mut name = [0u8; 24];
                    let mut nl = 0usize;
                    let mut q = p;
                    while q < re && (self.inc_bufs[depth][q] == b'_' || self.inc_bufs[depth][q].is_ascii_alphanumeric()) {
                        if nl < 24 { name[nl] = self.inc_bufs[depth][q]; nl += 1; }
                        q += 1;
                    }
                    let def = self.macro_find(&name[..nl]).is_some();
                    let parent = self.pp_active();
                    let take = if d == b"ifdef" { def } else { !def };
                    if self.cond_depth >= 16 {
                        self.err_set(b"conditional nesting too deep", 0);
                    } else {
                        let ok = parent && take;
                        self.cond_parent[self.cond_depth] = parent;
                        self.cond_taken[self.cond_depth] = ok;
                        self.cond_active[self.cond_depth] = ok;
                        self.cond_depth += 1;
                    }
                } else if d == b"else" {
                    if self.cond_depth > 0 {
                        let k = self.cond_depth - 1;
                        let can = self.cond_parent[k] && !self.cond_taken[k];
                        self.cond_active[k] = can;
                        if can { self.cond_taken[k] = true; }
                    }
                } else if d == b"endif" {
                    if self.cond_depth > 0 { self.cond_depth -= 1; }
                } else if !self.pp_active() {
                    // skipped conditional block
                } else if d == b"define" {
                    let mut ne = p;
                    while ne < re && (self.inc_bufs[depth][ne] == b'_' || self.inc_bufs[depth][ne].is_ascii_alphanumeric()) { ne += 1; }
                    if ne > p {
                        let mut name = [0u8; 24];
                        let nl = (ne - p).min(23);
                        for k in 0..nl { name[k] = self.inc_bufs[depth][p + k]; }
                        // Function-like macros are not expanded; skip them.
                        if ne < re && self.inc_bufs[depth][ne] != b'(' {
                            let mut vs = ne;
                            while vs < re && (self.inc_bufs[depth][vs] == b' ' || self.inc_bufs[depth][vs] == b'\t') { vs += 1; }
                            let mut body = [0u8; 120];
                            let bl = (re - vs).min(119);
                            for k in 0..bl { body[k] = self.inc_bufs[depth][vs + k]; }
                            self.macro_define(&name[..nl], &body[..bl]);
                        }
                    }
                } else if d == b"undef" {
                    let mut ne = p;
                    while ne < re && (self.inc_bufs[depth][ne] == b'_' || self.inc_bufs[depth][ne].is_ascii_alphanumeric()) { ne += 1; }
                    let mut name = [0u8; 24];
                    let nl = (ne - p).min(24);
                    for k in 0..nl { name[k] = self.inc_bufs[depth][p + k]; }
                    self.macro_undef(&name[..nl]);
                } else if d == b"include" {
                    if p < re && self.inc_bufs[depth][p] == b'"' {
                        let mut q = p + 1;
                        while q < re && self.inc_bufs[depth][q] != b'"' { q += 1; }
                        if q > p + 1 {
                            let mut full = [0u8; PATH_MAX];
                            let mut fl = 0usize;
                            let mut slash = 0usize;
                            let mut j = 0usize;
                            while j < path.len() { if path[j] == b'/' { slash = j + 1; } j += 1; }
                            for k in 0..slash { full[fl] = path[k]; fl += 1; }
                            let mut q2 = p + 1;
                            while q2 < q && fl < PATH_MAX - 1 {
                                full[fl] = self.inc_bufs[depth][q2]; fl += 1; q2 += 1;
                            }
                            if depth + 1 >= 4 {
                                self.err_set(b"include nesting too deep", 0);
                            } else {
                                let mut n = 0usize;
                                if let Ok(s) = core::str::from_utf8(&full[..fl]) {
                                    if let Some(v) = io.read_file(s, &mut self.inc_bufs[depth + 1]) { n = v; }
                                }
                                if n == 0 {
                                    self.err_set(b"cannot open include file", 0);
                                } else if !self.pp_file(depth + 1, &full[..fl], n, io) {
                                    return false;
                                }
                            }
                        }
                    }
                } else if d == b"pragma" {
                    if re > p + 4 && &self.inc_bufs[depth][p..p + 4] == b"once" {
                        if self.nonce < 16 && path.len() <= 64 {
                            let k = self.nonce;
                            for x in 0..path.len() { self.once_paths[k][x] = path[x]; }
                            self.once_lens[k] = path.len() as u8;
                            self.nonce += 1;
                        }
                    }
                }
                if !self.exp_push(b'\n') { return false; }
            } else if self.pp_active() {
                let m = le - i;
                if m > 2048 {
                    self.err_set(b"source line too long", 0);
                } else {
                    let mut line = [0u8; 2048];
                    for k in 0..m { line[k] = self.inc_bufs[depth][i + k]; }
                    if !self.expand_line(&line[..m], 0) { return false; }
                }
                if !self.exp_push(b'\n') { return false; }
            } else {
                if !self.exp_push(b'\n') { return false; }
            }
            i = if le < len { le + 1 } else { len };
        }
        true
    }

    // ---------------- lexer ----------------
    fn lex(&mut self) -> bool {
        self.ntoks = 0;
        self.pos = 0;
        let mut i = 0usize;
        let n = self.exp_len;
        let mut line = 1u32;
        while i < n {
            let c = self.exp[i];
            if c == b'\n' { line += 1; i += 1; continue; }
            if c == b' ' || c == b'\t' || c == b'\r' || c == 0x0c { i += 1; continue; }
            if c == b'#' { // stray directive line
                while i < n && self.exp[i] != b'\n' { i += 1; }
                continue;
            }
            if self.ntoks + 1 >= TOK_MAX {
                self.err_set(b"too many tokens (source too large)", line);
                return false;
            }
            let start = i;
            let kind: u8;
            if c == b'_' || c.is_ascii_alphabetic() {
                i += 1;
                while i < n && (self.exp[i] == b'_' || self.exp[i].is_ascii_alphanumeric()) { i += 1; }
                kind = TK_ID;
            } else if c.is_ascii_digit() {
                i += 1;
                while i < n && (self.exp[i].is_ascii_alphanumeric() || self.exp[i] == b'_') { i += 1; }
                kind = TK_NUM;
            } else if c == b'"' || c == b'\'' {
                let q = c;
                i += 1;
                while i < n {
                    let d = self.exp[i];
                    if d == b'\n' { line += 1; }
                    i += 1;
                    if d == b'\\' && i < n { i += 1; }
                    else if d == q { break; }
                }
                kind = if q == b'"' { TK_STR } else { TK_CHAR };
            } else {
                kind = TK_PUNC;
                // multi-character punctuators, longest first
                let two = if i + 1 < n { Some((self.exp[i], self.exp[i + 1])) } else { None };
                let three = if i + 2 < n { Some((self.exp[i], self.exp[i + 1], self.exp[i + 2])) } else { None };
                let mut adv = 1usize;
                if let Some((a, b2, c2)) = three {
                    if (a == b'<' && b2 == b'<' && c2 == b'=')
                        || (a == b'>' && b2 == b'>' && c2 == b'=') { adv = 3; }
                }
                if adv == 1 {
                    if let Some((a, b2)) = two {
                        let is2 = matches!((a, b2),
                            (b'=', b'=') | (b'!', b'=') | (b'<', b'=') | (b'>', b'=') |
                            (b'&', b'&') | (b'|', b'|') | (b'+', b'+') | (b'-', b'-') |
                            (b'+', b'=') | (b'-', b'=') | (b'*', b'=') | (b'/', b'=') |
                            (b'%', b'=') | (b'&', b'=') | (b'|', b'=') | (b'^', b'=') |
                            (b'<', b'<') | (b'>', b'>') | (b'-', b'>') | (b':', b':'));
                        if is2 { adv = 2; }
                    }
                }
                i += adv;
            }
            let t = Token { kind, start: start as u32, len: (i - start) as u32, line };
            self.toks[self.ntoks] = t;
            self.ntoks += 1;
        }
        self.toks[self.ntoks] = Token { kind: TK_EOF, start: 0, len: 0, line };
        self.ntoks += 1;
        true
    }

    // ---------------- types ----------------
    fn builtin_type_word(&self) -> bool {
        self.tok_kind() == TK_ID && matches!(self.tok(),
            b"void" | b"char" | b"short" | b"int" | b"long" | b"bool" |
            b"unsigned" | b"signed" | b"const" | b"volatile" | b"static" |
            b"extern" | b"register" | b"inline" | b"struct" | b"class" |
            b"typedef" | b"auto" | b"restrict")
    }
    fn is_type_start(&self) -> bool {
        if self.tok_kind() != TK_ID { return false; }
        let t = self.tok();
        if self.builtin_type_word() { return true; }
        // enum definitions
        if t == b"enum" { return true; }
        self.find_typedef(t).is_some()
    }
    fn find_typedef(&self, name: &[u8]) -> Option<Ty> {
        let mut i = 0;
        while i < self.ntypedefs {
            let d = self.typedefs[i];
            if Self::name_eq(&d.name, d.nlen, name) { return Some(d.ty); }
            i += 1;
        }
        None
    }
    fn find_struct(&self, name: &[u8]) -> Option<usize> {
        let mut i = 0;
        while i < self.nstructs {
            if self.structs[i].used && Self::name_eq(&self.structs[i].name, self.structs[i].nlen, name) {
                return Some(i);
            }
            i += 1;
        }
        None
    }
    fn new_struct(&mut self, name: &[u8]) -> Option<usize> {
        if let Some(i) = self.find_struct(name) { return Some(i); }
        if self.nstructs >= MAX_STRUCTS { self.err_tok(b"too many structs"); return None; }
        // reuse an unused slot if possible
        let mut idx = self.nstructs;
        let mut k = 0;
        while k < self.nstructs {
            if !self.structs[k].used { idx = k; break; }
            k += 1;
        }
        if idx == self.nstructs { self.nstructs += 1; }
        self.structs[idx] = ZSTRUCT;
        self.structs[idx].used = true;
        let nl = name.len().min(23);
        for i in 0..nl { self.structs[idx].name[i] = name[i]; }
        self.structs[idx].nlen = nl as u16;
        Some(idx)
    }
    fn struct_ty(&self, sid: usize) -> Ty {
        let mut t = Ty::zero();
        t.base = B_STRUCT;
        t.size = if self.structs[sid].size == 0 { 1 } else { self.structs[sid].size };
        t.sid = sid as u8;
        t
    }
    fn field_err(&mut self, sid: usize, name: &[u8]) {
        let mut msg = [0u8; 96];
        let p = b"no such struct field '";
        let mut k = 0;
        while k < p.len() { msg[k] = p[k]; k += 1; }
        for &c in name.iter().take(20) { msg[k] = c; k += 1; }
        msg[k] = b'\''; k += 1;
        msg[k] = b' '; k += 1;
        msg[k] = b's'; k += 1; msg[k] = b'i'; k += 1; msg[k] = b'd'; k += 1; msg[k] = b'='; k += 1;
        let mut d = sid; let mut tmp = [0u8; 8]; let mut tn = 0;
        if d == 0 { tmp[0] = b'0'; tn = 1; }
        while d > 0 { tmp[tn] = b'0' + (d % 10) as u8; d /= 10; tn += 1; }
        while tn > 0 { tn -= 1; msg[k] = tmp[tn]; k += 1; }
        msg[k] = b' '; k += 1; msg[k] = b'n'; k += 1; msg[k] = b'f'; k += 1; msg[k] = b'='; k += 1;
        let nf = if sid < self.nstructs { self.structs[sid].nf as usize } else { 0 };
        let mut d = nf; let mut tn = 0;
        if d == 0 { tmp[0] = b'0'; tn = 1; }
        while d > 0 { tmp[tn] = b'0' + (d % 10) as u8; d /= 10; tn += 1; }
        while tn > 0 { tn -= 1; msg[k] = tmp[tn]; k += 1; }
        self.err_set(&msg[..k], self.tok_line(self.pos));
    }
    fn lookup_field(&self, sid: usize, name: &[u8]) -> Option<FieldDef> {
        if sid >= self.nstructs { return None; }
        let s = &self.structs[sid];
        let mut i = 0;
        while i < s.nf as usize {
            if Self::name_eq(&s.fields[i].name, s.fields[i].nlen, name) { return Some(s.fields[i]); }
            i += 1;
        }
        None
    }

    /// Parse declaration specifiers. Handles storage/qualifier words, integer
    /// combinations, `struct`/`class` with optional inline body, typedefs and
    /// `enum`.
    fn parse_type(&mut self) -> Option<Ty> {
        let mut is_unsigned = false;
        let mut is_signed = false;
        let mut long_count = 0;
        let mut short_count = 0;
        let mut saw_int = false;
        let mut saw_char = false;
        let mut saw_void = false;
        let mut saw_bool = false;
        let mut found: Option<Ty> = None;
        let mut saw_any = false;
        loop {
            if self.tok_kind() != TK_ID { break; }
            let t = self.tok();
            if t == b"const" || t == b"volatile" || t == b"static" || t == b"extern"
                || t == b"register" || t == b"inline" || t == b"typedef"
                || t == b"auto" || t == b"restrict" || t == b"virtual" || t == b"explicit" {
                self.pos += 1;
                continue;
            }
            if t == b"unsigned" { is_unsigned = true; saw_any = true; self.pos += 1; continue; }
            if t == b"signed" { is_signed = true; saw_any = true; self.pos += 1; continue; }
            if t == b"long" { long_count += 1; saw_any = true; self.pos += 1; continue; }
            if t == b"short" { short_count += 1; saw_any = true; self.pos += 1; continue; }
            if t == b"int" { saw_int = true; saw_any = true; self.pos += 1; continue; }
            if t == b"char" { saw_char = true; saw_any = true; self.pos += 1; continue; }
            if t == b"void" { saw_void = true; saw_any = true; self.pos += 1; continue; }
            if t == b"bool" { saw_bool = true; saw_any = true; self.pos += 1; continue; }
            if t == b"struct" || t == b"class" {
                self.pos += 1;
                let mut name = [0u8; 24];
                let mut nl = 0u16;
                if self.tok_kind() == TK_ID && !self.is_punc(b"{") {
                    if !self.take_name(&mut name, &mut nl) { return None; }
                }
                let sid = if self.is_punc(b"{") {
                    let s = match self.find_struct(&name[..nl as usize]) {
                        Some(x) => x,
                        None => {
                            let mut anon = [0u8; 24];
                            let an: usize;
                            if nl == 0 {
                                anon[0] = b'_'; anon[1] = b'_'; anon[2] = b's';
                                let v = self.nstructs;
                                let mut d = v + 1;
                                let mut tmp = [0u8; 8];
                                let mut tl = 0usize;
                                while d > 0 { tmp[tl] = b'0' + (d % 10) as u8; tl += 1; d /= 10; }
                                anon[3] = b'_';
                                for k in 0..tl { anon[4 + k] = tmp[tl - 1 - k]; }
                                an = 4 + tl;
                            } else {
                                an = nl as usize;
                                for x in 0..an { anon[x] = name[x]; }
                            }
                            match self.new_struct(&anon[..an]) { Some(x) => x, None => return None }
                        }
                    };
                    self.pos += 1; // {
                    self.structs[s].complete = true;
                    self.structs[s].nf = 0;
                    let mut off = 0u32;
                    while !self.at_eof() && !self.is_punc(b"}") && !self.has_err {
                        // access labels inside class/struct
                        if self.tok_kind() == TK_ID && (self.is_id(b"public") || self.is_id(b"private") || self.is_id(b"protected")) {
                            self.pos += 1;
                            if self.eat_punc(b":") { continue; }
                        }
                        if self.eat_punc(b";") { continue; }
                        // Skip constructors/destructors for now with a clear error.
                        let fty = match self.parse_type() { Some(t) => t, None => return None };
                        loop {
                            if self.is_punc(b";") { break; }
                            let (fty2, fnm, fnl, is_arr, arr_len) = match self.parse_declarator_full(fty) { Some(v) => v, None => return None };
                            let fsz = if is_arr { fty2.size.saturating_mul(arr_len.max(1)) } else { fty2.size.max(1) };
                            let align = if fsz >= 8 { 8 } else if fsz >= 4 { 4 } else if fsz >= 2 { 2 } else { 1 };
                            off = (off + align - 1) / align * align;
                            let idx = self.structs[s].nf as usize;
                            if idx >= MAX_FIELDS { self.err_tok(b"too many struct fields"); return None; }
                            let mut fd = ZFIELD;
                            fd.name = fnm;
                            fd.nlen = fnl;
                            if is_arr {
                                fd.ty = Ty { base: B_ARRAY, size: fsz, signed: fty2.signed, sid: 0,
                                             elem_base: fty2.base, elem_size: fty2.size,
                                             elem_sid: fty2.sid, is_array: true, array_len: arr_len };
                            } else {
                                fd.ty = fty2;
                            }
                            fd.off = off;
                            self.structs[s].fields[idx] = fd;
                            self.structs[s].nf = (idx + 1) as u16;
                            off += fsz;
                            if self.eat_punc(b",") { continue; }
                            if self.expect_punc(b";") { break; } else { return None; }
                        }
                    }
                    if !self.expect_punc(b"}") { return None; }
                    let align = if off >= 8 { 8 } else if off >= 4 { 4 } else if off >= 2 { 2 } else { 1 };
                    self.structs[s].size = ((off + align - 1) / align * align).max(1);
                    s
                } else {
                    if nl == 0 { self.err_tok(b"expected struct name"); return None; }
                    match self.find_struct(&name[..nl as usize]) {
                        Some(x) => x,
                        None => match self.new_struct(&name[..nl as usize]) { Some(x) => x, None => return None },
                    }
                };
                found = Some(self.struct_ty(sid));
                saw_any = true;
                break;
            }
            if t == b"enum" {
                self.pos += 1;
                // optional tag
                if self.tok_kind() == TK_ID && !self.is_punc(b"{") { self.pos += 1; }
                if self.eat_punc(b"{") {
                    let mut val = 0i64;
                    while !self.at_eof() && !self.is_punc(b"}") {
                        let mut nm = [0u8; 24];
                        let mut nl = 0u16;
                        if !self.take_name(&mut nm, &mut nl) { return None; }
                        if self.eat_punc(b"=") {
                            // constant evaluator
                            val = match self.const_expr() { Some(v) => v, None => return None };
                        }
                        self.enum_define(&nm[..nl as usize], val);
                        val += 1;
                        if !self.eat_punc(b",") { break; }
                    }
                    if !self.expect_punc(b"}") { return None; }
                }
                found = Some(Ty::plain(B_INT, 4, true));
                saw_any = true;
                break;
            }
            if let Some(td) = self.find_typedef(t) {
                self.pos += 1;
                found = Some(td);
                saw_any = true;
                // optional signed/unsigned before typedef already handled
                break;
            }
            break;
        }
        if !saw_any && found.is_none() { return None; }
        if let Some(t) = found { return Some(t); }
        if saw_void { return Some(Ty::plain(B_VOID, 1, false)); }
        if saw_bool { return Some(Ty::plain(B_CHAR, 1, false)); }
        if saw_char { return Some(Ty::plain(B_CHAR, 1, !is_unsigned)); }
        if short_count > 0 { return Some(Ty::plain(B_SHORT, 2, !is_unsigned)); }
        if long_count > 0 { return Some(Ty::plain(B_LONG, 8, !is_unsigned)); }
        if is_unsigned { return Some(Ty::plain(B_INT, 4, false)); }
        if is_signed || saw_int { return Some(Ty::plain(B_INT, 4, true)); }
        // `unsigned char` etc handled above; bare storage word is invalid
        self.err_tok(b"expected type");
        None
    }

    fn enum_define(&mut self, name: &[u8], val: i64) {
        if self.nenum >= 64 || name.len() > 23 { return; }
        let i = self.nenum;
        for k in 0..name.len() { self.enums[i][k] = name[k]; }
        // store length in byte 23 so lookup does not need a separate array
        self.enums[i][23] = name.len() as u8;
        self.enum_vals[i] = val;
        self.nenum += 1;
    }
    fn enum_find(&self, name: &[u8]) -> Option<i64> {
        let mut i = 0;
        while i < self.nenum {
            let nl = self.enums[i][23] as usize;
            if nl == name.len() && &self.enums[i][..nl] == name { return Some(self.enum_vals[i]); }
            i += 1;
        }
        None
    }

    fn parse_array_len(&mut self) -> Option<u32> {
        if self.eat_punc(b"]") {
            self.pos -= 1;
            return Some(0);
        }
        let v = self.const_expr()?;
        if v < 0 { self.err_tok(b"negative array size"); return None; }
        Some(v as u32)
    }

    /// Parse pointer stars, identifier and optional array suffix.
    /// Returns (element-or-scalar type, name, name length, is_array, array_len).
    fn parse_declarator_full(&mut self, base: Ty) -> Option<(Ty, [u8; 24], u16, bool, u32)> {
        let mut ty = base;
        while self.eat_punc(b"*") {
            ty = ptr_to(ty);
            self.eat_id(b"const");
            self.eat_id(b"volatile");
            self.eat_id(b"restrict");
        }
        let mut name = [0u8; 24];
        let mut nl = 0u16;
        if self.tok_kind() == TK_ID {
            if !self.take_name(&mut name, &mut nl) { return None; }
        } else {
            self.err_tok(b"expected declarator name");
            return None;
        }
        let mut is_arr = false;
        let mut arr_len = 0u32;
        if self.eat_punc(b"[") {
            arr_len = self.parse_array_len()?;
            if !self.expect_punc(b"]") { return None; }
            is_arr = true;
        }
        Some((ty, name, nl, is_arr, arr_len))
    }

    fn with_array(ty: Ty, arr_len: u32) -> Ty {
        let total = ty.size.saturating_mul(if arr_len == 0 { 0 } else { arr_len });
        Ty { base: B_ARRAY, size: total, signed: ty.signed, sid: 0,
             elem_base: ty.base, elem_size: ty.size, elem_sid: ty.sid,
             is_array: true, array_len: arr_len }
    }

    fn parse_declarator(&mut self, base: Ty, _abstract_ok: bool) -> Option<(Ty, [u8; 24], u16, bool)> {
        let (ty, name, nl, is_arr, arr_len) = self.parse_declarator_full(base)?;
        if is_arr {
            Some((Self::with_array(ty, arr_len), name, nl, true))
        } else {
            Some((ty, name, nl, false))
        }
    }

    // ---------------- constants and literals ----------------
    fn parse_num(&mut self, i: usize) -> i64 {
        let s = self.tok_slice(i);
        let mut v: i64 = 0;
        let mut k = 0usize;
        if s.len() >= 2 && s[0] == b'0' && (s[1] == b'x' || s[1] == b'X') {
            k = 2;
            while k < s.len() {
                let c = s[k];
                let d = if c.is_ascii_digit() { c - b'0' }
                    else if (b'a'..=b'f').contains(&c) { c - b'a' + 10 }
                    else if (b'A'..=b'F').contains(&c) { c - b'A' + 10 }
                    else { break };
                v = v.wrapping_mul(16).wrapping_add(d as i64);
                k += 1;
            }
        } else if s.len() >= 2 && s[0] == b'0' && (s[1] == b'b' || s[1] == b'B') {
            k = 2;
            while k < s.len() && (s[k] == b'0' || s[k] == b'1') {
                v = v * 2 + (s[k] - b'0') as i64;
                k += 1;
            }
        } else if s.len() >= 2 && s[0] == b'0' && s[1].is_ascii_digit() {
            k = 1;
            while k < s.len() && (b'0'..=b'7').contains(&s[k]) {
                v = v * 8 + (s[k] - b'0') as i64;
                k += 1;
            }
        } else {
            while k < s.len() && s[k].is_ascii_digit() {
                v = v.wrapping_mul(10).wrapping_add((s[k] - b'0') as i64);
                k += 1;
            }
        }
        v
    }
    fn unescape(&self, s: &[u8], idx: usize, out: &mut [u8], cap: usize) -> (usize, bool) {
        // s is the complete token including quotes; idx is first content byte.
        let end = if s.len() >= 2 { s.len() - 1 } else { s.len() };
        let mut i = idx;
        let mut n = 0usize;
        while i < end {
            let c = s[i];
            i += 1;
            let b = if c == b'\\' && i < end {
                let e = s[i];
                i += 1;
                match e {
                    b'n' => b'\n', b'r' => b'\r', b't' => b'\t', b'0' => 0,
                    b'a' => 7, b'b' => 8, b'f' => 12, b'v' => 11,
                    b'\\' => b'\\', b'\'' => b'\'', b'"' => b'"', b'?' => b'?',
                    b'x' => {
                        let mut v = 0u8;
                        let mut cnt = 0;
                        while i < end && cnt < 2 {
                            let h = s[i];
                            let d = if h.is_ascii_digit() { h - b'0' }
                                else if (b'a'..=b'f').contains(&h) { h - b'a' + 10 }
                                else if (b'A'..=b'F').contains(&h) { h - b'A' + 10 }
                                else { break };
                            v = v * 16 + d; i += 1; cnt += 1;
                        }
                        v
                    }
                    b'1'..=b'7' => {
                        let mut v = e - b'0';
                        let mut cnt = 1;
                        while i < end && cnt < 3 && (b'0'..=b'7').contains(&s[i]) {
                            v = v * 8 + (s[i] - b'0'); i += 1; cnt += 1;
                        }
                        v
                    }
                    other => other,
                }
            } else {
                c
            };
            if n < cap { out[n] = b; n += 1; }
        }
        (n, true)
    }
    fn intern_string(&mut self, ti: usize) -> Option<u64> {
        let s_copy_len = self.toks[ti].len as usize;
        if s_copy_len > 2048 { self.err_tok(b"string literal too long"); return None; }
        let mut raw = [0u8; 2048];
        let st = self.toks[ti].start as usize;
        for k in 0..s_copy_len { raw[k] = self.exp[st + k]; }
        let mut dec = [0u8; 2048];
        let (n, _) = self.unescape(&raw[..s_copy_len], 1, &mut dec, 2047);
        if self.ro_len + n + 1 > RO_MAX {
            self.err_tok(b"rodata overflow");
            return None;
        }
        let off = self.ro_len;
        for k in 0..n { self.ro[self.ro_len] = dec[k]; self.ro_len += 1; }
        self.ro[self.ro_len] = 0;
        self.ro_len += 1;
        Some(RODATA_VA + off as u64)
    }

    fn const_prec(&self, op: &[u8]) -> u8 {
        match op {
            b"||" => 1, b"&&" => 2, b"|" => 3, b"^" => 4, b"&" => 5,
            b"==" | b"!=" => 6,
            b"<" | b">" | b"<=" | b">=" => 7,
            b"<<" | b">>" => 8,
            b"+" | b"-" => 9,
            b"*" | b"/" | b"%" => 10,
            _ => 0,
        }
    }
    fn const_primary(&mut self) -> Option<i64> {
        if self.tok_kind() == TK_NUM { let v = self.parse_num(self.pos); self.pos += 1; return Some(v); }
        if self.tok_kind() == TK_CHAR {
            let mut raw = [0u8; 16];
            let l = self.tok().len().min(16);
            for k in 0..l { raw[k] = self.tok()[k]; }
            let mut dec = [0u8; 8];
            let (n, _) = self.unescape(&raw[..l], 1, &mut dec, 8);
            self.pos += 1;
            return Some(if n > 0 { dec[0] as i64 } else { 0 });
        }
        if self.eat_punc(b"(") {
            let v = self.const_expr()?;
            if !self.expect_punc(b")") { return None; }
            return Some(v);
        }
        if self.tok_kind() == TK_ID {
            let t = self.tok();
            if t == b"true" { self.pos += 1; return Some(1); }
            if t == b"false" || t == b"NULL" { self.pos += 1; return Some(0); }
            if let Some(v) = self.enum_find(t) { self.pos += 1; return Some(v); }
        }
        self.err_tok(b"expected constant expression");
        None
    }
    fn const_unary(&mut self) -> Option<i64> {
        if self.eat_punc(b"+") { return self.const_unary(); }
        if self.eat_punc(b"-") { return Some(-self.const_unary()?); }
        if self.eat_punc(b"!") { return Some((self.const_unary()? == 0) as i64); }
        if self.eat_punc(b"~") { return Some(!self.const_unary()?); }
        self.const_primary()
    }
    fn const_bin(&mut self, minp: u8) -> Option<i64> {
        let mut lhs = self.const_unary()?;
        loop {
            if self.tok_kind() != TK_PUNC { break; }
            let mut opb = [0u8; 4];
            let l = self.tok().len().min(4);
            for k in 0..l { opb[k] = self.tok()[k]; }
            let p = self.const_prec(&opb[..l]);
            if p == 0 || p < minp { break; }
            self.pos += 1;
            let rhs = self.const_bin(p + 1)?;
            lhs = match &opb[..l] {
                b"||" => ((lhs != 0) || (rhs != 0)) as i64,
                b"&&" => ((lhs != 0) && (rhs != 0)) as i64,
                b"|" => lhs | rhs,
                b"^" => lhs ^ rhs,
                b"&" => lhs & rhs,
                b"==" => (lhs == rhs) as i64,
                b"!=" => (lhs != rhs) as i64,
                b"<" => (lhs < rhs) as i64,
                b">" => (lhs > rhs) as i64,
                b"<=" => (lhs <= rhs) as i64,
                b">=" => (lhs >= rhs) as i64,
                b"<<" => lhs.wrapping_shl(rhs as u32),
                b">>" => lhs.wrapping_shr(rhs as u32),
                b"+" => lhs.wrapping_add(rhs),
                b"-" => lhs.wrapping_sub(rhs),
                b"*" => lhs.wrapping_mul(rhs),
                b"/" => if rhs == 0 { 0 } else { lhs / rhs },
                b"%" => if rhs == 0 { 0 } else { lhs % rhs },
                _ => lhs,
            };
        }
        Some(lhs)
    }
    fn const_expr(&mut self) -> Option<i64> { self.const_bin(1) }

    // ---------------- code emission ----------------
    fn emit_b(&mut self, b: u8) -> bool {
        if self.text_len >= TEXT_MAX {
            self.err_set(b"generated code too large", self.tok_line(self.pos));
            return false;
        }
        self.text[self.text_len] = b;
        self.text_len += 1;
        true
    }
    fn emit_bytes(&mut self, bs: &[u8]) -> bool {
        for &b in bs { if !self.emit_b(b) { return false; } }
        true
    }
    fn emit32(&mut self, v: u32) -> bool {
        self.emit_bytes(&v.to_le_bytes())
    }
    fn emit64(&mut self, v: u64) -> bool {
        self.emit_bytes(&v.to_le_bytes())
    }
    fn code_pos(&self) -> u32 { self.text_len as u32 }
    fn patch_rel32(&mut self, at: usize, target: usize) {
        let rel = (target as i64 - (at as i64 + 4)) as i32;
        let bs = rel.to_le_bytes();
        for k in 0..4 { if at + k < self.text_len { self.text[at + k] = bs[k]; } }
    }
    fn emit_jmp_placeholder(&mut self, op: &[u8]) -> Option<usize> {
        if !self.emit_bytes(op) { return None; }
        let at = self.text_len;
        if !self.emit32(0) { return None; }
        Some(at)
    }
    fn patch_jmp_here(&mut self, at: usize) { let target = self.text_len; self.patch_rel32(at, target); }
    fn mov_rax_imm(&mut self, v: i64) { self.emit_bytes(&[0x48, 0xB8]); self.emit64(v as u64); }
    fn mov_rcx_imm(&mut self, v: i64) { self.emit_bytes(&[0x48, 0xB9]); self.emit64(v as u64); }
    fn push_rax(&mut self) { self.emit_b(0x50); }
    fn pop_reg(&mut self, r: usize) {
        match r {
            0 => { self.emit_b(0x5F); } // rdi
            1 => { self.emit_b(0x5E); } // rsi
            2 => { self.emit_b(0x5A); } // rdx
            3 => { self.emit_b(0x59); } // rcx
            4 => { self.emit_bytes(&[0x41, 0x58]); } // r8
            5 => { self.emit_bytes(&[0x41, 0x59]); } // r9
            _ => {}
        }
    }
    fn pop_rdx(&mut self) { self.emit_b(0x5A); }
    fn pop_rcx(&mut self) { self.emit_b(0x59); }
    fn mov_rax_rcx(&mut self) { self.emit_bytes(&[0x48, 0x89, 0xC1]); }
    fn mov_rax_rdx(&mut self) { self.emit_bytes(&[0x48, 0x89, 0xD0]); }

    fn load_from_rax(&mut self, ty: Ty) {
        let sz = ty.size.max(1);
        if ty.is_array { return; }
        match (sz, ty.signed) {
            (1, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBE, 0x00]); }
            (1, false) => { self.emit_bytes(&[0x0F, 0xB6, 0x00]); }
            (2, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBF, 0x00]); }
            (2, false) => { self.emit_bytes(&[0x0F, 0xB7, 0x00]); }
            (3 | 4, true) => { self.emit_bytes(&[0x48, 0x63, 0x00]); }
            (3 | 4, false) => { self.emit_bytes(&[0x8B, 0x00]); }
            _ => { self.emit_bytes(&[0x48, 0x8B, 0x00]); }
        }
    }
    fn load_ty_from_rax(&mut self, ty: Ty) {
        if ty.base == B_STRUCT { return; } // keep address for small aggregate use
        self.load_from_rax(ty);
    }
    fn store_to_rcx(&mut self, ty: Ty) {
        let sz = ty.size.max(1);
        match sz {
            1 => { self.emit_bytes(&[0x88, 0x01]); }
            2 => { self.emit_bytes(&[0x66, 0x89, 0x01]); }
            3 | 4 => { self.emit_bytes(&[0x89, 0x01]); }
            _ => { self.emit_bytes(&[0x48, 0x89, 0x01]); }
        }
    }
    fn load_from_rcx(&mut self, ty: Ty) {
        let sz = ty.size.max(1);
        match (sz, ty.signed) {
            (1, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBE, 0x01]); }
            (1, false) => { self.emit_bytes(&[0x0F, 0xB6, 0x01]); }
            (2, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBF, 0x01]); }
            (2, false) => { self.emit_bytes(&[0x0F, 0xB7, 0x01]); }
            (3 | 4, true) => { self.emit_bytes(&[0x48, 0x63, 0x01]); }
            (3 | 4, false) => { self.emit_bytes(&[0x8B, 0x01]); }
            _ => { self.emit_bytes(&[0x48, 0x8B, 0x01]); }
        }
    }
    fn store_rax_to_rcx_sized(&mut self, sz: u32) {
        match sz {
            1 => { self.emit_bytes(&[0x88, 0x01]); }
            2 => { self.emit_bytes(&[0x66, 0x89, 0x01]); }
            3 | 4 => { self.emit_bytes(&[0x89, 0x01]); }
            _ => { self.emit_bytes(&[0x48, 0x89, 0x01]); }
        }
    }
    fn lea_rax_rbp(&mut self, off: i32) {
        self.emit_bytes(&[0x48, 0x8D, 0x85]);
        self.emit32(off as u32);
    }
    fn load_rax_rbp(&mut self, off: i32, ty: Ty) {
        let sz = ty.size.max(1);
        match (sz, ty.signed) {
            (1, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBE, 0x85]); }
            (1, false) => { self.emit_bytes(&[0x0F, 0xB6, 0x85]); }
            (2, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBF, 0x85]); }
            (2, false) => { self.emit_bytes(&[0x0F, 0xB7, 0x85]); }
            (3 | 4, true) => { self.emit_bytes(&[0x48, 0x63, 0x85]); }
            (3 | 4, false) => { self.emit_bytes(&[0x8B, 0x85]); }
            _ => { self.emit_bytes(&[0x48, 0x8B, 0x85]); }
        }
        self.emit32(off as u32);
    }
    fn store_rax_rbp(&mut self, off: i32, ty: Ty) {
        let sz = ty.size.max(1);
        match sz {
            1 => { self.emit_bytes(&[0x88, 0x85]); }
            2 => { self.emit_bytes(&[0x66, 0x89, 0x85]); }
            3 | 4 => { self.emit_bytes(&[0x89, 0x85]); }
            _ => { self.emit_bytes(&[0x48, 0x89, 0x85]); }
        }
        self.emit32(off as u32);
    }
    fn store_rax_rbp_sized(&mut self, off: i32, sz: u32) {
        match sz {
            1 => { self.emit_bytes(&[0x88, 0x85]); }
            2 => { self.emit_bytes(&[0x66, 0x89, 0x85]); }
            3 | 4 => { self.emit_bytes(&[0x89, 0x85]); }
            _ => { self.emit_bytes(&[0x48, 0x89, 0x85]); }
        }
        self.emit32(off as u32);
    }
    fn store_imm8_rbp(&mut self, off: i32, v: u8) {
        self.emit_bytes(&[0xC6, 0x85]);
        self.emit32(off as u32);
        self.emit_b(v);
    }
    fn emit_syscall(&mut self, nr: u8) {
        self.emit_b(0xB8);
        self.emit32(nr as u32);
        self.emit_bytes(&[0x0F, 0x05]);
    }
    fn emit_cmp(&mut self) { self.emit_bytes(&[0x48, 0x39, 0xC8]); }
    fn emit_setcc(&mut self, cc: u8) {
        self.emit_bytes(&[0x0F, cc, 0xC0, 0x0F, 0xB6, 0xC0]);
    }
    fn emit_test_rax(&mut self) { self.emit_bytes(&[0x48, 0x85, 0xC0]); }
    fn add_fixup(&mut self, off: u32, name: &[u8]) -> bool {
        if self.nfixups >= MAX_FIXUPS || name.len() > 23 {
            self.err_tok(b"too many function references");
            return false;
        }
        let i = self.nfixups;
        self.nfixups += 1;
        self.fixups[i] = ZFIX;
        self.fixups[i].off = off;
        self.fixups[i].nlen = name.len() as u16;
        for k in 0..name.len() { self.fixups[i].name[k] = name[k]; }
        true
    }
    fn find_func(&self, name: &[u8]) -> Option<usize> {
        let mut i = 0;
        while i < self.nfuncs {
            if self.funcs[i].defined && Self::name_eq(&self.funcs[i].name, self.funcs[i].nlen, name) {
                return Some(i);
            }
            i += 1;
        }
        None
    }
    fn find_global(&self, name: &[u8]) -> Option<usize> {
        let mut i = 0;
        while i < self.nglobals {
            if self.globals[i].used && Self::name_eq(&self.globals[i].name, self.globals[i].nlen, name) {
                return Some(i);
            }
            i += 1;
        }
        None
    }
    fn find_local(&self, name: &[u8]) -> Option<usize> {
        let mut i = 0;
        while i < self.nlocals {
            if self.locals[i].used && Self::name_eq(&self.locals[i].name, self.locals[i].nlen, name) {
                return Some(i);
            }
            i += 1;
        }
        None
    }

    // ---------------- expressions ----------------
    fn pop_rax(&mut self) { self.emit_b(0x58); }
    fn materialize(&mut self, v: Val) -> Ty {
        if v.lval {
            if v.ty.is_array {
                return decay(v.ty);
            }
            if v.ty.base == B_STRUCT {
                return ptr_to(v.ty);
            }
            self.load_ty_from_rax(v.ty);
        }
        decay(v.ty)
    }
    fn binary_prec(&self, op: &[u8]) -> u8 {
        match op {
            b"||" => 1, b"&&" => 2, b"|" => 3, b"^" => 4, b"&" => 5,
            b"==" | b"!=" => 6,
            b"<" | b">" | b"<=" | b">=" => 7,
            b"<<" | b">>" => 8,
            b"+" | b"-" => 9,
            b"*" | b"/" | b"%" => 10,
            _ => 0,
        }
    }
    fn scale_rcx(&mut self, n: u32) {
        if n <= 1 { return; }
        if n == 2 { self.emit_bytes(&[0x48, 0xC1, 0xE1, 0x01]); return; }
        if n == 4 { self.emit_bytes(&[0x48, 0xC1, 0xE1, 0x02]); return; }
        if n == 8 { self.emit_bytes(&[0x48, 0xC1, 0xE1, 0x03]); return; }
        // imul rcx, rcx, imm32
        self.emit_bytes(&[0x48, 0x69, 0xC9]);
        self.emit32(n);
    }
    fn store_rax_to_rcx_ty(&mut self, ty: Ty) {
        let sz = ty.size.max(1);
        self.store_rax_to_rcx_sized(sz);
    }
    fn store_rax_to_rdx_sized(&mut self, sz: u32) {
        match sz {
            1 => { self.emit_bytes(&[0x88, 0x02]); }
            2 => { self.emit_bytes(&[0x66, 0x89, 0x02]); }
            3 | 4 => { self.emit_bytes(&[0x89, 0x02]); }
            _ => { self.emit_bytes(&[0x48, 0x89, 0x02]); }
        }
    }
    fn step_delta(&mut self, ty: Ty, delta: i64) -> i64 {
        if ty.base == B_PTR || ty.is_array {
            let es = if ty.is_array { ty.elem_size } else { ty.elem_size };
            delta * (if es == 0 { 1 } else { es as i64 })
        } else {
            delta
        }
    }
    fn cast_to(&mut self, t: Ty) {
        if t.base == B_PTR || t.size >= 8 { return; }
        match (t.size, t.signed) {
            (1, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBE, 0xC0]); }
            (1, false) => { self.emit_bytes(&[0x0F, 0xB6, 0xC0]); }
            (2, true) => { self.emit_bytes(&[0x48, 0x0F, 0xBF, 0xC0]); }
            (2, false) => { self.emit_bytes(&[0x0F, 0xB7, 0xC0]); }
            (4, true) => { self.emit_bytes(&[0x48, 0x63, 0xC0]); }
            (4, false) => { self.emit_bytes(&[0x89, 0xC0]); }
            _ => {}
        }
    }
    fn parse_abstract_type(&mut self) -> Option<Ty> {
        let mut t = self.parse_type()?;
        while self.eat_punc(b"*") { t = ptr_to(t); self.eat_id(b"const"); }
        while self.eat_punc(b"[") {
            let n = self.parse_array_len()?;
            if !self.expect_punc(b"]") { return None; }
            t = Self::with_array(t, n);
        }
        Some(t)
    }

    fn primary(&mut self) -> Option<Val> {
        if self.has_err { return None; }
        if self.tok_kind() == TK_NUM {
            let v = self.parse_num(self.pos);
            self.pos += 1;
            self.mov_rax_imm(v);
            return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
        }
        if self.tok_kind() == TK_CHAR {
            let mut raw = [0u8; 16];
            let l = self.tok().len().min(16);
            for k in 0..l { raw[k] = self.tok()[k]; }
            let mut dec = [0u8; 8];
            let (n, _) = self.unescape(&raw[..l], 1, &mut dec, 8);
            self.pos += 1;
            self.mov_rax_imm(if n > 0 { dec[0] as i64 } else { 0 });
            return Some(Val { ty: Ty::plain(B_INT, 4, true), lval: false });
        }
        if self.tok_kind() == TK_STR {
            let addr = self.intern_string(self.pos)?;
            self.pos += 1;
            self.mov_rax_imm(addr as i64);
            let mut t = Ty::plain(B_PTR, 8, false);
            t.elem_base = B_CHAR; t.elem_size = 1; t.elem_sid = 0;
            return Some(Val { ty: t, lval: false });
        }
        if self.is_punc(b"(") && self.is_type_start_at(self.pos + 1) {
            self.pos += 1; // (
            let t = match self.parse_abstract_type() { Some(x) => x, None => return None };
            if !self.expect_punc(b")") { return None; }
            let v = self.unary()?;
            self.materialize(v);
            self.cast_to(t);
            return Some(Val { ty: t, lval: false });
        }
        if self.eat_punc(b"(") {
            let v = self.assign_expr()?;
            if !self.expect_punc(b")") { return None; }
            return Some(Val { ty: v, lval: false });
        }
        if self.tok_kind() == TK_ID {
            let id_len = self.tok().len();
            if id_len > 23 { self.err_tok(b"identifier too long"); return None; }
            let mut id = [0u8; 24];
            let t = self.tok();
            for k in 0..id_len { id[k] = t[k]; }
            let name = &id[..id_len];
            // Call expression?
            if self.pos + 1 < self.ntoks && self.toks[self.pos + 1].kind == TK_PUNC
                && self.tok_slice(self.pos + 1) == b"(" {
                self.pos += 1; // name
                self.pos += 1; // (
                return self.gen_call(name);
            }
            let is_true = name == b"true";
            let is_false = name == b"false" || name == b"NULL";
            if is_true || is_false {
                self.pos += 1;
                self.mov_rax_imm(if is_true { 1 } else { 0 });
                return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
            }
            if let Some(v) = self.enum_find(name) {
                self.pos += 1;
                self.mov_rax_imm(v);
                return Some(Val { ty: Ty::plain(B_INT, 4, true), lval: false });
            }
            if let Some(li) = self.find_local(name) {
                self.pos += 1;
                let vd = self.locals[li];
                self.lea_rax_rbp(vd.off as i32);
                return Some(Val { ty: vd.ty, lval: true });
            }
            if let Some(gi) = self.find_global(name) {
                self.pos += 1;
                let vd = self.globals[gi];
                self.mov_rax_imm(vd.off);
                return Some(Val { ty: vd.ty, lval: true });
            }
            self.err_tok(b"undeclared identifier");
            return None;
        }
        self.err_tok(b"expected expression");
        None
    }

    fn gen_call(&mut self, name: &[u8]) -> Option<Val> {
        // name already consumed along with '('; parse args up to ')'.
        let mut nargs = 0usize;
        // Allow empty arg list or legacy `(void)`.
        if !self.is_punc(b")") {
            if self.is_id(b"void") && self.tok_slice(self.pos + 1) == b")" {
                self.pos += 2;
            } else {
                loop {
                    let _ = self.assign_expr()?;
                    self.push_rax();
                    nargs += 1;
                    if nargs > 6 { self.err_tok(b"too many call arguments (max 6)"); return None; }
                    if self.eat_punc(b",") { continue; }
                    if self.expect_punc(b")") { break; } else { return None; }
                }
            }
        } else {
            self.pos += 1; // )
        }
        // Special NUC syscalls.
        if name == b"__raw_serial_write" {
            for i in (0..nargs).rev() { self.pop_reg(i); }
            self.emit_syscall(2);
            return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
        }
        if name == b"__raw_open" {
            for i in (0..nargs).rev() { self.pop_reg(i); }
            self.emit_syscall(8);
            return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
        }
        if name == b"__raw_write_fd" {
            for i in (0..nargs).rev() { self.pop_reg(i); }
            self.emit_syscall(10);
            return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
        }
        if name == b"write" && self.write_nr == 1 {
            // Host/Linux test builds talk to a plain write(2)/SYS_write fd 1.
            for i in (0..nargs).rev() { self.pop_reg(i); }
            self.emit_syscall(1);
            return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
        }
        if name == b"yield" {
            self.emit_syscall(1);
            return Some(Val { ty: Ty::plain(B_VOID, 1, false), lval: false });
        }
        if name == b"exit" {
            for i in (0..nargs).rev() { self.pop_reg(i); }
            self.emit_syscall(60);
            self.emit_bytes(&[0x0F, 0x0B]);
            return Some(Val { ty: Ty::plain(B_VOID, 1, false), lval: false });
        }
        // Determine callee: user function if defined anywhere, else runtime.
        let mut target = [0u8; 24];
        let mut tlen = 0usize;
        if self.find_func(name).is_some() {
            tlen = name.len();
            for k in 0..tlen { target[k] = name[k]; }
        } else {
            let mut mapped = false;
            for &(src, dst) in RUNTIME_MAP {
                if src == name { tlen = dst.len(); for k in 0..tlen { target[k] = dst[k]; } mapped = true; break; }
            }
            if !mapped {
                // Could be a function defined later; fixup resolves at link time.
                tlen = name.len();
                for k in 0..tlen { target[k] = name[k]; }
            }
        }
        // Pop arguments into the SysV registers (reverse because of pushes).
        for i in (0..nargs).rev() { self.pop_reg(i); }
        // Pad missing arguments with zero so caller registers are deterministic.
        for r in nargs..6 {
            match r {
                0 => { let _ = self.emit_bytes(&[0x48, 0x31, 0xFF]); }
                1 => { let _ = self.emit_bytes(&[0x48, 0x31, 0xF6]); }
                2 => { let _ = self.emit_bytes(&[0x48, 0x31, 0xD2]); }
                3 => { let _ = self.emit_bytes(&[0x48, 0x31, 0xC9]); }
                4 => { let _ = self.emit_bytes(&[0x4D, 0x31, 0xC0]); }
                5 => { let _ = self.emit_bytes(&[0x4D, 0x31, 0xC9]); }
                _ => {}
            }
        }
        self.emit_b(0xE8);
        let off = self.code_pos();
        self.emit32(0);
        if !self.add_fixup(off, &target[..tlen]) { return None; }
        Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false })
    }

    fn postfix(&mut self, mut v: Val) -> Option<Val> {
        loop {
            if self.eat_punc(b"[") {
                let base_ty = v.ty;
                if !(base_ty.base == B_PTR || base_ty.is_array) {
                    self.err_tok(b"subscripted value is not an array or pointer");
                    return None;
                }
                if v.lval {
                    if base_ty.is_array {
                        // rax already holds array base address
                    } else {
                        self.load_from_rax(base_ty);
                    }
                }
                self.push_rax(); // base pointer
                let _idx = self.assign_expr()?;
                let es = if base_ty.elem_size == 0 { 1 } else { base_ty.elem_size };
                self.mov_rax_rcx(); // rcx = index
                self.scale_rcx(es);
                self.emit_bytes(&[0x48, 0x89, 0xC8]); // mov rax, rcx (scaled index)
                self.pop_rcx(); // base
                self.emit_bytes(&[0x48, 0x01, 0xC8]); // add rax, rcx
                if !self.expect_punc(b"]") { return None; }
                let mut et = Ty::zero();
                et.base = base_ty.elem_base;
                et.size = es;
                et.signed = true;
                et.sid = base_ty.elem_sid;
                if et.base == B_PTR { et.elem_size = 8; }
                v = Val { ty: et, lval: true };
                continue;
            }
            if self.eat_punc(b".") || self.eat_punc(b"->") {
                let arrow = self.tok_slice(self.pos - 1) == b"->";
                if arrow {
                    let t = self.materialize(v);
                    if !(t.base == B_PTR) {
                        self.err_tok(b"'->' requires pointer to struct");
                        return None;
                    }
                    let sid = t.elem_sid as usize;
                    let mut fname = [0u8; 24];
                    let mut fl = 0u16;
                    if !self.take_name(&mut fname, &mut fl) { return None; }
                    let fd = match self.lookup_field(sid, &fname[..fl as usize]) {
                        Some(x) => x, None => { self.field_err(sid, &fname[..fl as usize]); return None; }
                    };
                    if fd.off != 0 {
                        self.emit_bytes(&[0x48, 0x05]);
                        self.emit32(fd.off);
                    }
                    v = Val { ty: fd.ty, lval: true };
                } else {
                    if !v.lval || v.ty.base != B_STRUCT {
                        self.err_tok(b"'.' requires struct value");
                        return None;
                    }
                    let sid = v.ty.sid as usize;
                    let mut fname = [0u8; 24];
                    let mut fl = 0u16;
                    if !self.take_name(&mut fname, &mut fl) { return None; }
                    let fd = match self.lookup_field(sid, &fname[..fl as usize]) {
                        Some(x) => x, None => { self.field_err(sid, &fname[..fl as usize]); return None; }
                    };
                    if fd.off != 0 {
                        self.emit_bytes(&[0x48, 0x05]);
                        self.emit32(fd.off);
                    }
                    v = Val { ty: fd.ty, lval: true };
                }
                continue;
            }
            if self.is_punc(b"++") || self.is_punc(b"--") {
                let dec = self.is_punc(b"--");
                self.pos += 1;
                if !v.lval {
                    self.err_tok(b"increment requires an lvalue");
                    return None;
                }
                let ty = v.ty;
                self.push_rax(); // address
                self.load_ty_from_rax(ty);
                self.push_rax(); // old value
                let delta = self.step_delta(ty, if dec { -1 } else { 1 });
                if delta > 0 {
                    self.emit_bytes(&[0x48, 0x05]); self.emit32(delta as u32);
                } else if delta < 0 {
                    self.emit_bytes(&[0x48, 0x2D]); self.emit32((-delta) as u32);
                }
                // new value in rax; stack: top old, below addr
                self.pop_rcx(); // old
                self.pop_rdx(); // addr
                self.store_rax_to_rdx_sized(ty.size.max(1));
                self.emit_bytes(&[0x48, 0x89, 0xC8]); // rax = old (result)
                v = Val { ty, lval: false };
                continue;
            }
            break;
        }
        Some(v)
    }

    fn unary(&mut self) -> Option<Val> {
        if self.eat_punc(b"&") {
            let v = self.unary()?;
            if !v.lval {
                self.err_tok(b"address-of requires an lvalue");
                return None;
            }
            let p = ptr_to(v.ty);
            return Some(Val { ty: p, lval: false });
        }
        if self.eat_punc(b"*") {
            let v = self.unary()?;
            let t = self.materialize(v);
            if !(t.base == B_PTR || t.is_array) {
                self.err_tok(b"dereference requires a pointer");
                return None;
            }
            let e = ptr_to_ty(t);
            return Some(Val { ty: e, lval: true });
        }
        if self.eat_punc(b"++") || self.eat_punc(b"--") {
            let dec = self.tok_slice(self.pos - 1) == b"--";
            let v = self.unary()?;
            if !v.lval { self.err_tok(b"increment requires an lvalue"); return None; }
            let ty = v.ty;
            self.push_rax();
            self.load_ty_from_rax(ty);
            let delta = self.step_delta(ty, if dec { -1 } else { 1 });
            if delta > 0 { self.emit_bytes(&[0x48, 0x05]); self.emit32(delta as u32); }
            else if delta < 0 { self.emit_bytes(&[0x48, 0x2D]); self.emit32((-delta) as u32); }
            self.pop_rcx();
            self.store_rax_to_rcx_ty(ty);
            return Some(Val { ty, lval: false });
        }
        if self.eat_punc(b"+") {
            let v = self.unary()?;
            self.materialize(v);
            return Some(Val { ty: v.ty, lval: false });
        }
        if self.eat_punc(b"-") {
            let v = self.unary()?;
            self.materialize(v);
            self.emit_bytes(&[0x48, 0xF7, 0xD8]); // neg rax
            return Some(Val { ty: v.ty, lval: false });
        }
        if self.eat_punc(b"~") {
            let v = self.unary()?;
            self.materialize(v);
            self.emit_bytes(&[0x48, 0xF7, 0xD0]); // not rax
            return Some(Val { ty: v.ty, lval: false });
        }
        if self.eat_punc(b"!") {
            let v = self.unary()?;
            self.materialize(v);
            self.emit_test_rax();
            self.emit_setcc(0x94); // sete
            return Some(Val { ty: Ty::plain(B_INT, 4, true), lval: false });
        }
        if self.is_id(b"sizeof") {
            self.pos += 1;
            let ty: Ty;
            if self.is_punc(b"(") && self.is_type_start_at(self.pos + 1) {
                self.pos += 1;
                ty = match self.parse_abstract_type() { Some(t) => t, None => return None };
                if !self.expect_punc(b")") { return None; }
            } else {
                let save_tlen = self.text_len;
                let save_fix = self.nfixups;
                let v = self.unary()?;
                self.text_len = save_tlen;
                self.nfixups = save_fix;
                ty = v.ty;
            }
            self.mov_rax_imm(if ty.is_array { ty.size as i64 } else { ty.size.max(1) as i64 });
            return Some(Val { ty: Ty::plain(B_LONG, 8, true), lval: false });
        }
        // C++ cast functional/static_cast style: `(type)expr` handled in primary.
        let v = self.primary()?;
        self.postfix(v)
    }
    fn is_type_start_at(&self, idx: usize) -> bool {
        if idx >= self.ntoks || self.toks[idx].kind != TK_ID { return false; }
        let t = self.tok_slice(idx);
        if matches!(t, b"void" | b"char" | b"short" | b"int" | b"long" | b"bool" |
            b"unsigned" | b"signed" | b"const" | b"volatile" | b"struct" | b"class") { return true; }
        self.find_typedef(t).is_some()
    }

    fn binary_rest(&mut self, mut left: Val, minp: u8) -> Option<Val> {
        loop {
            if self.tok_kind() != TK_PUNC { break; }
            let mut op = [0u8; 4];
            let l = self.tok().len().min(4);
            for k in 0..l { op[k] = self.tok()[k]; }
            let p = self.binary_prec(&op[..l]);
            if p == 0 || p < minp { break; }
            self.pos += 1;
            if &op[..l] == b"&&" || &op[..l] == b"||" {
                let is_and = &op[..l] == b"&&";
                self.materialize(left);
                self.emit_test_rax();
                let short_at = match self.emit_jmp_placeholder(if is_and { &[0x0F, 0x84] } else { &[0x0F, 0x85] }) { Some(x) => x, None => return None };
                let rv = self.unary()?;
                let rt = self.binary_rest(rv, 3)?;
                self.materialize(rt);
                self.emit_test_rax();
                self.emit_setcc(0x95); // setne
                let end_at = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return None };
                self.patch_jmp_here(short_at);
                // short-circuit result: 1 for &&, 0 for ||
                self.mov_rax_imm(if is_and { 0 } else { 1 });
                self.patch_jmp_here(end_at);
                left = Val { ty: Ty::plain(B_INT, 4, true), lval: false };
                continue;
            }
            let lty = self.materialize(left);
            self.push_rax();
            let rhs = self.unary()?;
            let rty = self.binary_rest(rhs, p + 1)?;
            let rty = self.materialize(rty);
            self.mov_rax_rcx(); // rcx = right
            self.pop_rax();     // rax = left
            let opb = &op[..l];
            let mut resty = lty;
            if (lty.base == B_PTR || lty.is_array) && (opb == b"+" || opb == b"-") {
                let es = if lty.elem_size == 0 { 1 } else { lty.elem_size };
                self.scale_rcx(es);
                if opb == b"+" { self.emit_bytes(&[0x48, 0x01, 0xC8]); }
                else { self.emit_bytes(&[0x48, 0x29, 0xC8]); }
                resty = decay(lty);
            } else if opb == b"==" || opb == b"!=" || opb == b"<" || opb == b">" || opb == b"<=" || opb == b">=" {
                self.emit_cmp();
                let uns = !lty.signed && lty.base != B_PTR;
                let cc = match opb {
                    b"==" => 0x94, b"!=" => 0x95,
                    b"<" => if uns { 0x92 } else { 0x9C },
                    b"<=" => if uns { 0x96 } else { 0x9E },
                    b">" => if uns { 0x97 } else { 0x9F },
                    b">=" => if uns { 0x93 } else { 0x9D },
                    _ => 0x94,
                };
                self.emit_setcc(cc);
                resty = Ty::plain(B_INT, 4, true);
            } else if opb == b"+" || opb == b"-" || opb == b"*" {
                let wide = lty.base == B_LONG || rty.base == B_LONG || lty.base == B_PTR || lty.base == B_SHORT || lty.base == B_CHAR;
                if opb == b"+" {
                    if wide { self.emit_bytes(&[0x48, 0x01, 0xC8]); }
                    else { self.emit_bytes(&[0x01, 0xC8]); }
                } else if opb == b"-" {
                    if wide { self.emit_bytes(&[0x48, 0x29, 0xC8]); }
                    else { self.emit_bytes(&[0x29, 0xC8]); }
                } else {
                    self.emit_bytes(&[0x48, 0x0F, 0xAF, 0xC1]); // imul rax, rcx (always 64-bit)
                    resty = Ty::plain(B_LONG, 8, true);
                }
                if rty.base == B_PTR && (opb == b"+" || opb == b"-") {
                    // pointer on right: result is pointer; for '-' commutative not meaningful, accept '+'
                    resty = decay(rty);
                }
            } else if opb == b"/" || opb == b"%" {
                if lty.signed {
                    self.emit_bytes(&[0x48, 0x99]);       // cqo
                    self.emit_bytes(&[0x48, 0xF7, 0xF9]); // idiv rcx
                } else {
                    self.emit_bytes(&[0x48, 0x31, 0xD2]);
                    self.emit_bytes(&[0x48, 0xF7, 0xF1]);
                }
                if opb == b"%" { self.mov_rax_rdx(); }
                resty = Ty::plain(B_LONG, 8, true);
            } else if opb == b"&" {
                self.emit_bytes(&[0x48, 0x21, 0xC8]);
            } else if opb == b"|" {
                self.emit_bytes(&[0x48, 0x09, 0xC8]);
            } else if opb == b"^" {
                self.emit_bytes(&[0x48, 0x31, 0xC8]);
            } else if opb == b"<<" {
                self.emit_bytes(&[0x48, 0xD3, 0xE0]);
            } else if opb == b">>" {
                if lty.signed { self.emit_bytes(&[0x48, 0xD3, 0xF8]); }
                else { self.emit_bytes(&[0x48, 0xD3, 0xE8]); }
            } else {
                self.err_tok(b"unsupported binary operator");
                return None;
            }
            left = Val { ty: resty, lval: false };
        }
        Some(left)
    }

    fn assign_expr(&mut self) -> Option<Ty> {
        let lhs = self.unary()?;
        let v = self.binary_rest(lhs, 1)?;
        // Assignment operators.
        if self.tok_kind() == TK_PUNC {
            let mut op = [0u8; 4];
            let l = self.tok().len().min(4);
            for k in 0..l { op[k] = self.tok()[k]; }
            let opb = &op[..l];
            let is_assign = opb == b"=" || opb == b"+=" || opb == b"-=" || opb == b"*=" ||
                opb == b"/=" || opb == b"%=" || opb == b"&=" || opb == b"|=" || opb == b"^=" ||
                opb == b"<<=" || opb == b">>=";
            if is_assign {
                if !v.lval {
                    self.err_tok(b"assignment requires an lvalue");
                    return None;
                }
                self.pos += 1;
                let ty = v.ty;
                if opb == b"=" {
                    self.push_rax(); // address
                    let _rt = self.assign_expr()?;
                    // Keep result type lhs.
                    self.pop_rcx();
                    self.store_rax_to_rcx_ty(ty);
                    return Some(ty);
                }
                // compound: addr in rax
                self.push_rax(); // addr
                self.load_ty_from_rax(ty);
                self.push_rax(); // old left
                let rt = self.assign_expr()?;
                self.mov_rax_rcx(); // rcx = right
                self.pop_rax();     // rax = old left
                if ty.base == B_PTR && (opb == b"+=" || opb == b"-=") {
                    let es = if ty.elem_size == 0 { 1 } else { ty.elem_size };
                    self.scale_rcx(es);
                }
                if opb == b"+=" { if ty.base == B_PTR { self.emit_bytes(&[0x48, 0x01, 0xC8]); } else { self.emit_bytes(&[0x01, 0xC8]); } }
                else if opb == b"-=" { if ty.base == B_PTR { self.emit_bytes(&[0x48, 0x29, 0xC8]); } else { self.emit_bytes(&[0x29, 0xC8]); } }
                else if opb == b"*=" { self.emit_bytes(&[0x48, 0x0F, 0xAF, 0xC1]); }
                else if opb == b"/=" || opb == b"%=" {
                    if ty.signed { self.emit_bytes(&[0x48, 0x99, 0x48, 0xF7, 0xF9]); }
                    else { self.emit_bytes(&[0x48, 0x31, 0xD2, 0x48, 0xF7, 0xF1]); }
                    if opb == b"%=" { self.mov_rax_rdx(); }
                }
                else if opb == b"&=" { self.emit_bytes(&[0x48, 0x21, 0xC8]); }
                else if opb == b"|=" { self.emit_bytes(&[0x48, 0x09, 0xC8]); }
                else if opb == b"^=" { self.emit_bytes(&[0x48, 0x31, 0xC8]); }
                else if opb == b"<<=" { self.emit_bytes(&[0x48, 0xD3, 0xE0]); }
                else if opb == b">>=" { if ty.signed { self.emit_bytes(&[0x48, 0xD3, 0xF8]); } else { self.emit_bytes(&[0x48, 0xD3, 0xE8]); } }
                self.pop_rcx(); // addr
                self.store_rax_to_rcx_ty(ty);
                let _ = rt;
                return Some(ty);
            }
        }
        if self.eat_punc(b"?") {
            self.materialize(v);
            self.emit_test_rax();
            let jfalse = match self.emit_jmp_placeholder(&[0x0F, 0x84]) { Some(x) => x, None => return None };
            let tt = self.assign_expr()?;
            if !self.expect_punc(b":") { return None; }
            let jend = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return None };
            self.patch_jmp_here(jfalse);
            let _ft = self.assign_expr()?;
            self.patch_jmp_here(jend);
            return Some(tt);
        }
        let t = self.materialize(v);
        Some(t)
    }
    // The materialization happens in `expr` via a separate path; but assign_expr
    // above returns only a type and may leave rax as an address. To keep the
    // contract simple, every caller of assign_expr expects rax to hold the
    // value, so materialize at the end unless an lvalue chain is still active.
    // We handle this by wrapping in `expr` and in `assign_value`.

    fn expr(&mut self) -> Option<Ty> {
        let mut t = self.assign_expr()?;
        while self.eat_punc(b",") {
            t = self.assign_expr()?;
        }
        Some(t)
    }

    // ---------------- statements & functions ----------------
    fn decode_string_tok(&mut self, ti: usize) -> Option<(usize, [u8; 512])> {
        let l = self.toks[ti].len as usize;
        if l > 1024 { self.err_tok(b"string literal too long"); return None; }
        let st = self.toks[ti].start as usize;
        let mut raw = [0u8; 1024];
        for k in 0..l { raw[k] = self.exp[st + k]; }
        let mut dec = [0u8; 512];
        let (n, _) = self.unescape(&raw[..l], 1, &mut dec, 511);
        Some((n, dec))
    }
    fn alloc_local(&mut self, name: &[u8; 24], nl: u16, ty: Ty) -> Option<i64> {
        if self.nlocals >= MAX_LOCALS { self.err_tok(b"too many local variables"); return None; }
        let sz = if ty.is_array { ty.size } else { ty.size };
        let add = if sz == 0 { 8 } else { (sz + 7) & !7u32 };
        self.frame_size += add as i32;
        let off = -(self.frame_size as i64);
        let i = self.nlocals;
        self.nlocals += 1;
        self.locals[i] = ZVAR;
        self.locals[i].name = *name;
        self.locals[i].nlen = nl;
        self.locals[i].ty = ty;
        self.locals[i].off = off;
        self.locals[i].used = true;
        Some(off)
    }
    fn local_decl(&mut self) -> bool {
        let base = match self.parse_type() { Some(t) => t, None => return false };
        if self.eat_punc(b";") { return true; }
        loop {
            let (ety, name, nl, is_arr, mut arr_len) = match self.parse_declarator_full(base) { Some(v) => v, None => return false };
            let mut ty = if is_arr { Self::with_array(ety, arr_len) } else { ety };
            // `char s[] = "..."`: size from string length + NUL.
            let mut str_init: Option<(usize, [u8; 512])> = None;
            if is_arr && arr_len == 0 {
                if self.is_punc(b"=") && self.pos + 1 < self.ntoks && self.toks[self.pos + 1].kind == TK_STR {
                    let (n, dec) = match self.decode_string_tok(self.pos + 1) { Some(v) => v, None => return false };
                    arr_len = (n + 1) as u32;
                    ty = Self::with_array(ety, arr_len);
                    // keep decoded bytes for later store
                    str_init = Some((n, dec));
                } else {
                    self.err_tok(b"array size missing");
                    return false;
                }
            }
            let off = match self.alloc_local(&name, nl, ty) { Some(o) => o, None => return false };
            if self.eat_punc(b"=") {
                if self.tok_kind() == TK_STR && (ty.is_array && ty.elem_size == 1) {
                    let (n, dec) = match self.decode_string_tok(self.pos) { Some(v) => v, None => return false };
                    self.pos += 1;
                    let copy_n = n.min((ty.size as usize).saturating_sub(1));
                    for k in 0..copy_n {
                        self.store_imm8_rbp((off as i32) + k as i32, dec[k]);
                    }
                    self.store_imm8_rbp((off as i32) + copy_n as i32, 0);
                    let _ = str_init;
                } else if self.eat_punc(b"{") {
                    let es = if ty.is_array { ty.elem_size.max(1) } else { 1 };
                    let n = if ty.is_array { ty.array_len as usize } else { 0 };
                    let mut i = 0usize;
                    while i < n && !self.is_punc(b"}") {
                        let _ = match self.assign_expr() { Some(t) => t, None => return false };
                        self.store_rax_rbp_sized((off as i32) + (i * es as usize) as i32, es);
                        i += 1;
                        if !self.eat_punc(b",") { break; }
                    }
                    if !self.expect_punc(b"}") { return false; }
                } else {
                    let _ = match self.assign_expr() { Some(t) => t, None => return false };
                    self.store_rax_rbp_sized(off as i32, ty.size.max(1));
                }
            }
            if self.eat_punc(b",") { continue; }
            if self.expect_punc(b";") { return true; } else { return false; }
        }
    }

    fn stmt(&mut self) -> bool {
        if self.has_err { return false; }
        if self.eat_punc(b";") { return true; }
        if self.eat_punc(b"{") {
            while !self.at_eof() && !self.is_punc(b"}") {
                if !self.stmt() { return false; }
            }
            return self.expect_punc(b"}");
        }
        if self.eat_id(b"return") {
            if self.eat_punc(b";") {
                self.emit_bytes(&[0x48, 0x31, 0xC0]);
            } else {
                let _ = match self.assign_expr() { Some(t) => t, None => return false };
                if !self.expect_punc(b";") { return false; }
            }
            if self.nret_patches >= 128 { self.err_tok(b"too many returns in function"); return false; }
            let at = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            self.ret_patches[self.nret_patches] = at as u32;
            self.nret_patches += 1;
            return true;
        }
        if self.eat_id(b"if") {
            if !self.expect_punc(b"(") { return false; }
            let _ = match self.assign_expr() { Some(t) => t, None => return false };
            if !self.expect_punc(b")") { return false; }
            self.emit_test_rax();
            let jfalse = match self.emit_jmp_placeholder(&[0x0F, 0x84]) { Some(x) => x, None => return false };
            if !self.stmt() { return false; }
            if self.eat_id(b"else") {
                let jend = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
                self.patch_jmp_here(jfalse);
                if !self.stmt() { return false; }
                self.patch_jmp_here(jend);
            } else {
                self.patch_jmp_here(jfalse);
            }
            return true;
        }
        if self.eat_id(b"while") {
            if !self.expect_punc(b"(") { return false; }
            let loop_start = self.text_len;
            let _ = match self.assign_expr() { Some(t) => t, None => return false };
            if !self.expect_punc(b")") { return false; }
            self.emit_test_rax();
            let jend = match self.emit_jmp_placeholder(&[0x0F, 0x84]) { Some(x) => x, None => return false };
            self.loop_depth += 1;
            if !self.stmt() { return false; }
            let jb = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            self.patch_rel32(jb, loop_start);
            self.patch_jmp_here(jend);
            self.patch_loop_patches(self.loop_depth, loop_start as usize, self.text_len);
            self.loop_depth -= 1;
            return true;
        }
        if self.eat_id(b"for") {
            if !self.expect_punc(b"(") { return false; }
            if self.is_type_start() {
                if !self.local_decl() { return false; } // consumes ';'
            } else if !self.eat_punc(b";") {
                let _ = match self.assign_expr() { Some(t) => t, None => return false };
                if !self.expect_punc(b";") { return false; }
            }
            let cond_start = self.text_len;
            let mut has_cond = false;
            if !self.is_punc(b";") {
                let _ = match self.assign_expr() { Some(t) => t, None => return false };
                has_cond = true;
            }
            if !self.expect_punc(b";") { return false; }
            // Step is executed after the body: emit a jump around it first.
            let jto_body = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            let step_start = self.text_len;
            if !self.is_punc(b")") {
                let _ = match self.assign_expr() { Some(t) => t, None => return false };
            }
            if !self.expect_punc(b")") { return false; }
            let jb_step = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            self.patch_rel32(jb_step, cond_start);
            self.patch_jmp_here(jto_body);
            let jend;
            if has_cond {
                self.emit_test_rax();
                jend = match self.emit_jmp_placeholder(&[0x0F, 0x84]) { Some(x) => x, None => return false };
            } else {
                jend = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            }
            self.loop_depth += 1;
            if !self.stmt() { return false; }
            let jback = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            self.patch_rel32(jback, step_start);
            self.patch_jmp_here(jend);
            // continue target for a for-loop is the step block
            self.patch_loop_patches(self.loop_depth, step_start, self.text_len);
            self.loop_depth -= 1;
            return true;
        }
        if self.eat_id(b"do") {
            let body_start = self.text_len;
            self.loop_depth += 1;
            if !self.stmt() { return false; }
            if !self.eat_id(b"while") { self.err_tok(b"expected 'while' after do body"); return false; }
            if !self.expect_punc(b"(") { return false; }
            let _ = match self.assign_expr() { Some(t) => t, None => return false };
            if !self.expect_punc(b")") { return false; }
            if !self.expect_punc(b";") { return false; }
            self.emit_test_rax();
            let jb = match self.emit_jmp_placeholder(&[0x0F, 0x85]) { Some(x) => x, None => return false };
            self.patch_rel32(jb, body_start);
            self.patch_loop_patches(self.loop_depth, body_start, self.text_len);
            self.loop_depth -= 1;
            return true;
        }
        if self.eat_id(b"break") {
            if self.loop_depth == 0 { self.err_tok(b"'break' outside loop"); return false; }
            if !self.expect_punc(b";") { return false; }
            if self.nbrk >= 128 { self.err_tok(b"too many break statements"); return false; }
            let at = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            self.brk_patches[self.nbrk] = at as u32;
            self.brk_depth[self.nbrk] = self.loop_depth;
            self.nbrk += 1;
            return true;
        }
        if self.eat_id(b"continue") {
            if self.loop_depth == 0 { self.err_tok(b"'continue' outside loop"); return false; }
            if !self.expect_punc(b";") { return false; }
            if self.ncont >= 128 { self.err_tok(b"too many continue statements"); return false; }
            let at = match self.emit_jmp_placeholder(&[0xE9]) { Some(x) => x, None => return false };
            self.cont_patches[self.ncont] = at as u32;
            self.cont_depth[self.ncont] = self.loop_depth;
            self.ncont += 1;
            return true;
        }
        if self.is_id(b"switch") || self.is_id(b"goto") || self.is_id(b"try") || self.is_id(b"throw") {
            self.err_tok(b"switch/goto/exceptions are not supported");
            return false;
        }
        if self.is_type_start() {
            return self.local_decl();
        }
        let _ = match self.assign_expr() { Some(t) => t, None => return false };
        if !self.expect_punc(b";") { return false; }
        true
    }
    fn patch_loop_patches(&mut self, depth: u16, cont_target: usize, break_target: usize) {
        let mut i = 0;
        while i < self.nbrk {
            if self.brk_depth[i] == depth {
                self.patch_rel32(self.brk_patches[i] as usize, break_target);
            }
            i += 1;
        }
        i = 0;
        while i < self.ncont {
            if self.cont_depth[i] == depth {
                self.patch_rel32(self.cont_patches[i] as usize, cont_target);
            }
            i += 1;
        }
    }

    fn add_local_with_off(&mut self, name: [u8; 24], nl: u16, ty: Ty, off: i64) {
        if self.nlocals >= MAX_LOCALS { return; }
        let i = self.nlocals;
        self.nlocals += 1;
        self.locals[i] = ZVAR;
        self.locals[i].name = name;
        self.locals[i].nlen = nl;
        self.locals[i].ty = ty;
        self.locals[i].off = off;
        self.locals[i].used = true;
    }
    fn add_func(&mut self, name: &[u8], off: u32) -> Option<usize> {
        if self.nfuncs >= MAX_FUNCS { self.err_tok(b"too many functions"); return None; }
        if self.find_func(name).is_some() { self.err_tok(b"redefinition of function"); return None; }
        let i = self.nfuncs;
        self.nfuncs += 1;
        self.funcs[i] = ZFUNC;
        let nl = name.len().min(23);
        for k in 0..nl { self.funcs[i].name[k] = name[k]; }
        self.funcs[i].nlen = nl as u16;
        self.funcs[i].off = off;
        self.funcs[i].defined = true;
        Some(i)
    }

    fn compile_function(&mut self, name: &[u8], ret_ty: Ty, params: &[ParamInfo], nparams: usize) -> bool {
        if !self.expect_punc(b"{") { return false; }
        let fn_start = self.code_pos();
        let fi = match self.add_func(name, fn_start) { Some(x) => x, None => return false };
        self.nlocals = 0;
        self.frame_size = 0;
        self.cur_ret_ty = ret_ty;
        self.nret_patches = 0;
        self.nbrk = 0;
        self.ncont = 0;
        self.loop_depth = 0;
        // push rbp; mov rbp,rsp; sub rsp, imm32 (patched after body)
        self.emit_bytes(&[0x55, 0x48, 0x89, 0xE5, 0x48, 0x81, 0xEC]);
        let frame_patch = self.text_len;
        self.emit32(0);
        for i in 0..nparams {
            let p = params[i];
            let sz = p.ty.size.max(1);
            let add = (sz + 7) & !7u32;
            self.frame_size += add as i32;
            let off = -(self.frame_size as i64);
            self.add_local_with_off(p.name, p.nlen, p.ty, off);
            // mov rax, arg_reg
            match i {
                0 => { let _ = self.emit_bytes(&[0x48, 0x89, 0xF8]); }
                1 => { let _ = self.emit_bytes(&[0x48, 0x89, 0xF0]); }
                2 => { let _ = self.emit_bytes(&[0x48, 0x89, 0xD0]); }
                3 => { let _ = self.emit_bytes(&[0x48, 0x89, 0xC8]); }
                4 => { let _ = self.emit_bytes(&[0x4C, 0x89, 0xC0]); }
                5 => { let _ = self.emit_bytes(&[0x4C, 0x89, 0xC8]); }
                _ => {}
            }
            self.store_rax_rbp_sized(off as i32, if p.ty.is_array { 8 } else { sz });
        }
        while !self.at_eof() && !self.is_punc(b"}") {
            if !self.stmt() { return false; }
        }
        if !self.expect_punc(b"}") { return false; }
        // Default return value 0 for falling off the end.
        self.emit_bytes(&[0x48, 0x31, 0xC0]);
        let epilogue = self.text_len;
        for k in 0..self.nret_patches {
            self.patch_rel32(self.ret_patches[k] as usize, epilogue);
        }
        self.emit_bytes(&[0x48, 0x89, 0xEC, 0x5D, 0xC3]);
        let frame_aligned = ((self.frame_size + 15) / 16) * 16;
        let fbs = (frame_aligned as u32).to_le_bytes();
        for k in 0..4 { self.text[frame_patch + k] = fbs[k]; }
        self.funcs[fi].size = self.code_pos() - fn_start;
        true
    }

    fn parse_params(&mut self) -> Option<([ParamInfo; 8], usize)> {
        let mut ps = [ZPARAM; 8];
        let mut n = 0usize;
        if self.eat_punc(b")") { return Some((ps, 0)); }
        loop {
            if self.is_id(b"void") && self.tok_slice(self.pos + 1) == b")" {
                self.pos += 2;
                return Some((ps, 0));
            }
            if self.is_punc(b"...") {
                self.pos += 1;
                if !self.expect_punc(b")") { return None; }
                return Some((ps, n));
            }
            let base = match self.parse_type() { Some(t) => t, None => return None };
            let mut ty = base;
            while self.eat_punc(b"*") { ty = ptr_to(ty); self.eat_id(b"const"); }
            let mut pn = [0u8; 24];
            let mut pnl = 0u16;
            if self.tok_kind() == TK_ID && !self.builtin_type_word() && self.find_typedef(self.tok()).is_none() {
                if !self.take_name(&mut pn, &mut pnl) { return None; }
            } else {
                pn[0] = b'_'; pn[1] = b'_'; pn[2] = b'p';
                pnl = 3;
            }
            if self.eat_punc(b"[") {
                let _ = self.parse_array_len()?;
                if !self.expect_punc(b"]") { return None; }
                ty = ptr_to(ty);
            }
            if n >= 6 {
                self.err_tok(b"too many function parameters (max 6)");
                return None;
            }
            ps[n].name = pn;
            ps[n].nlen = pnl;
            ps[n].ty = ty;
            n += 1;
            if self.eat_punc(b",") { continue; }
            if !self.expect_punc(b")") { return None; }
            return Some((ps, n));
        }
    }

    fn alloc_global(&mut self, name: &[u8], ty: Ty) -> Option<usize> {
        if self.nglobals >= MAX_GLOBALS { self.err_tok(b"too many global variables"); return None; }
        let size = if ty.is_array { ty.size } else { ty.size }.max(1) as usize;
        let off = (self.data_len + 7) & !7usize;
        if off + size > DATA_MAX { self.err_tok(b"data segment overflow"); return None; }
        for k in self.data_len..off + size { self.data[k] = 0; }
        self.data_len = off + size;
        let i = self.nglobals;
        self.nglobals += 1;
        self.globals[i] = ZVAR;
        self.globals[i].name[..name.len()].copy_from_slice(name);
        self.globals[i].nlen = name.len() as u16;
        self.globals[i].ty = ty;
        self.globals[i].off = (DATA_VA + off as u64) as i64;
        self.globals[i].used = true;
        Some(i)
    }
    fn store_data_i64(&mut self, off: usize, sz: usize, v: i64) {
        let bs = (v as u64).to_le_bytes();
        for k in 0..sz.min(8) {
            if off + k < DATA_MAX { self.data[off + k] = bs[k]; }
        }
    }

    fn top_decl(&mut self) -> bool {
        // typedef
        if self.eat_id(b"typedef") {
            let base = match self.parse_type() { Some(t) => t, None => return false };
            loop {
                let (ty, name, nl, _is_arr) = match self.parse_declarator(base, false) { Some(v) => v, None => return false };
                if self.ntypedefs >= MAX_TYPEDEFS {
                    self.err_tok(b"too many typedefs");
                    return false;
                }
                let i = self.ntypedefs;
                self.ntypedefs += 1;
                self.typedefs[i] = ZTYPENAME;
                self.typedefs[i].name = name;
                self.typedefs[i].nlen = nl;
                self.typedefs[i].ty = ty;
                if self.eat_punc(b",") { continue; }
                if !self.expect_punc(b";") { return false; }
                return true;
            }
        }
        if self.eat_id(b"using") {
            // using namespace X;  |  using Name = Type;
            if self.eat_id(b"namespace") {
                if self.tok_kind() == TK_ID { self.pos += 1; }
                if self.eat_punc(b"=") { if self.tok_kind() == TK_ID { self.pos += 1; } }
                return self.expect_punc(b";");
            }
            let mut name = [0u8; 24];
            let mut nl = 0u16;
            if !self.take_name(&mut name, &mut nl) { return false; }
            if self.expect_punc(b"=") {
                let ty = match self.parse_type() { Some(t) => t, None => return false };
                if self.ntypedefs < MAX_TYPEDEFS {
                    let i = self.ntypedefs;
                    self.ntypedefs += 1;
                    self.typedefs[i] = ZTYPENAME;
                    self.typedefs[i].name = name;
                    self.typedefs[i].nlen = nl;
                    self.typedefs[i].ty = ty;
                }
            }
            return self.expect_punc(b";");
        }
        if self.eat_punc(b";") { return true; }
        if self.is_id(b"namespace") || self.is_id(b"template") || self.is_id(b"extern") && false {
            self.err_tok(b"namespaces/templates are not supported yet");
            return false;
        }
        let base = match self.parse_type() { Some(t) => t, None => return false };
        // struct definition with no variable
        if self.eat_punc(b";") { return true; }
        let init = match self.parse_declarator_full(base) { Some(v) => v, None => return false };
        let (mut ty, mut name, mut nl, mut is_arr, mut arr_len) = init;
        if self.eat_punc(b"(") {
            let (params, nparams) = match self.parse_params() { Some(v) => v, None => return false };
            if self.eat_punc(b";") { return true; }
            return self.compile_function(&name[..nl as usize], ty, &params, nparams);
        }
        loop {
            let mut ty2 = if is_arr { Self::with_array(ty, arr_len) } else { ty };
            if is_arr && arr_len == 0 && self.is_punc(b"=") && self.pos + 1 < self.ntoks
                && self.toks[self.pos + 1].kind == TK_STR {
                let (n, _dec) = match self.decode_string_tok(self.pos + 1) { Some(v) => v, None => return false };
                arr_len = (n + 1) as u32;
                ty2 = Self::with_array(ty, arr_len);
            }
            let gi = match self.alloc_global(&name[..nl as usize], ty2) { Some(x) => x, None => return false };
            let addr = self.globals[gi].off as u64;
            let doff = (addr - DATA_VA) as usize;
            if self.eat_punc(b"=") {
                if self.tok_kind() == TK_STR {
                    let (n, dec) = match self.decode_string_tok(self.pos) { Some(v) => v, None => return false };
                    if ty2.is_array && ty2.elem_size == 1 {
                        self.pos += 1;
                        let cp = n.min((ty2.size as usize).saturating_sub(1));
                        for k in 0..cp { if doff + k < DATA_MAX { self.data[doff + k] = dec[k]; } }
                        if doff + cp < DATA_MAX { self.data[doff + cp] = 0; }
                    } else if ty2.base == B_PTR {
                        let saddr = match self.intern_string(self.pos) { Some(x) => x, None => return false };
                        self.pos += 1;
                        self.store_data_i64(doff, 8, saddr as i64);
                    } else {
                        self.err_tok(b"invalid string initializer");
                        return false;
                    }
                } else if self.eat_punc(b"{") {
                    let es = if ty2.is_array { ty2.elem_size.max(1) as usize } else { 8 };
                    let count = if ty2.is_array { ty2.array_len as usize } else { 0 };
                    let mut i = 0usize;
                    while i < count && !self.is_punc(b"}") {
                        let v = match self.const_expr() { Some(x) => x, None => return false };
                        self.store_data_i64(doff + i * es, es.min(8), v);
                        i += 1;
                        if !self.eat_punc(b",") { break; }
                    }
                    if !self.expect_punc(b"}") { return false; }
                } else {
                    let v = match self.const_expr() { Some(x) => x, None => return false };
                    self.store_data_i64(doff, (if ty2.is_array { 8 } else { ty2.size.max(1) as usize }).min(8), v);
                }
            }
            if self.eat_punc(b",") {
                let nxt = match self.parse_declarator_full(base) { Some(v) => v, None => return false };
                ty = nxt.0; name = nxt.1; nl = nxt.2; is_arr = nxt.3; arr_len = nxt.4;
                continue;
            }
            return self.expect_punc(b";");
        }
    }

    fn emit_start(&mut self) {
        self.entry_off = 0;
        // call main (rel32 fixup)
        self.emit_b(0xE8);
        let off = self.code_pos();
        self.emit32(0);
        let _ = self.add_fixup(off, b"main");
        self.emit_bytes(&[0x48, 0x89, 0xC7]); // mov rdi, rax
        self.emit_syscall(60);
        self.emit_bytes(&[0x0F, 0x0B]);
    }

    fn resolve_fixups(&mut self) -> bool {
        if self.find_func(b"main").is_none() {
            self.err_set(b"undefined reference to 'main'", 0);
            return false;
        }
        let mut i = 0;
        while i < self.nfixups {
            let f = self.fixups[i];
            let name = &f.name[..f.nlen as usize];
            let target = match self.find_func(name) {
                Some(fi) => self.funcs[fi].off as i64,
                None => {
                    let mut msg = [0u8; 96];
                    let p = b"undefined reference to '";
                    let mut k = 0usize;
                    while k < p.len() { msg[k] = p[k]; k += 1; }
                    let n = name.len().min(40);
                    for x in 0..n { msg[k] = name[x]; k += 1; }
                    msg[k] = b'\''; k += 1;
                    self.err_set(&msg[..k], 0);
                    return false;
                }
            };
            let at = f.off as usize;
            if at + 4 > self.text_len { self.err_set(b"bad fixup", 0); return false; }
            let rel = (target - (at as i64 + 4)) as i32;
            let bs = rel.to_le_bytes();
            for k in 0..4 { self.text[at + k] = bs[k]; }
            i += 1;
        }
        true
    }
}

#[derive(Clone, Copy)]
struct ParamInfo { name: [u8; 24], nlen: u16, ty: Ty }
const ZPARAM: ParamInfo = ParamInfo { name: [0; 24], nlen: 0, ty: Ty::zero() };

fn oput(out: &mut [u8], off: usize, b: u8) -> Option<()> {
    if off < out.len() { out[off] = b; Some(()) } else { None }
}
fn oput32(out: &mut [u8], off: usize, v: u32) -> Option<()> {
    let bs = v.to_le_bytes();
    for k in 0..4 { oput(out, off + k, bs[k])?; }
    Some(())
}
fn oput64(out: &mut [u8], off: usize, v: u64) -> Option<()> {
    let bs = v.to_le_bytes();
    for k in 0..8 { oput(out, off + k, bs[k])?; }
    Some(())
}
fn align_up(v: usize, a: usize) -> usize { (v + a - 1) / a * a }

impl Compiler {
    fn serialize(&mut self, out: &mut [u8]) -> Option<usize> {
        let has_ro = self.ro_len > 0;
        let has_data = self.data_len > 0;
        let seg_count = 1 + if has_ro { 1 } else { 0 } + if has_data { 1 } else { 0 };
        // Count symbols: defined functions + globals.
        let mut sym_count = 0usize;
        let mut i = 0;
        while i < self.nfuncs { if self.funcs[i].defined { sym_count += 1; } i += 1; }
        i = 0;
        while i < self.nglobals { if self.globals[i].used { sym_count += 1; } i += 1; }
        if sym_count > 256 { self.err_set(b"too many symbols", 0); return None; }
        let mut sym_name_off = [0u32; 256];
        let seg_tbl = 48usize;
        let sym_tbl = seg_tbl + seg_count * 32;
        let rel_tbl = sym_tbl + sym_count * 24;
        let str_tbl = rel_tbl; // rel_count = 0
        if str_tbl + 2 >= out.len() { self.err_set(b"output buffer too small", 0); return None; }
        let mut sp = str_tbl;
        out[sp] = 0; sp += 1;
        let mut si = 0usize;
        i = 0;
        while i < self.nfuncs {
            if self.funcs[i].defined {
                let f = self.funcs[i];
                if sp + f.nlen as usize + 1 > out.len() { self.err_set(b"output buffer too small", 0); return None; }
                sym_name_off[si] = (sp - str_tbl) as u32;
                for k in 0..f.nlen as usize { out[sp] = f.name[k]; sp += 1; }
                out[sp] = 0; sp += 1;
                si += 1;
            }
            i += 1;
        }
        i = 0;
        while i < self.nglobals {
            if self.globals[i].used {
                let g = self.globals[i];
                if sp + g.nlen as usize + 1 > out.len() { self.err_set(b"output buffer too small", 0); return None; }
                sym_name_off[si] = (sp - str_tbl) as u32;
                for k in 0..g.nlen as usize { out[sp] = g.name[k]; sp += 1; }
                out[sp] = 0;
                sp += 1;
                si += 1;
            }
            i += 1;
        }
        let text_file = align_up(sp, 4096);
        if text_file + self.text_len > out.len() { self.err_set(b"NUC image too large", 0); return None; }
        let mut cursor = text_file + self.text_len;
        let ro_file = if has_ro { let v = align_up(cursor, 4096); cursor = v + self.ro_len; v } else { 0 };
        let data_file = if has_data { let v = align_up(cursor, 4096); cursor = v + self.data_len; v } else { 0 };
        if cursor > out.len() { self.err_set(b"NUC image too large", 0); return None; }

        // Header
        out[0] = 0x4E; out[1] = 0x55; out[2] = 0x43; out[3] = 0x21;
        oput32(out, 4, 0x0100)?;
        oput32(out, 6, 0x0005)?; // 64-bit + static
        oput32(out, 8, self.entry_off)?;
        oput32(out, 12, ((sym_count as u32) << 16) | (seg_count as u32))?;
        oput32(out, 16, str_tbl as u32)?;
        oput32(out, 20, rel_tbl as u32)?;
        oput32(out, 24, 0x0080_0000)?;
        oput32(out, 28, 0)?; // rel_count
        for k in 32..48 { out[k] = 0; }

        // Segment table
        let mut row = seg_tbl;
        let write_seg = |out: &mut [u8], row: usize, typ: u32, foff: u32, vaddr: u64, size: u64, flags: u32| -> Option<()> {
            oput32(out, row, typ)?;
            oput32(out, row + 4, foff)?;
            oput64(out, row + 8, vaddr)?;
            oput64(out, row + 16, size)?;
            oput32(out, row + 24, flags)?;
            oput32(out, row + 28, 0)?;
            Some(())
        };
        write_seg(out, row, 0, text_file as u32, TEXT_VA, self.text_len as u64, 0x0D)?;
        row += 32;
        if has_ro {
            write_seg(out, row, 3, ro_file as u32, RODATA_VA, self.ro_len as u64, 0x09)?;
            row += 32;
        }
        if has_data {
            write_seg(out, row, 1, data_file as u32, DATA_VA, self.data_len as u64, 0x0B)?;
            row += 32;
        }
        let _ = row;

        // Symbol table
        let mut srow = sym_tbl;
        let mut idx = 0usize;
        i = 0;
        while i < self.nfuncs {
            if self.funcs[i].defined {
                let f = self.funcs[i];
                oput32(out, srow, sym_name_off[idx])?;
                out[srow + 4] = 1; // FUNC
                out[srow + 5] = 1; // GLOBAL
                oput32(out, srow + 6, 0)?; // shndx = text (little u16 + padding bytes)
                out[srow + 6] = 0; out[srow + 7] = 0;
                oput64(out, srow + 8, f.off as u64)?;
                oput64(out, srow + 16, f.size as u64)?;
                srow += 24;
                idx += 1;
            }
            i += 1;
        }
        let data_shndx: u16 = if has_ro { 2 } else { 1 };
        i = 0;
        while i < self.nglobals {
            if self.globals[i].used {
                let g = self.globals[i];
                oput32(out, srow, sym_name_off[idx])?;
                out[srow + 4] = 2; // OBJECT
                out[srow + 5] = 1; // GLOBAL
                out[srow + 6] = (data_shndx & 0xff) as u8;
                out[srow + 7] = (data_shndx >> 8) as u8;
                oput64(out, srow + 8, (g.off as u64) - DATA_VA)?;
                oput64(out, srow + 16, g.ty.size.max(1) as u64)?;
                srow += 24;
                idx += 1;
            }
            i += 1;
        }
        // Payloads
        for k in 0..self.text_len { out[text_file + k] = self.text[k]; }
        if has_ro { for k in 0..self.ro_len { out[ro_file + k] = self.ro[k]; } }
        if has_data { for k in 0..self.data_len { out[data_file + k] = self.data[k]; } }
        Some(cursor)
    }
}

pub fn compile(source_path: &[u8], source: &[u8], io: &mut dyn FileIo,
               write_nr: u8, out: &mut [u8], diag: &mut dyn DiagSink) -> Option<usize> {
    let c = unsafe { &mut *core::ptr::addr_of_mut!(CC) };
    c.exp_len = 0;
    c.ntoks = 0; c.pos = 0;
    c.nmacros = 0; c.cond_depth = 0; c.nonce = 0;
    c.text_len = 0; c.ro_len = 0; c.data_len = 0; c.entry_off = 0;
    c.nstructs = 0; c.ntypedefs = 0; c.nenum = 0;
    c.nfuncs = 0; c.nglobals = 0; c.nlocals = 0; c.nfixups = 0;
    c.frame_size = 0; c.nret_patches = 0; c.nbrk = 0; c.ncont = 0; c.loop_depth = 0;
    c.err_len = 0; c.err_line = 0; c.has_err = false;
    c.write_nr = write_nr;
    if source.len() > SRC_MAX {
        c.err_set(b"source file too large", 0);
    } else {
        for k in 0..source.len() { c.inc_bufs[0][k] = source[k]; }
        if c.exp_push_bytes(PRELUDE) && c.exp_push(b'\n') {
            let ok = c.pp_file(0, source_path, source.len(), io);
            if ok && !c.has_err {
                if c.lex() {
                    c.emit_start();
                    while !c.at_eof() && !c.has_err {
                        let before = c.pos;
                        if !c.top_decl() { break; }
                        if c.pos == before { c.err_tok(b"parser made no progress"); break; }
                    }
                    if !c.has_err && c.resolve_fixups() {
                        if let Some(n) = c.serialize(out) { return Some(n); }
                    }
                }
            }
        }
    }
    // Build a readable diagnostic.
    let mut msg = [0u8; 256];
    let mut k = 0usize;
    let pn = source_path.len().min(80);
    for x in 0..pn { msg[k] = source_path[x]; k += 1; }
    msg[k] = b':'; k += 1;
    // decimal line
    let mut line = c.err_line;
    if line == 0 {
        // try current token line
        let tl = if c.pos < c.ntoks { c.toks[c.pos].line } else { 0 };
        line = tl;
    }
    let mut tmp = [0u8; 12];
    let mut tn = 0usize;
    let mut lv = line;
    if lv == 0 { tmp[0] = b'0'; tn = 1; }
    while lv > 0 && tn < 12 { tmp[tn] = b'0' + (lv % 10) as u8; lv /= 10; tn += 1; }
    while tn > 0 { tn -= 1; if k < 250 { msg[k] = tmp[tn]; k += 1; } }
    let p2 = b": error: ";
    for &x in p2 { if k < 250 { msg[k] = x; k += 1; } }
    for x in 0..c.err_len { if k < 254 { msg[k] = c.err[x]; k += 1; } }
    msg[k] = b'\n'; k += 1;
    diag.diag(&msg[..k]);
    None
}
