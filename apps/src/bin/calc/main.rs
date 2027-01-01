//! Novus OS - 计算器。
//!
//! 定点数十进制运算：内部用 i64 存「缩放 1e9 的值」，乘除在 i128 里
//! 过一道防溢出。没有 alloc，输入行是一个固定字符缓冲。
//!
//! 鼠标点按钮、键盘直敲（数字、`+ - * /`、回车等号、退格、Esc 关窗）
//! 都走同一条入口。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const MOD_CTRL: u8 = 0x02;

/* 客户区（不含标题栏与边框）。 */
const CW: i16 = 396;
const CH: i16 = 472;

/* 显示区。 */
const DISP_H: i16 = 110;

/* 按钮网格：4 列 5 行。 */
const GRID_X: i16 = 10;
const GRID_Y: i16 = DISP_H + 10;
const BTN_W: i16 = 71;
const BTN_H: i16 = 52;
const GAP: i16 = 6;

const SCALE: i64 = 1_000_000_000;

const OP_CLEAR: u8 = 0;
const OP_BACK: u8 = 1;
const OP_PCT: u8 = 2;
const OP_DIV: u8 = 3;
const OP_MUL: u8 = 4;
const OP_SUB: u8 = 5;
const OP_ADD: u8 = 6;
const OP_NEG: u8 = 7;
const OP_DOT: u8 = 8;
const OP_EQ: u8 = 9;
const OP_DIGIT: u8 = 10;
const OP_SQRT: u8 = 11;
const OP_SQR: u8 = 12;
const OP_SIN: u8 = 13;
const OP_COS: u8 = 14;
const OP_TAN: u8 = 15;
const OP_LN: u8 = 16;

struct Key {
    label: &'static str,
    col: i16,
    row: i16,
    kind: u8,
    digit: u8,
    accent: bool,
}

const KEYS: [Key; 26] = [
    Key { label: "AC",  col: 1, row: 0, kind: OP_CLEAR, digit: 0, accent: false },
    Key { label: "<-",  col: 2, row: 0, kind: OP_BACK,  digit: 0, accent: false },
    Key { label: "%",   col: 3, row: 0, kind: OP_PCT,   digit: 0, accent: false },
    Key { label: "/",   col: 4, row: 0, kind: OP_DIV,   digit: 0, accent: true },
    Key { label: "7",   col: 1, row: 1, kind: OP_DIGIT, digit: 7, accent: false },
    Key { label: "8",   col: 2, row: 1, kind: OP_DIGIT, digit: 8, accent: false },
    Key { label: "9",   col: 3, row: 1, kind: OP_DIGIT, digit: 9, accent: false },
    Key { label: "*",   col: 4, row: 1, kind: OP_MUL,   digit: 0, accent: true },
    Key { label: "4",   col: 1, row: 2, kind: OP_DIGIT, digit: 4, accent: false },
    Key { label: "5",   col: 2, row: 2, kind: OP_DIGIT, digit: 5, accent: false },
    Key { label: "6",   col: 3, row: 2, kind: OP_DIGIT, digit: 6, accent: false },
    Key { label: "-",   col: 4, row: 2, kind: OP_SUB,   digit: 0, accent: true },
    Key { label: "1",   col: 1, row: 3, kind: OP_DIGIT, digit: 1, accent: false },
    Key { label: "2",   col: 2, row: 3, kind: OP_DIGIT, digit: 2, accent: false },
    Key { label: "3",   col: 3, row: 3, kind: OP_DIGIT, digit: 3, accent: false },
    Key { label: "+",   col: 4, row: 3, kind: OP_ADD,   digit: 0, accent: true },
    Key { label: "+/-", col: 1, row: 4, kind: OP_NEG,   digit: 0, accent: false },
    Key { label: "0",   col: 2, row: 4, kind: OP_DIGIT, digit: 0, accent: false },
    Key { label: ".",   col: 3, row: 4, kind: OP_DOT,   digit: 0, accent: false },
    Key { label: "=",   col: 4, row: 4, kind: OP_EQ,    digit: 0, accent: true },
    /* 科学函数列（第 0 列）。 */
    Key { label: "√",   col: 0, row: 0, kind: OP_SQRT,  digit: 0, accent: false },
    Key { label: "x²",  col: 0, row: 1, kind: OP_SQR,   digit: 0, accent: false },
    Key { label: "sin", col: 0, row: 2, kind: OP_SIN,   digit: 0, accent: false },
    Key { label: "cos", col: 0, row: 3, kind: OP_COS,   digit: 0, accent: false },
    Key { label: "tan", col: 0, row: 4, kind: OP_TAN,   digit: 0, accent: false },
    Key { label: "ln",  col: 0, row: 5, kind: OP_LN,    digit: 0, accent: false },
];

