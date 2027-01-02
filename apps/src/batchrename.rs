//! Novus OS - 批量重命名规则引擎（无分配、固定缓冲区）。
//!
//! 批量重命名应用把「原名 -> 新名」的计算全部放在这里，方便宿主机
//! 回归测试直接编译同一份代码。三种规则：
//!
//!   1. 序列命名：模板支持 `{name}` 原名（不含扩展名）、`{n}` 序号、
//!      `{ext}` 带点扩展名；`{{` / `}}` 表示字面花括号。模板必须含
//!      `{n}`。未写 `{ext}` 且勾选「保留扩展名」时自动补回原扩展名。
//!   2. 查找替换：字面文本替换（全部出现），可选区分大小写、仅改主名。
//!   3. 正则改名：内置小型字节码正则（UTF-8 感知的 `.`、字符类、分组、
//!      交替、`* + ?` 与 `{m,n}` 重复、锚点 `^ $`、非捕获组 `(?:...)`、
//!      `\d \w \s` 及其反集），替换串支持 `$0`、`$1`..`$9`、`$&`、`$$`。
//!
//! 所有输出名都会经过 `validate_name`：非空、不超过 `NAME_MAX` 字节、不是
//! `.` / `..`、不含 `/` 或 NUL、且必须是合法 UTF-8。

pub const NAME_MAX: usize = 56;
pub const PLAN_MAX: usize = 128;
pub const PLAN_SKIP: u8 = 0;
pub const PLAN_UNCHANGED: u8 = 1;
pub const PLAN_RENAME: u8 = 2;
pub const PLAN_ERROR: u8 = 3;
pub const MAX_GROUPS: usize = 9;
const CAP_SLOTS: usize = (MAX_GROUPS + 1) * 2;
const SENT: u16 = 0xFFFF;
const MAX_CLASSES: usize = 16;
const MAX_INST: usize = 192;
const MAX_AST: usize = 96;
const MAX_NEST: u8 = 16;
const MAX_REP_DEPTH: u8 = 64;
const QUANT_MAX: u16 = 64;
const INF: u16 = 0xFFFF;
const MAX_STACK: usize = 96;
const MAX_STEPS: u32 = 60_000;

/* ---- common name helpers ---------------------------------------------- */

pub fn validate_name(name: &str) -> Result<(), &'static str> {
    let b = name.as_bytes();
    if b.is_empty() {
        return Err("目标文件名为空");
    }
    if b.len() > NAME_MAX {
        return Err("目标文件名过长");
    }
    if name == "." || name == ".." {
        return Err("目标文件名不能是 . 或 ..");
    }
    if b.iter().any(|&c| c == b'/' || c == 0) {
        return Err("目标文件名含非法字符");
    }
    Ok(())
}

/// Split `name` into `(stem, ext)` where `ext` keeps its leading dot.
/// A leading dot alone (".bashrc") is part of the stem, not an extension.
pub fn split_ext(name: &str) -> (&str, &str) {
    let b = name.as_bytes();
    let mut i = b.len();
    while i > 1 {
        i -= 1;
        if b[i] == b'.' {
            return (&name[..i], &name[i..]);
        }
    }
    (name, "")
}

/// Strict unsigned decimal parser used by the app's numeric fields.
pub fn parse_u32(s: &str) -> Option<u32> {
    let b = s.as_bytes();
    if b.is_empty() || b.len() > 9 {
        return None;
    }
    let mut v: u32 = 0;
    for &c in b {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u32)?;
    }
    Some(v)
}

struct Out<'a> {
    buf: &'a mut [u8],
    len: usize,
    cap: usize,
}

impl<'a> Out<'a> {
    fn new(buf: &'a mut [u8]) -> Out<'a> {
        let cap = buf.len().min(NAME_MAX);
        Out { buf, len: 0, cap }
    }

    fn push(&mut self, bytes: &[u8]) -> Result<(), &'static str> {
        if self.len + bytes.len() > self.cap {
            return Err("目标文件名过长");
        }
        self.buf[self.len..self.len + bytes.len()].copy_from_slice(bytes);
        self.len += bytes.len();
        Ok(())
    }
}

