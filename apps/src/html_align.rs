//! 水平对齐：`text-align`、HTML4 的 `align=` 和 `<center>`。
//!
//! 这个浏览器没有块盒模型：页面被压成「正文 + 每个字节一个样式号」，一行
//! 文字画在哪里完全由 `draw` 决定。所以对齐度挂在样式上（`CssStyle.align`，
//! 由 `effective_style` 随开元素栈继承），`wrap` 把它抄到每一行，`draw` 用
//! 这里的像素换算把行右移。
//!
//! 以前 `text-align: center`、`<center>`、`<p align="center">` 一律被忽略：
//! 居中的标题、整页居中的站点全是左对齐，留白全堆在右边——作者用它们做的
//! 版式一眼就能看出错位。`justify` 不做：这个浏览器的空格只有一种宽度，
//! 撑满一行要改折行器，先按左对齐处理，不假装支持。
//!
//! 纯逻辑，宿主机用例 `scripts/browser-align-selftest.rs` 编译的就是这份。

/// 样式里没有写对齐（继承外层，最后落到左对齐）。
pub const UNSET: u8 = 0;
pub const LEFT: u8 = 1;
pub const CENTER: u8 = 2;
pub const RIGHT: u8 = 3;

fn is_ws(c: u8) -> bool {
    c == b' ' || c == b'\t' || c == b'\r' || c == b'\n' || c == 0x0c
}

fn trim(v: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut b = v.len();

    while a < b && is_ws(v[a]) {
        a += 1;
    }
    while b > a && is_ws(v[b - 1]) {
        b -= 1;
    }
    &v[a..b]
}

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut i = 0usize;
    while i < a.len() {
        let x = if a[i] >= b'A' && a[i] <= b'Z' { a[i] + 32 } else { a[i] };
        let y = if b[i] >= b'A' && b[i] <= b'Z' { b[i] + 32 } else { b[i] };
        if x != y {
            return false;
        }
        i += 1;
    }
    true
}

/// `text-align` / `align=` 的值 → 对齐度。
///
/// `left`/`start` 和 `right`/`end` 是 CSS 的书写方向别名，实体页面里两个
/// 都常见。不认识的词（含 `justify`）返回 `UNSET`：保持外层判定，而不是把
/// 一个拼错的值当成左对齐写死——那样内层的 `center` 会被外层一个错词盖掉。
pub fn of_value(v: &[u8]) -> u8 {
    let v = trim(v);

    if eq_ci(v, b"center") || eq_ci(v, b"middle") {
        CENTER
    } else if eq_ci(v, b"right") || eq_ci(v, b"end") {
        RIGHT
    } else if eq_ci(v, b"left") || eq_ci(v, b"start") {
        LEFT
    } else {
        UNSET
    }
}

/// 后一条声明盖住前一条：只有新值不是 `UNSET` 才生效（`text-align: left`
/// 要能把外层的 `center` 改回来）。
pub fn over(base: u8, new: u8) -> u8 {
    if new == UNSET {
        base
    } else {
        new
    }
}

/// 一行文字的左缘相对正文左缘的偏移（px）。
///
/// `ind` 是缩进（列表悬挂、引用块、`<pre>` 的行首空格），`line_w` 是这一行
/// 文字的宽度，`avail` 是正文的可用宽度。居中和右对齐都在「缩进之后」的
/// 空档里做；行比空档还宽时退回缩进位置，不能把文字推到左边界外面去。
pub fn offset(align: u8, ind: i16, line_w: i16, avail: i16) -> i16 {
    let ind = if ind < 0 { 0 } else { ind };
    let w = if line_w < 0 { 0 } else { line_w };
    let avail = if avail < ind { ind } else { avail };

    match align {
        CENTER => {
            let room = avail - ind - w;
            if room <= 0 {
                ind
            } else {
                ind + room / 2
            }
        }
        RIGHT => {
            let x = avail - w;
            if x < ind {
                ind
            } else {
                x
            }
        }
        _ => ind,
    }
}