struct State {
    /* 正在输入的行（ASCII），ent_n == 0 表示没有输入。 */
    ent: [u8; 24],
    ent_n: usize,
    /* 累加器与待执行操作符（b'+', b'-', b'*', b'/'），0 表示无。 */
    acc: i64,
    op: u8,
    /* 按 = 或操作符之后进入「新数字」状态：再敲数字先清输入行。 */
    fresh: bool,
    err: bool,
    /* 最近三条已完成的运算（新在上），给顶部历史面板。 */
    hist: [[u8; 36]; 3],
    hist_len: [usize; 3],
}

impl State {
    fn new() -> State {
        State {
            ent: [0; 24], ent_n: 0, acc: 0, op: 0, fresh: true, err: false,
            hist: [[0; 36]; 3], hist_len: [0; 3],
        }
    }

    /* 新运算记录压到历史顶部，最多保留三条。 */
    fn push_hist(&mut self, line: &str) {
        for i in (0..2).rev() {
            self.hist[i + 1] = self.hist[i];
            self.hist_len[i + 1] = self.hist_len[i];
        }
        let mut n = 0usize;
        for &c in line.as_bytes() {
            if n + 1 < 36 {
                self.hist[0][n] = c;
                n += 1;
            }
        }
        self.hist_len[0] = n;
    }

    fn entry_str(&self) -> &str {
        core::str::from_utf8(&self.ent[..self.ent_n]).unwrap_or("0")
    }

    /* 输入行 -> 缩放值。空串当 0。 */
    fn entry_value(&self) -> i64 {
        let mut int_part: i128 = 0;
        let mut frac: i128 = 0;
        let mut frac_n: u32 = 0;
        let mut neg = false;
        let mut in_frac = false;
        let mut seen_digit = false;
        for &c in &self.ent[..self.ent_n] {
            match c {
                b'-' if !seen_digit => neg = !neg,
                b'.' if !in_frac => in_frac = true,
                b'0'..=b'9' => {
                    seen_digit = true;
                    let d = (c - b'0') as i128;
                    if in_frac {
                        if frac_n < 9 {
                            frac = frac * 10 + d;
                            frac_n += 1;
                        }
                    } else {
                        int_part = (int_part * 10 + d).min(1 << 40);
                    }
                }
                _ => {}
            }
        }
        let mut scale: i128 = SCALE as i128;
        for _ in 0..frac_n {
            scale /= 10;
        }
        let v = int_part * (SCALE as i128) + frac * scale;
        let signed = if neg { -v } else { v };
        signed as i64
    }

    fn push_digit(&mut self, d: u8) {
        if self.fresh {
            self.ent_n = 0;
            self.fresh = false;
        }
        if self.ent_n == 1 && self.ent[0] == b'0' {
            self.ent_n = 0;
        }
        if self.ent_n < self.ent.len() {
            self.ent[self.ent_n] = b'0' + d;
            self.ent_n += 1;
        }
    }

    fn push_dot(&mut self) {
        if self.fresh {
            self.ent_n = 0;
            self.fresh = false;
        }
        let mut i = 0;
        while i < self.ent_n {
            if self.ent[i] == b'.' {
                return;
            }
            i += 1;
        }
        if self.ent_n == 0 && self.ent_n < self.ent.len() {
            self.ent[self.ent_n] = b'0';
            self.ent_n += 1;
        }
        if self.ent_n < self.ent.len() {
            self.ent[self.ent_n] = b'.';
            self.ent_n += 1;
        }
    }