fn write_u32_padded(v: u32, width: usize, out: &mut Out<'_>) -> Result<(), &'static str> {
    let mut digits = [0u8; 10];
    let mut n = 0usize;
    let mut x = v;
    loop {
        digits[n] = b'0' + (x % 10) as u8;
        n += 1;
        x /= 10;
        if x == 0 {
            break;
        }
    }
    let mut pad = width.saturating_sub(n);
    while pad > 0 {
        out.push(b"0")?;
        pad -= 1;
    }
    while n > 0 {
        n -= 1;
        out.push(&digits[n..n + 1])?;
    }
    Ok(())
}

fn eq_name_ci(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut i = 0usize;
    while i < a.len() {
        let x = if a[i].is_ascii_uppercase() { a[i] + 32 } else { a[i] };
        let y = if b[i].is_ascii_uppercase() { b[i] + 32 } else { b[i] };
        if x != y {
            return false;
        }
        i += 1;
    }
    true
}

/// Resolve batch-level name conflicts after every selected row has a
/// candidate. Rows already marked `PLAN_UNCHANGED` / `PLAN_ERROR` stay as
/// they are; `PLAN_RENAME` rows that collide (case-insensitively, the way a
/// FAT or NTFS volume compares names) with each other or with an entry that
/// stays put are downgraded to `PLAN_ERROR`. A target that equals another
/// row's *source* name is allowed: the app moves every source through a
/// temporary name first, so rotations and swaps never clobber a file.
pub fn resolve_conflicts(
    orig: &[&str],
    new_names: &mut [[u8; NAME_MAX]],
    new_lens: &mut [u8],
    kinds: &mut [u8],
    notes: &mut [&'static str],
) {
    let n = orig.len().min(kinds.len()).min(new_names.len())
        .min(new_lens.len()).min(notes.len()).min(PLAN_MAX);
    let mut conflict = [false; PLAN_MAX];
    let mut note_dup = [false; PLAN_MAX];
    let mut note_exist = [false; PLAN_MAX];

    for i in 0..n {
        if kinds[i] != PLAN_RENAME {
            continue;
        }
        let ci = new_lens[i] as usize;
        let ci = ci.min(NAME_MAX);
        for j in 0..n {
            if j == i || kinds[j] != PLAN_RENAME {
                continue;
            }
            let cj = (new_lens[j] as usize).min(NAME_MAX);
            if eq_name_ci(&new_names[i][..ci], &new_names[j][..cj]) {
                conflict[i] = true;
                conflict[j] = true;
                note_dup[i] = true;
                note_dup[j] = true;
            }
        }
    }

    for i in 0..n {
        if kinds[i] != PLAN_RENAME {
            continue;
        }
        let ci = (new_lens[i] as usize).min(NAME_MAX);
        for j in 0..n {
            if j == i || kinds[j] == PLAN_RENAME {
                continue; /* moving rows vacate their old names */
            }
            if eq_name_ci(&new_names[i][..ci], orig[j].as_bytes()) {
                conflict[i] = true;
                note_exist[i] = true;
            }
        }
    }

    for i in 0..n {
        if conflict[i] {
            kinds[i] = PLAN_ERROR;
            notes[i] = if note_exist[i] {
                "目标已存在"
            } else if note_dup[i] {
                "批量内有重名目标"
            } else {
                "目标重名"
            };
        }
    }
}

/* ---- sequence mode ---------------------------------------------------- */

/// Validate a sequence template before any row is evaluated. Returns the
/// error text shown beside the field, or Ok when the template is usable.
pub fn validate_sequence_template(tmpl: &str) -> Result<(), &'static str> {
    let b = tmpl.as_bytes();
    let mut i = 0usize;
    let mut saw_n = false;
    while i < b.len() {
        if b[i] == b'{' {
            if i + 1 < b.len() && b[i + 1] == b'{' {
                i += 2;
                continue;
            }
            let start = i + 1;
            let mut j = start;
            while j < b.len() && b[j] != b'}' {
                if b[j] == b'{' {
                    return Err("模板占位符未闭合");
                }
                j += 1;
            }
            if j >= b.len() {
                return Err("模板占位符未闭合");
            }
            let tok = &tmpl[start..j];
            match tok {
                "name" => {}
                "n" => saw_n = true,
                "ext" => {}
                _ => return Err("未知占位符（支持 {name} {n} {ext}）"),
            }
            i = j + 1;
        } else {
            i += 1;
        }
    }
    if !saw_n {
        return Err("序列模板必须包含 {n}");
    }
    Ok(())
}

/// Build the new name for `orig` at selected-item position `index`
/// (number = `start + index * step`, zero-padded to `digits`).
pub fn sequence_name(
    orig: &str,
    tmpl: &str,
    index: u32,
    start: u32,
    step: u32,
    digits: u32,
    keep_ext: bool,
    out: &mut [u8],
) -> Result<usize, &'static str> {
    validate_sequence_template(tmpl)?;
    if !(1..=9).contains(&digits) {
        return Err("位数应为 1-9");
    }
    if step == 0 {
        return Err("步长必须大于 0");
    }
    let num = step
        .checked_mul(index)
        .and_then(|v| start.checked_add(v))
        .ok_or("序号超出范围")?;
    let (stem, ext) = split_ext(orig);
    let tb = tmpl.as_bytes();
    let mut w = Out::new(out);
    let mut i = 0usize;
    let mut saw_ext = false;
    while i < tb.len() {
        if tb[i] == b'{' && i + 1 < tb.len() && tb[i + 1] == b'{' {
            w.push(b"{")?;
            i += 2;
        } else if tb[i] == b'}' && i + 1 < tb.len() && tb[i + 1] == b'}' {
            w.push(b"}")?;
            i += 2;
        } else if tb[i] == b'{' {
            let start_tok = i + 1;
            let mut j = start_tok;
            while j < tb.len() && tb[j] != b'}' {
                j += 1;
            }
            /* validate_sequence_template already checked the braces. */
            if j >= tb.len() {
                return Err("模板占位符未闭合");
            }
            match &tmpl[start_tok..j] {
                "name" => w.push(stem.as_bytes())?,
                "ext" => {
                    saw_ext = true;
                    w.push(ext.as_bytes())?;
                }
                "n" => write_u32_padded(num, digits as usize, &mut w)?,
                _ => return Err("未知占位符（支持 {name} {n} {ext}）"),
            }
            i = j + 1;
        } else {
            let start_b = i;
            i += 1;
            while i < tb.len() && tb[i] != b'{' && tb[i] != b'}' {
                i += 1;
            }
            w.push(&tb[start_b..i])?;
        }
    }
    if keep_ext && !saw_ext {
        w.push(ext.as_bytes())?;
    }
    let s = core::str::from_utf8(&w.buf[..w.len]).map_err(|_| "目标文件名不是有效的 UTF-8")?;
    validate_name(s)?;
    Ok(w.len)
}