    fn back(&mut self) {
        if self.fresh {
            return;
        }
        if self.ent_n > 0 {
            self.ent_n -= 1;
        }
    }

    fn negate(&mut self) {
        if self.fresh {
            self.acc = -self.acc;
            return;
        }
        if self.ent_n > 0 && self.ent[0] == b'-' {
            for i in 1..self.ent_n {
                self.ent[i - 1] = self.ent[i];
            }
            self.ent_n -= 1;
        } else if self.ent_n > 0 && self.ent_n < self.ent.len() {
            for i in (0..self.ent_n).rev() {
                self.ent[i + 1] = self.ent[i];
            }
            self.ent[0] = b'-';
            self.ent_n += 1;
        }
    }

    /* acc = acc <op> entry。 */
    fn apply_op(&mut self, op: u8) {
        let rhs = self.entry_value();
        let a = self.acc as i128;
        let b = rhs as i128;
        let r: i128 = match op {
            b'+' => a + b,
            b'-' => a - b,
            b'*' => a * b / (SCALE as i128),
            b'/' => {
                if b == 0 {
                    self.err = true;
                    self.ent_n = 0;
                    self.op = 0;
                    self.fresh = true;
                    return;
                }
                a * (SCALE as i128) / b
            }
            _ => rhs as i128,
        };
        self.acc = r as i64;
        if self.acc as i128 != r {
            self.err = true;
        }
    }

    fn set_op(&mut self, op: u8) {
        if self.err {
            return;
        }
        if self.op != 0 && !self.fresh {
            self.apply_op(self.op);
        } else if self.op == 0 && !self.fresh {
            self.acc = self.entry_value();
        }
        self.op = op;
        self.fresh = true;
        self.ent_n = 0;
    }

    fn equals(&mut self) {
        if self.err {
            return;
        }
        if self.op != 0 {
            /* 先拼「a op b =」再应用，结果由 apply_op 写进 acc。 */
            let mut nb = [0u8; 40];
            let mut line = [0u8; 36];
            let mut ln = 0usize;
            let a = fmt(self.acc, &mut nb);
            for &c in a.as_bytes() {
                if ln + 1 < 36 { line[ln] = c; ln += 1; }
            }
            if ln + 1 < 36 { line[ln] = b' '; ln += 1; }
            if ln + 1 < 36 { line[ln] = self.op; ln += 1; }
            if ln + 1 < 36 { line[ln] = b' '; ln += 1; }
            let e = self.entry_str();
            for &c in e.as_bytes() {
                if ln + 1 < 36 { line[ln] = c; ln += 1; }
            }
            if ln + 1 < 36 { line[ln] = b'='; ln += 1; }
            self.apply_op(self.op);
            if !self.err {
                let r = fmt(self.acc, &mut nb);
                for &c in r.as_bytes() {
                    if ln + 1 < 36 { line[ln] = c; ln += 1; }
                }
                let mut cs = [0u8; 37];
                for i in 0..ln { cs[i] = line[i]; }
                cs[ln] = 0;
                let text = core::str::from_utf8(&cs[..ln]).unwrap_or("");
                self.push_hist(text);
            }
            self.op = 0;
            self.fresh = true;
            self.ent_n = 0;
        }
    }