/* ---- find / replace mode ---------------------------------------------- */

fn eq_byte_ci(a: u8, b: u8, match_case: bool) -> bool {
    if match_case {
        a == b
    } else if a.is_ascii_uppercase() {
        a + 32 == b || a == b
    } else if a.is_ascii_lowercase() {
        a == b || a - 32 == b
    } else {
        a == b
    }
}

fn find_at(hay: &[u8], at: usize, needle: &[u8], match_case: bool) -> bool {
    if at + needle.len() > hay.len() {
        return false;
    }
    let mut k = 0usize;
    while k < needle.len() {
        if !eq_byte_ci(hay[at + k], needle[k], match_case) {
            return false;
        }
        k += 1;
    }
    true
}

pub fn find_replace_name(
    orig: &str,
    find: &str,
    replace: &str,
    match_case: bool,
    keep_ext: bool,
    out: &mut [u8],
) -> Result<usize, &'static str> {
    if find.is_empty() {
        return Err("查找内容不能为空");
    }
    if replace.as_bytes().iter().any(|&c| c == b'/' || c == 0) {
        return Err("替换文本含非法字符");
    }
    let (stem, ext) = split_ext(orig);
    let target = if keep_ext { stem } else { orig };
    let tb = target.as_bytes();
    let fb = find.as_bytes();
    let mut w = Out::new(out);
    let mut i = 0usize;
    while i < tb.len() {
        if find_at(tb, i, fb, match_case) {
            w.push(replace.as_bytes())?;
            i += fb.len();
        } else {
            let start = i;
            if tb[i] >= 0x80 {
                i += char_len_at(tb, i);
            } else {
                i += 1;
            }
            w.push(&tb[start..i])?;
        }
    }
    if keep_ext {
        w.push(ext.as_bytes())?;
    }
    let s = core::str::from_utf8(&w.buf[..w.len]).map_err(|_| "目标文件名不是有效的 UTF-8")?;
    validate_name(s)?;
    Ok(w.len)
}

/* ---- small regular expression engine ---------------------------------- */

fn bit_set(bits: &mut [u64; 4], b: u8) {
    bits[(b >> 6) as usize] |= 1u64 << (b & 63);
}

fn bit_get(bits: &[u64; 4], b: u8) -> bool {
    (bits[(b >> 6) as usize] & (1u64 << (b & 63))) != 0
}

fn char_len_at(hay: &[u8], pos: usize) -> usize {
    if pos >= hay.len() {
        return 0;
    }
    let b = hay[pos];
    let n = if b < 0x80 {
        1
    } else if b & 0xE0 == 0xC0 {
        2
    } else if b & 0xF0 == 0xE0 {
        3
    } else if b & 0xF8 == 0xF0 {
        4
    } else {
        1
    };
    n.min(hay.len() - pos)
}

fn base_class_bits(kind: u8) -> [u64; 4] {
    let mut bits = [0u64; 4];
    let mut b = 0u16;
    while b < 256 {
        let c = b as u8;
        let hit = match kind {
            b'd' => c.is_ascii_digit(),
            b'w' => c.is_ascii_alphanumeric() || c == b'_',
            b's' => c == b' ' || (9..=13).contains(&c),
            _ => false,
        };
        if hit {
            bit_set(&mut bits, c);
        }
        b += 1;
    }
    bits
}

fn expand_ascii_case(bits: &mut [u64; 4]) {
    let mut c = b'A';
    while c <= b'Z' {
        let lo = c + 32;
        if bit_get(bits, c) || bit_get(bits, lo) {
            bit_set(bits, c);
            bit_set(bits, lo);
        }
        c += 1;
    }
}

#[derive(Clone, Copy)]
struct ClassDef {
    bits: [u64; 4],
    neg: bool,
}

fn class_matches(cls: &ClassDef, hay: &[u8], pos: usize) -> bool {
    let b = hay[pos];
    let inside = if b < 0x80 {
        bit_get(&cls.bits, b)
    } else {
        let n = char_len_at(hay, pos);
        let mut all = true;
        let mut k = 0usize;
        while k < n {
            if !bit_get(&cls.bits, hay[pos + k]) {
                all = false;
                break;
            }
            k += 1;
        }
        all
    };
    inside != cls.neg
}

#[derive(Clone, Copy)]
struct AstNode {
    kind: u8,
    a: u16,
    b: u16,
    c: u16,
    ch: u8,
    flags: u8,
}

const K_EMPTY: u8 = 0;
const K_LIT: u8 = 1;
const K_ANY: u8 = 2;
const K_CLASS: u8 = 3;
const K_BOL: u8 = 4;
const K_EOL: u8 = 5;
const K_CAT: u8 = 6;
const K_ALT: u8 = 7;
const K_REP: u8 = 8;
const K_GROUP: u8 = 9;

#[derive(Clone, Copy)]
enum ClassItem {
    Byte(u8),
    Set([u64; 4], bool),
}

struct Parser<'a> {
    pat: &'a [u8],
    pos: usize,
    nodes: [AstNode; MAX_AST],
    n_nodes: usize,
    classes: [ClassDef; MAX_CLASSES],
    n_classes: usize,
    ngroups: u8,
    icase: bool,
}