    /* 一元科学函数：取当前值（正在输入取输入行，否则取累加器）。 */
    fn apply_unary(&mut self, op: u8) {
        if self.err {
            return;
        }
        let v = if !self.fresh && self.ent_n > 0 {
            self.entry_value()
        } else {
            self.acc
        };
        let bad = |st: &mut State| {
            st.err = true;
            st.op = 0;
            st.fresh = true;
            st.ent_n = 0;
        };
        let r: i64 = match op {
            OP_SQRT => {
                if v < 0 {
                    bad(self);
                    return;
                }
                isqrt128(((v as i128) * (SCALE as i128)) as u128) as i64
            }
            OP_SQR => {
                let r = (v as i128) * (v as i128) / (SCALE as i128);
                if r > i64::MAX as i128 {
                    bad(self);
                    return;
                }
                r as i64
            }
            OP_SIN => sin_cos_deg(v).0,
            OP_COS => sin_cos_deg(v).1,
            OP_TAN => {
                let (sn, cs) = sin_cos_deg(v);
                if cs == 0 {
                    bad(self);
                    return;
                }
                ((sn as i128) * (SCALE as i128) / (cs as i128)) as i64
            }
            OP_LN => {
                if v <= 0 {
                    bad(self);
                    return;
                }
                ln_scaled(v)
            }
            _ => v,
        };
        self.acc = r;
        self.op = 0;
        self.fresh = true;
        self.ent_n = 0;
        let tag = match op {
            OP_SQRT => "\u{221a}",
            OP_SQR => "x\u{b2}",
            OP_SIN => "sin",
            OP_COS => "cos",
            OP_TAN => "tan",
            _ => "ln",
        };
        let mut vb = [0u8; 40];
        let vs = fmt(v, &mut vb);
        let mut rb = [0u8; 40];
        let rs = fmt(self.acc, &mut rb);
        let mut line = [0u8; 36];
        let mut ln = 0usize;
        for &c in tag.as_bytes() {
            if ln + 1 < 36 { line[ln] = c; ln += 1; }
        }
        if ln + 1 < 36 { line[ln] = b'('; ln += 1; }
        for &c in vs.as_bytes() {
            if ln + 1 < 36 { line[ln] = c; ln += 1; }
        }
        if ln + 1 < 36 { line[ln] = b')'; ln += 1; }
        if ln + 1 < 36 { line[ln] = b'='; ln += 1; }
        for &c in rs.as_bytes() {
            if ln + 1 < 36 { line[ln] = c; ln += 1; }
        }
        let mut cs = [0u8; 37];
        for i in 0..ln { cs[i] = line[i]; }
        cs[ln] = 0;
        let text = core::str::from_utf8(&cs[..ln]).unwrap_or("");
        self.push_hist(text);
    }

    fn percent(&mut self) {
        if self.err {
            return;
        }
        if self.fresh {
            self.acc /= 100;
        } else {
            let v = (self.entry_value() as i128) / 100;
            self.ent_n = 0;
            self.fresh = true;
            self.acc = v as i64;
        }
    }
}