impl<'a> Parser<'a> {
    fn new(pattern: &'a str, icase: bool) -> Parser<'a> {
        let blank = AstNode { kind: K_EMPTY, a: 0, b: 0, c: 0, ch: 0, flags: 0 };
        Parser {
            pat: pattern.as_bytes(),
            pos: 0,
            nodes: [blank; MAX_AST],
            n_nodes: 0,
            classes: [ClassDef { bits: [0; 4], neg: false }; MAX_CLASSES],
            n_classes: 0,
            ngroups: 0,
            icase,
        }
    }

    fn add_node(&mut self, node: AstNode) -> Result<u16, &'static str> {
        if self.n_nodes >= MAX_AST {
            return Err("正则表达式过长");
        }
        let idx = self.n_nodes as u16;
        self.nodes[self.n_nodes] = node;
        self.n_nodes += 1;
        Ok(idx)
    }

    fn lit_node(&mut self, ch: u8) -> Result<u16, &'static str> {
        self.add_node(AstNode { kind: K_LIT, a: 0, b: 0, c: 0, ch, flags: 0 })
    }

    fn empty_node(&mut self) -> Result<u16, &'static str> {
        self.add_node(AstNode { kind: K_EMPTY, a: 0, b: 0, c: 0, ch: 0, flags: 0 })
    }

    fn add_class_decl(&mut self, bits: [u64; 4], neg: bool) -> Result<u16, &'static str> {
        if self.n_classes >= MAX_CLASSES {
            return Err("正则表达式过长");
        }
        let idx = self.n_classes as u16;
        self.classes[self.n_classes] = ClassDef { bits, neg };
        self.n_classes += 1;
        self.add_node(AstNode { kind: K_CLASS, a: idx, b: 0, c: 0, ch: 0, flags: 0 })
    }

    fn add_escape_class(&mut self, c: u8) -> Result<u16, &'static str> {
        let (base, neg) = match c {
            b'd' | b'D' => (b'd', c == b'D'),
            b'w' | b'W' => (b'w', c == b'W'),
            b's' | b'S' => (b's', c == b'S'),
            _ => return Err("未知的字符类转义"),
        };
        let bits = base_class_bits(base);
        self.add_class_decl(bits, neg)
    }

    fn parse_uint(&mut self) -> Result<u32, &'static str> {
        let start = self.pos;
        let mut v: u32 = 0;
        while self.pos < self.pat.len() && self.pat[self.pos].is_ascii_digit() {
            v = v.saturating_mul(10).saturating_add((self.pat[self.pos] - b'0') as u32);
            self.pos += 1;
        }
        if self.pos == start {
            return Err("重复次数无效");
        }
        Ok(v)
    }

    fn parse_alt(&mut self, depth: u8) -> Result<u16, &'static str> {
        let mut left = self.parse_concat(depth)?;
        while self.pos < self.pat.len() && self.pat[self.pos] == b'|' {
            self.pos += 1;
            let right = self.parse_concat(depth)?;
            left = self.add_node(AstNode {
                kind: K_ALT, a: left, b: right, c: 0, ch: 0, flags: 0,
            })?;
        }
        Ok(left)
    }

    fn parse_concat(&mut self, depth: u8) -> Result<u16, &'static str> {
        let mut have = false;
        let mut left = 0u16;
        while self.pos < self.pat.len() {
            let c = self.pat[self.pos];
            if c == b'|' || c == b')' {
                break;
            }
            let item = self.parse_repeat(depth)?;
            if !have {
                left = item;
                have = true;
            } else {
                left = self.add_node(AstNode {
                    kind: K_CAT, a: left, b: item, c: 0, ch: 0, flags: 0,
                })?;
            }
        }
        if have {
            Ok(left)
        } else {
            self.empty_node()
        }
    }

    fn parse_repeat(&mut self, depth: u8) -> Result<u16, &'static str> {
        if self.pos < self.pat.len() {
            let c = self.pat[self.pos];
            if c == b'*' || c == b'+' || c == b'?' || c == b'{' {
                return Err("缺少可重复的表达式");
            }
        }
        let atom = self.parse_atom(depth)?;
        if self.pos >= self.pat.len() {
            return Ok(atom);
        }
        let c = self.pat[self.pos];
        let (min, max): (u16, u16) = match c {
            b'*' => {
                self.pos += 1;
                (0, INF)
            }
            b'+' => {
                self.pos += 1;
                (1, INF)
            }
            b'?' => {
                self.pos += 1;
                (0, 1)
            }
            b'{' => {
                self.pos += 1;
                let lo = self.parse_uint()?;
                let mut hi = lo;
                let mut open_hi = false;
                if self.pos < self.pat.len() && self.pat[self.pos] == b',' {
                    self.pos += 1;
                    if self.pos < self.pat.len() && self.pat[self.pos] == b'}' {
                        open_hi = true;
                    } else {
                        let h = self.parse_uint()?;
                        if h > QUANT_MAX as u32 {
                            return Err("重复次数过大（最多 64）");
                        }
                        hi = h;
                    }
                }
                if self.pos >= self.pat.len() || self.pat[self.pos] != b'}' {
                    return Err("重复次数缺少 }");
                }
                self.pos += 1;
                if lo > QUANT_MAX as u32 {
                    return Err("重复次数过大（最多 64）");
                }
                if !open_hi && lo > hi {
                    return Err("重复次数下限大于上限");
                }
                (lo as u16, if open_hi { INF } else { hi as u16 })
            }
            _ => return Ok(atom),
        };
        let mut lazy = false;
        if self.pos < self.pat.len() && self.pat[self.pos] == b'?' {
            lazy = true;
            self.pos += 1;
        }
        if self.pos < self.pat.len() {
            let c2 = self.pat[self.pos];
            if c2 == b'*' || c2 == b'+' || c2 == b'?' || c2 == b'{' {
                return Err("重复的限定符");
            }
        }
        self.add_node(AstNode {
            kind: K_REP, a: atom, b: min, c: max, ch: 0,
            flags: if lazy { 1 } else { 0 },
        })
    }

    fn parse_atom(&mut self, depth: u8) -> Result<u16, &'static str> {
        if self.pos >= self.pat.len() {
            return Err("缺少可重复的表达式");
        }
        let c = self.pat[self.pos];
        match c {
            b'(' => {
                if depth >= MAX_NEST {
                    return Err("括号嵌套过深");
                }
                self.pos += 1;
                let mut capture = true;
                if self.pos < self.pat.len() && self.pat[self.pos] == b'?' {
                    if self.pos + 1 < self.pat.len() && self.pat[self.pos + 1] == b':' {
                        self.pos += 2;
                        capture = false;
                    } else {
                        return Err("不支持的组语法");
                    }
                }
                let mut gid = 0u8;
                if capture {
                    if self.ngroups as usize >= MAX_GROUPS {
                        return Err("捕获组过多（最多 9 个）");
                    }
                    self.ngroups += 1;
                    gid = self.ngroups;
                }
                let child = self.parse_alt(depth + 1)?;
                if self.pos >= self.pat.len() || self.pat[self.pos] != b')' {
                    return Err("括号未闭合");
                }
                self.pos += 1;
                if capture {
                    self.add_node(AstNode {
                        kind: K_GROUP, a: child, b: gid as u16, c: 0, ch: 0, flags: 0,
                    })
                } else {
                    Ok(child)
                }
            }
            b'[' => self.parse_class(),
            b'.' => {
                self.pos += 1;
                self.add_node(AstNode { kind: K_ANY, a: 0, b: 0, c: 0, ch: 0, flags: 0 })
            }
            b'^' => {
                self.pos += 1;
                self.add_node(AstNode { kind: K_BOL, a: 0, b: 0, c: 0, ch: 0, flags: 0 })
            }
            b'$' => {
                self.pos += 1;
                self.add_node(AstNode { kind: K_EOL, a: 0, b: 0, c: 0, ch: 0, flags: 0 })
            }
            b'\\' => {
                if self.pos + 1 >= self.pat.len() {
                    return Err("反斜杠后缺少字符");
                }
                let e = self.pat[self.pos + 1];
                self.pos += 2;
                match e {
                    b'd' | b'D' | b'w' | b'W' | b's' | b'S' => self.add_escape_class(e),
                    b'n' => self.lit_node(b'\n'),
                    b't' => self.lit_node(b'\t'),
                    b'r' => self.lit_node(b'\r'),
                    b'1'..=b'9' => Err("不支持反向引用"),
                    _ => self.lit_node(e),
                }
            }
            b'{' => Err("请使用 \\{ 表示字面花括号"),
            b'*' | b'+' | b'?' => Err("缺少可重复的表达式"),
            _ => {
                if c < 0x80 {
                    self.pos += 1;
                    self.lit_node(c)
                } else {
                    /* 把一个多字节 UTF-8 字符编成连续的 Lit 序列，这样
                     * `中+` 之类的量词作用于整个字符而不是最后一个字节。 */
                    let n = char_len_at(self.pat, self.pos);
                    if n <= 1 || core::str::from_utf8(&self.pat[self.pos..self.pos + n]).is_err() {
                        return Err("无效的 UTF-8 字符");
                    }
                    let mut seq: u16 = 0;
                    let mut have = false;
                    let mut k = 0usize;
                    while k < n {
                        let l = self.lit_node(self.pat[self.pos + k])?;
                        if !have {
                            seq = l;
                            have = true;
                        } else {
                            seq = self.add_node(AstNode {
                                kind: K_CAT, a: seq, b: l, c: 0, ch: 0, flags: 0,
                            })?;
                        }
                        k += 1;
                    }
                    self.pos += n;
                    Ok(seq)
                }
            }
        }
    }

    fn class_item(&mut self) -> Result<ClassItem, &'static str> {
        if self.pos >= self.pat.len() {
            return Err("方括号未闭合");
        }
        let c = self.pat[self.pos];
        if c == b'\\' {
            if self.pos + 1 >= self.pat.len() {
                return Err("方括号未闭合");
            }
            let e = self.pat[self.pos + 1];
            self.pos += 2;
            match e {
                b'd' | b'D' => Ok(ClassItem::Set(base_class_bits(b'd'), e == b'D')),
                b'w' | b'W' => Ok(ClassItem::Set(base_class_bits(b'w'), e == b'W')),
                b's' | b'S' => Ok(ClassItem::Set(base_class_bits(b's'), e == b'S')),
                b'n' => Ok(ClassItem::Byte(b'\n')),
                b't' => Ok(ClassItem::Byte(b'\t')),
                b'r' => Ok(ClassItem::Byte(b'\r')),
                _ => Ok(ClassItem::Byte(e)),
            }
        } else if c >= 0x80 {
            let n = char_len_at(self.pat, self.pos);
            if n <= 1 || self.pos + n > self.pat.len()
                || core::str::from_utf8(&self.pat[self.pos..self.pos + n]).is_err()
            {
                return Err("无效的 UTF-8 字符");
            }
            let mut bits = [0u64; 4];
            let mut k = 0usize;
            while k < n {
                bit_set(&mut bits, self.pat[self.pos + k]);
                k += 1;
            }
            self.pos += n;
            Ok(ClassItem::Set(bits, false))
        } else {
            self.pos += 1;
            Ok(ClassItem::Byte(c))
        }
    }

    fn parse_class(&mut self) -> Result<u16, &'static str> {
        self.pos += 1; /* '[' */
        let mut neg = false;
        if self.pos < self.pat.len() && self.pat[self.pos] == b'^' {
            neg = true;
            self.pos += 1;
        }
        let mut bits = [0u64; 4];
        let mut first = true;
        loop {
            if self.pos >= self.pat.len() {
                return Err("方括号未闭合");
            }
            if self.pat[self.pos] == b']' && !first {
                self.pos += 1;
                break;
            }
            first = false;
            let item = self.class_item()?;
            if let ClassItem::Byte(lo) = item {
                if self.pos + 1 < self.pat.len()
                    && self.pat[self.pos] == b'-'
                    && self.pat[self.pos + 1] != b']'
                {
                    self.pos += 1;
                    match self.class_item()? {
                        ClassItem::Byte(hi) => {
                            if lo > hi {
                                return Err("字符类范围无效");
                            }
                            let mut b = lo;
                            loop {
                                bit_set(&mut bits, b);
                                if b == hi {
                                    break;
                                }
                                b += 1;
                            }
                        }
                        ClassItem::Set(_, _) => return Err("字符类范围无效"),
                    }
                    continue;
                }
            }
            match item {
                ClassItem::Byte(b) => bit_set(&mut bits, b),
                ClassItem::Set(s, sn) => {
                    if sn {
                        /* 取反字符类嵌在字符类里：按字节并入，保持确定性。 */
                        let mut b = 0u16;
                        while b < 256 {
                            if !bit_get(&s, b as u8) {
                                bit_set(&mut bits, b as u8);
                            }
                            b += 1;
                        }
                    } else {
                        let mut w = 0usize;
                        while w < 4 {
                            bits[w] |= s[w];
                            w += 1;
                        }
                    }
                }
            }
        }
        if self.icase {
            expand_ascii_case(&mut bits);
        }
        self.add_class_decl(bits, neg)
    }
}

#[derive(Clone, Copy)]
struct Inst {
    op: u8,
    a: u16,
    b: u16,
    ch: u8,
}

const I_MATCH: u8 = 0;
const I_LIT: u8 = 1;
const I_ANY: u8 = 2;
const I_CLASS: u8 = 3;
const I_BOL: u8 = 4;
const I_EOL: u8 = 5;
const I_JMP: u8 = 6;
const I_SPLIT: u8 = 7;
const I_SAVE: u8 = 8;

#[derive(Clone, Copy)]
pub struct RegexMatch {
    pub start: usize,
    pub end: usize,
    pub caps: [u16; CAP_SLOTS],
}

#[derive(Clone)]
pub struct Regex {
    code: [Inst; MAX_INST],
    len: usize,
    classes: [ClassDef; MAX_CLASSES],
    nclass: usize,
    ngroups: u8,
    icase: bool,
}

struct Emitter {
    code: [Inst; MAX_INST],
    len: usize,
}

impl Emitter {
    fn emit(&mut self, inst: Inst) -> Result<usize, &'static str> {
        if self.len >= MAX_INST {
            return Err("正则表达式过长");
        }
        let idx = self.len;
        self.code[self.len] = inst;
        self.len += 1;
        Ok(idx)
    }

    fn emit_node(&mut self, ast: &Parser<'_>, idx: u16, depth: u8) -> Result<(), &'static str> {
        if depth > MAX_REP_DEPTH {
            return Err("正则表达式过长");
        }
        let n = ast.nodes[idx as usize];
        match n.kind {
            K_EMPTY => {}
            K_LIT => {
                self.emit(Inst { op: I_LIT, a: 0, b: 0, ch: n.ch })?;
            }
            K_ANY => {
                self.emit(Inst { op: I_ANY, a: 0, b: 0, ch: 0 })?;
            }
            K_CLASS => {
                self.emit(Inst { op: I_CLASS, a: n.a, b: 0, ch: 0 })?;
            }
            K_BOL => {
                self.emit(Inst { op: I_BOL, a: 0, b: 0, ch: 0 })?;
            }
            K_EOL => {
                self.emit(Inst { op: I_EOL, a: 0, b: 0, ch: 0 })?;
            }
            K_CAT => {
                self.emit_node(ast, n.a, depth + 1)?;
                self.emit_node(ast, n.b, depth + 1)?;
            }
            K_ALT => {
                let split = self.emit(Inst { op: I_SPLIT, a: 0, b: 0, ch: 0 })?;
                self.code[split].a = (split + 1) as u16;
                self.emit_node(ast, n.a, depth + 1)?;
                let jmp = self.emit(Inst { op: I_JMP, a: 0, b: 0, ch: 0 })?;
                self.code[split].b = self.len as u16;
                self.emit_node(ast, n.b, depth + 1)?;
                self.code[jmp].a = self.len as u16;
            }
            K_GROUP => {
                let open = 2 * n.b;
                let close = open + 1;
                self.emit(Inst { op: I_SAVE, a: open as u16, b: 0, ch: 0 })?;
                self.emit_node(ast, n.a, depth + 1)?;
                self.emit(Inst { op: I_SAVE, a: close as u16, b: 0, ch: 0 })?;
            }
            K_REP => {
                let min = n.b;
                let max = n.c;
                let lazy = n.flags & 1 != 0;
                let mut k = 0u16;
                while k < min {
                    self.emit_node(ast, n.a, depth + 1)?;
                    k += 1;
                }
                if max == INF {
                    let loop_start = self.len;
                    let split = self.emit(Inst { op: I_SPLIT, a: 0, b: 0, ch: 0 })?;
                    let body = self.len as u16;
                    self.emit_node(ast, n.a, depth + 1)?;
                    self.emit(Inst { op: I_JMP, a: loop_start as u16, b: 0, ch: 0 })?;
                    let end = self.len as u16;
                    if lazy {
                        self.code[split].a = end;
                        self.code[split].b = body;
                    } else {
                        self.code[split].a = body;
                        self.code[split].b = end;
                    }
                } else {
                    let extra = max - min;
                    let mut splits = [0u16; QUANT_MAX as usize];
                    let mut ns = 0usize;
                    let mut e = 0u16;
                    while e < extra {
                        let sp = self.emit(Inst { op: I_SPLIT, a: 0, b: 0, ch: 0 })? as u16;
                        let body = self.len as u16;
                        self.emit_node(ast, n.a, depth + 1)?;
                        if ns < splits.len() {
                            splits[ns] = sp;
                            ns += 1;
                        }
                        if lazy {
                            self.code[sp as usize].a = 0; /* patched below */
                            self.code[sp as usize].b = body;
                        } else {
                            self.code[sp as usize].a = body;
                        }
                        e += 1;
                    }
                    let end = self.len as u16;
                    let mut i = 0usize;
                    while i < ns {
                        let sp = splits[i] as usize;
                        if lazy {
                            self.code[sp].a = end;
                        } else {
                            self.code[sp].b = end;
                        }
                        i += 1;
                    }
                }
            }
            _ => return Err("正则表达式无效"),
        }
        Ok(())
    }
}