/* 缩放值 -> 显示字符串（去掉小数末尾零）。 */
fn fmt(v: i64, buf: &mut [u8]) -> &str {
    let neg = v < 0;
    let m: u128 = if neg { (-(v as i128)) as u128 } else { v as u128 };
    let mut n = 0;
    if neg && n < buf.len() {
        buf[n] = b'-';
        n += 1;
    }
    let int_part = (m / (SCALE as u128)) as u64;
    let mut id = [0u8; 20];
    let mut idn = 0;
    let mut x = int_part;
    loop {
        id[idn] = b'0' + (x % 10) as u8;
        idn += 1;
        x /= 10;
        if x == 0 {
            break;
        }
    }
    let mut i = idn;
    while i > 0 && n < buf.len() {
        i -= 1;
        buf[n] = id[i];
        n += 1;
    }
    let mut fd = [0u8; 9];
    let mut f = (m % (SCALE as u128)) as u32;
    let mut k = 9;
    while k > 0 {
        k -= 1;
        fd[k] = b'0' + (f % 10) as u8;
        f /= 10;
    }
    let mut end = 9;
    while end > 0 && fd[end - 1] == b'0' {
        end -= 1;
    }
    if end > 0 {
        if n < buf.len() {
            buf[n] = b'.';
            n += 1;
        }
        let mut j = 0;
        while j < end && n < buf.len() {
            buf[n] = fd[j];
            n += 1;
            j += 1;
        }
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("0")
}

/* ---- 科学函数：i128 定点运算（SCALE=1e9），无浮点、无 libm ---- */

fn isqrt128(v: u128) -> u128 {
    if v == 0 {
        return 0;
    }
    let mut x = v;
    let mut y = (x + 1) / 2;
    while y < x {
        x = y;
        y = (x + v / x) / 2;
    }
    x
}

/* 角度（缩放 1e9）-> (sin, cos)。先归约到 [0°,90°)，再对弧度做
 * Taylor 展开（sin 至 x^15、cos 至 x^14），象限映射还原符号。 */
fn sin_cos_deg(deg: i64) -> (i64, i64) {
    let mut d = deg % (360 * SCALE);
    if d < 0 {
        d += 360 * SCALE;
    }
    let quad = (d / (90 * SCALE)) as i64;
    let rem = (d - (quad * 90 * SCALE) as i64) as i128;
    let rad = rem * 3141592653i128 / 180000000000i128;
    let x2 = rad * rad / (SCALE as i128);

    let mut term = rad;
    let mut sum = rad;
    let mut sign = -1i128;
    let mut i: i128 = 2;
    while i <= 14 {
        term = term * x2 / (i * (i + 1) * (SCALE as i128));
        if term == 0 {
            break;
        }
        sum += sign * term;
        sign = -sign;
        i += 2;
    }
    let mut cterm: i128 = SCALE as i128;
    let mut csum: i128 = SCALE as i128;
    let mut csign = -1i128;
    let mut ci: i128 = 1;
    while ci <= 14 {
        cterm = cterm * x2 / (ci * (ci + 1) * (SCALE as i128));
        if cterm == 0 {
            break;
        }
        csum += csign * cterm;
        csign = -csign;
        ci += 2;
    }
    let (mut sin_v, mut cos_v) = (sum as i64, csum as i64);
    match quad {
        1 => {
            let t = sin_v;
            sin_v = cos_v;
            cos_v = -t;
        }
        2 => {
            sin_v = -sin_v;
            cos_v = -cos_v;
        }
        _ => {
            let t = sin_v;
            sin_v = -cos_v;
            cos_v = t;
        }
        _ => {}
    }
    (sin_v as i64, cos_v as i64)
}

/* ln(x)：x = m·2^k（m∈[1,2)），ln m 用 atanh 级数
 * 2(t + t^3/3 + t^5/5 + …)，t=(m-1)/(m+1)。 */
fn ln_scaled(x: i64) -> i64 {
    const LN2: i128 = 693147180;
    let mut xx = x as i128;
    let mut k: i128 = 0;
    while xx >= 2 * (SCALE as i128) {
        xx /= 2;
        k += 1;
    }
    while xx < SCALE as i128 {
        xx *= 2;
        k -= 1;
    }
    let t = ((xx - SCALE as i128) * (SCALE as i128)) / (xx + SCALE as i128);
    let t2 = t * t / (SCALE as i128);
    let mut term = t;
    let mut sum: i128 = 0;
    let mut n: i128 = 1;
    while n <= 25 {
        sum += term / n;
        term = term * t2 / (SCALE as i128);
        if term == 0 {
            break;
        }
        n += 2;
    }
    (k * LN2 + 2 * sum) as i64
}

fn key_rect(col: i16, row: i16) -> (i16, i16, i16, i16) {
    (GRID_X + col * (BTN_W + GAP), GRID_Y + row * (BTN_H + GAP), BTN_W, BTN_H)
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("计算器", "Calculator"),
             ui::l("科学型 · Shift+H 清历史", "Scientific"));

    ui::card(win, 10, 8, ui::cw() - 20, DISP_H);
    /* 历史面板：最近三条（新在上），Shift+H 清空。 */
    let mut hy: i16 = 20;
    for i in 0..3usize {
        if st.hist_len[i] > 0 {
            let h = core::str::from_utf8(&st.hist[i][..st.hist_len[i]]).unwrap_or("");
            win.text(22, hy, ui::dim(), ui::fit(h, ui::cw() - 90));
        }
        hy += 16;
    }
    /* 累加器与待执行操作符行。 */
    if st.op != 0 {
        let mut nb = [0u8; 40];
        let a = fmt(st.acc, &mut nb);
        win.text(22, 70, ui::dim(), ui::fit(a, ui::cw() - 70));
        let ob = [st.op];
        let os = core::str::from_utf8(&ob).unwrap_or("?");
        win.text(ui::cw() - 40, 70, ui::dim(), os);
    }
    /* 大字：错误 / 结果 / 输入行。 */
    let mut db = [0u8; 40];
    let shown = if st.err {
        ui::l("不能除以零", "Cannot divide by zero")
    } else if st.fresh {
        fmt(st.acc, &mut db)
    } else {
        st.entry_str()
    };
    win.text_big(22, 92, if st.err { ui::danger() } else { ui::text() },
                 ui::fit(shown, ui::cw() - 50));

    for k in KEYS.iter() {
        let (x, y, w, h) = key_rect(k.col, k.row);
        if k.accent {
            ui::button(win, x, y, w, h, k.label, accent);
        } else {
            ui::ghost(win, x, y, w, h, k.label);
        }
    }
    win.invalidate();
}