pub fn compile_regex(pattern: &str, ignore_case: bool) -> Result<Regex, &'static str> {
    if pattern.is_empty() {
        return Err("正则表达式为空");
    }
    let mut p = Parser::new(pattern, ignore_case);
    let root = p.parse_alt(0)?;
    if p.pos != p.pat.len() {
        if p.pat[p.pos] == b')' {
            return Err("括号不匹配");
        }
        return Err("正则表达式无效");
    }
    let blank = Inst { op: I_MATCH, a: 0, b: 0, ch: 0 };
    let mut em = Emitter { code: [blank; MAX_INST], len: 0 };
    em.emit(Inst { op: I_SAVE, a: 0, b: 0, ch: 0 })?;
    em.emit_node(&p, root, 0)?;
    em.emit(Inst { op: I_SAVE, a: 1, b: 0, ch: 0 })?;
    em.emit(Inst { op: I_MATCH, a: 0, b: 0, ch: 0 })?;
    Ok(Regex {
        code: em.code,
        len: em.len,
        classes: p.classes,
        nclass: p.n_classes,
        ngroups: p.ngroups,
        icase: ignore_case,
    })
}

#[derive(Clone, Copy)]
struct Frame {
    pc: u16,
    pos: u16,
    caps: [u16; CAP_SLOTS],
}