fn on_key(st: &mut State, k: u32, mods: u8) -> bool {
    if (mods & MOD_CTRL) != 0 {
        return false;
    }
    match k {
        c @ 0x30..=0x39 => {
            st.push_digit((c - 0x30) as u8);
            true
        }
        0x2E => {
            st.push_dot();
            true
        }
        0x2B => {
            st.set_op(b'+');
            true
        }
        0x2D => {
            st.set_op(b'-');
            true
        }
        0x2A => {
            st.set_op(b'*');
            true
        }
        0x2F => {
            st.set_op(b'/');
            true
        }
        0x3D | wm::KEY_ENTER => {
            st.equals();
            true
        }
        0x25 => {
            st.percent();
            true
        }
        0x63 | 0x43 => {
            *st = State::new();
            true
        }
        0x71 => {
            st.apply_unary(OP_SQRT);
            true
        }
        0x78 => {
            st.apply_unary(OP_SQR);
            true
        }
        0x73 => {
            st.apply_unary(OP_SIN);
            true
        }
        0x6F => {
            st.apply_unary(OP_COS);
            true
        }
        0x74 => {
            st.apply_unary(OP_TAN);
            true
        }
        0x6C => {
            st.apply_unary(OP_LN);
            true
        }
        0x48 => {
            st.hist = [[0; 36]; 3];
            st.hist_len = [0; 3];
            true
        }
        wm::KEY_BACK => {
            st.back();
            true
        }
        _ => false,
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] calc up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("计算器", "Calculator"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut st = State::new();
    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    let mut hit = None;
                    for k in KEYS.iter() {
                        let (x, y, w, h) = key_rect(k.col, k.row);
                        if ui::inside((x, y, w, h), mx, my) {
                            hit = Some(k);
                            break;
                        }
                    }
                    if let Some(k) = hit {
                        match k.kind {
                            OP_DIGIT => st.push_digit(k.digit),
                            OP_DOT => st.push_dot(),
                            OP_BACK => st.back(),
                            OP_CLEAR => st = State::new(),
                            OP_NEG => st.negate(),
                            OP_PCT => st.percent(),
                            OP_SQRT => st.apply_unary(OP_SQRT),
                            OP_SQR => st.apply_unary(OP_SQR),
                            OP_SIN => st.apply_unary(OP_SIN),
                            OP_COS => st.apply_unary(OP_COS),
                            OP_TAN => st.apply_unary(OP_TAN),
                            OP_LN => st.apply_unary(OP_LN),
                            OP_EQ => st.equals(),
                            OP_ADD => st.set_op(b'+'),
                            OP_SUB => st.set_op(b'-'),
                            OP_MUL => st.set_op(b'*'),
                            OP_DIV => st.set_op(b'/'),
                            _ => {}
                        }
                        redraw = true;
                    }
                }
                wm::Ev::Key(k, mods) => {
                    if k == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    }
                    if on_key(&mut st, k, mods) {
                        redraw = true;
                    }
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