enum StepResult {
    Matched([u16; CAP_SLOTS]),
    NoMatch,
    TooComplex,
}

fn lit_eq(a: u8, b: u8, icase: bool) -> bool {
    if !icase {
        return a == b;
    }
    if a.is_ascii_alphabetic() && b.is_ascii_alphabetic() {
        return a.to_ascii_lowercase() == b.to_ascii_lowercase();
    }
    a == b
}

impl Regex {
    fn run_at(&self, hay: &[u8], start: usize) -> StepResult {
        let mut caps = [SENT; CAP_SLOTS];
        let mut stack = [Frame { pc: 0, pos: 0, caps: [SENT; CAP_SLOTS] }; MAX_STACK];
        let mut sp = 0usize;
        let mut pc: usize = 0;
        let mut pos = start;
        let mut steps: u32 = 0;
        loop {
            steps += 1;
            if steps > MAX_STEPS {
                return StepResult::TooComplex;
            }
            if pc >= self.len {
                return StepResult::NoMatch;
            }
            let inst = self.code[pc];
            let mut failed = false;
            match inst.op {
                I_MATCH => return StepResult::Matched(caps),
                I_LIT => {
                    if pos < hay.len() && lit_eq(hay[pos], inst.ch, self.icase) {
                        pos += 1;
                        pc += 1;
                    } else {
                        failed = true;
                    }
                }
                I_ANY => {
                    if pos < hay.len() {
                        pos += char_len_at(hay, pos);
                        pc += 1;
                    } else {
                        failed = true;
                    }
                }
                I_CLASS => {
                    if pos < hay.len() && (inst.a as usize) < self.nclass
                        && class_matches(&self.classes[inst.a as usize], hay, pos)
                    {
                        let b = hay[pos];
                        pos += if b < 0x80 { 1 } else { char_len_at(hay, pos) };
                        pc += 1;
                    } else {
                        failed = true;
                    }
                }
                I_BOL => {
                    if pos == 0 {
                        pc += 1;
                    } else {
                        failed = true;
                    }
                }
                I_EOL => {
                    if pos == hay.len() {
                        pc += 1;
                    } else {
                        failed = true;
                    }
                }
                I_JMP => pc = inst.a as usize,
                I_SPLIT => {
                    if sp >= MAX_STACK {
                        return StepResult::TooComplex;
                    }
                    stack[sp] = Frame { pc: inst.b, pos: pos as u16, caps };
                    sp += 1;
                    pc = inst.a as usize;
                }
                I_SAVE => {
                    let slot = inst.a as usize;
                    if slot < CAP_SLOTS {
                        caps[slot] = pos as u16;
                    }
                    pc += 1;
                }
                _ => return StepResult::NoMatch,
            }
            if failed {
                if sp == 0 {
                    return StepResult::NoMatch;
                }
                sp -= 1;
                pc = stack[sp].pc as usize;
                pos = stack[sp].pos as usize;
                caps = stack[sp].caps;
            }
        }
    }

    pub fn find(&self, input: &str, from: usize) -> Result<Option<RegexMatch>, &'static str> {
        let hay = input.as_bytes();
        if from > hay.len() {
            return Ok(None);
        }
        let mut start = from;
        loop {
            match self.run_at(hay, start) {
                StepResult::Matched(caps) => {
                    let s = caps[0];
                    let e = caps[1];
                    if s == SENT || e == SENT || s as usize > e as usize || e as usize > hay.len() {
                        return Ok(None);
                    }
                    return Ok(Some(RegexMatch { start: s as usize, end: e as usize, caps }));
                }
                StepResult::TooComplex => return Err("正则匹配过于复杂"),
                StepResult::NoMatch => {}
            }
            if start >= hay.len() {
                return Ok(None);
            }
            let step = char_len_at(hay, start);
            if step == 0 {
                return Ok(None);
            }
            start += step;
        }
    }

    fn expand_replacement(
        &self,
        repl: &str,
        input: &str,
        m: &RegexMatch,
        w: &mut Out<'_>,
    ) -> Result<(), &'static str> {
        let rb = repl.as_bytes();
        let hb = input.as_bytes();
        let mut i = 0usize;
        while i < rb.len() {
            let c = rb[i];
            if c != b'$' {
                w.push(&rb[i..i + 1])?;
                i += 1;
                continue;
            }
            if i + 1 >= rb.len() {
                w.push(b"$")?;
                break;
            }
            let n = rb[i + 1];
            if n == b'$' {
                w.push(b"$")?;
                i += 2;
            } else if n == b'&' {
                w.push(&hb[m.start..m.end])?;
                i += 2;
            } else if n.is_ascii_digit() {
                let g = (n - b'0') as usize;
                if g == 0 || g <= self.ngroups as usize {
                    let open = g * 2;
                    let close = open + 1;
                    let s = m.caps[open];
                    let e = m.caps[close];
                    if s == SENT || e == SENT || s > e || (e as usize) > hb.len() {
                        /* 未参与匹配的可选组按空串处理。 */
                    } else {
                        w.push(&hb[s as usize..e as usize])?;
                    }
                }
                i += 2;
            } else {
                w.push(b"$")?;
                i += 1;
            }
        }
        Ok(())
    }

    fn replace_into(&self, input: &str, repl: &str, out: &mut [u8]) -> Result<usize, &'static str> {
        let hay = input.as_bytes();
        let mut w = Out::new(out);
        let mut pos = 0usize;
        let mut copied = 0usize;
        loop {
            let m = self.find(input, pos)?;
            match m {
                Some(m) => {
                    w.push(&hay[copied..m.start])?;
                    self.expand_replacement(repl, input, &m, &mut w)?;
                    if m.end > m.start {
                        copied = m.end;
                        pos = m.end;
                    } else {
                        pos = m.end;
                        if pos >= hay.len() {
                            break;
                        }
                        let step = char_len_at(hay, pos);
                        if step == 0 {
                            break;
                        }
                        w.push(&hay[pos..pos + step])?;
                        pos += step;
                        copied = pos;
                    }
                }
                None => {
                    w.push(&hay[copied..])?;
                    break;
                }
            }
        }
        if core::str::from_utf8(&w.buf[..w.len]).is_err() {
            return Err("替换结果不是有效的 UTF-8");
        }
        Ok(w.len)
    }
}

/// Apply an already compiled regex to a file name, keeping the extension
/// separately when `keep_ext` is true.
pub fn regex_apply_name(
    re: &Regex,
    orig: &str,
    replacement: &str,
    keep_ext: bool,
    out: &mut [u8],
) -> Result<usize, &'static str> {
    if replacement.as_bytes().iter().any(|&c| c == b'/' || c == 0) {
        return Err("替换文本含非法字符");
    }
    let rb = replacement.as_bytes();
    let mut ri = 0usize;
    while ri < rb.len() {
        if rb[ri] == b'$' && ri + 1 < rb.len() {
            let n = rb[ri + 1];
            if n == b'$' || n == b'&' {
                ri += 2;
                continue;
            }
            if n.is_ascii_digit() {
                let g = (n - b'0') as usize;
                if g != 0 && g > re.ngroups as usize {
                    return Err("替换引用了不存在的捕获组");
                }
                ri += 2;
                continue;
            }
        }
        ri += 1;
    }
    let (stem, ext) = split_ext(orig);
    let target = if keep_ext { stem } else { orig };
    let mut tmp = [0u8; NAME_MAX];
    let n = re.replace_into(target, replacement, &mut tmp)?;
    let mut w = Out::new(out);
    w.push(&tmp[..n])?;
    if keep_ext {
        w.push(ext.as_bytes())?;
    }
    let s = core::str::from_utf8(&w.buf[..w.len]).map_err(|_| "目标文件名不是有效的 UTF-8")?;
    validate_name(s)?;
    Ok(w.len)
}

pub fn regex_rename_name(
    orig: &str,
    pattern: &str,
    replacement: &str,
    ignore_case: bool,
    keep_ext: bool,
    out: &mut [u8],
) -> Result<usize, &'static str> {
    let re = compile_regex(pattern, ignore_case)?;
    regex_apply_name(&re, orig, replacement, keep_ext, out)
}
