//! `<ul>` / `<ol>` 的项目符号与编号（`<li>` 前面那一小段）。
//!
//! 这个浏览器没有 DOM，也没有列表布局：`<ul>` / `<ol>` 在正文里只是「块级
//! 换行」，`<li>` 于是和普通段落一模一样。结果是一页列表看起来就是一串行，
//! 哪一条从哪里开始、一共有几条都看不出来；有序列表（安装步骤、排行、规则
//! 条款）连 `1.` `2.` `3.` 都不画，和无序列表完全分不开；嵌套列表被压平成
//! 一段连续文字。
//!
//! 这里做两件事：一是算出「这一项前面该写什么」——无序列表 `- `，有序列表
//! `1. `，并且每一层各自计数（嵌套的 `<ol>` 从 1 重新数，回到外层接着数）；
//! 二是把记号按层缩进，第 N 层前面带 `2*(N-1)` 个空格。没有 DOM 树，所以用
//! 一个小栈镜像 `ul`/`ol` 的开启顺序：`</ol>` 关掉的是最近一层 `<ol>`，顺带
//! 关掉它上面误嵌套的层（真浏览器遇到标签交错也是按「关到同种元素为止」
//! 处理的）。
//!
//! 缩进必须写在记号里、而不是让排版去猜：正文缓冲里 `strip_html` 已经把空白
//! 压成单个空格，`<ul><ul>` 之间没有可数的空格，记号自带的前导空格是唯一
//! 能过 WAL 摊平与换行两道关的载体。`wrap()` 也因此不再吞掉行首空格（否则
//! 写进去的缩进到绘制时又没了）。
//!
//! `<ol type="a|A|i|I">` 决定记号的写法（`a.` `b.` … / `A.` / `i.` `ii.` `iii.`
//! / `I.`），和真浏览器一样：字母按 26 进制续排（`z.` 之后是 `aa.`），罗马
//! 数字按「能表示的最大规范形式」排，超出 1..=3999 退回十进制。以前 `type`
//! 根本不读，`<ol type="a">` 和 `<ol>` 长得一模一样，README 里的 `a. b. c.`
//! 步骤全变成 `1. 2. 3.`（内容没变，但编号指向的「第几条」是错的）。
//!
//! 两个已知边界，都是「没有 DOM，只有一遍流式扫描」的直接后果：
//! `<ol reversed>` 要在开标签时就说出最后一项的编号（缺 `start` 时等于项目
//! 总数），而总数只有扫完整个列表才知道，所以 `reversed` 仍按正序画；
//! `<ul type="circle|square">` 不画不同符号——字体里没有圆点和方块，能画的
//! 只有 ASCII，`-` 对三层以内的无序列表已经够区分。
//!
//! 纯字节逻辑，宿主机用例 `scripts/browser-list-selftest.rs` 编译的就是这份。

const KIND_UL: u8 = 1;
const KIND_OL: u8 = 2;

/// `<ol type>`：记号怎么写。缺省与 `type="1"` 都是十进制；`a`/`A` 是字母，
/// `i`/`I` 是罗马数字。非法值（`type="x"`、`type=""`、`type="3"`）一律回到
/// 十进制——真浏览器也是「不认识就用默认样式」，不是保留上一个列表的写法。
const STYLE_DEC: u8 = 0;
const STYLE_ALPHA: u8 = 1;
const STYLE_ALPHA_UP: u8 = 2;
const STYLE_ROMAN: u8 = 3;
const STYLE_ROMAN_UP: u8 = 4;

/// 列表可以嵌套的层数。浏览器的标签栈本身只有 16 层，8 层列表已经远超
/// 正常页面；再深的层不再进栈，也不编号（画出一个不存在的 `1.` 更糟）。
pub const STACK_MAX: usize = 8;

/// 每一层缩进的空格数。ASCII 字体一格 6 px，所以一层 12 px、七层 84 px：
/// 在浏览器正文的列宽里还能容下字，也比 `1.` 的 3 字节记号更看得出来。
pub const INDENT_STEP: usize = 2;

/// `<ol start="N">` / `<li value="N">` 的编号上限。记号最多写 5 位数
/// （`65535. `），再大就钳到这里：编号比正文还宽会把整项挤出右边界。
const NUM_MAX: u16 = 65535;

#[derive(Clone, Copy)]
struct Level {
    kind: u8,
    /// 记号写法（`STYLE_*`）。只对 `KIND_OL` 有意义；`<ul>` 恒为 `-`。
    style: u8,
    /// 这一层下一个项目该用的编号。`<ol>` 打开时是 `start`（缺省 1），
    /// 每画一个记号就 +1；`<li value="7">` 会把它改成 7。
    next: u16,
}

impl Level {
    const fn none() -> Level {
        Level { kind: 0, style: STYLE_DEC, next: 1 }
    }
}

#[derive(Clone, Copy)]
pub struct Lists {
    level: [Level; STACK_MAX],
    depth: usize,
}

impl Lists {
    pub const fn new() -> Lists {
        Lists { level: [Level::none(); STACK_MAX], depth: 0 }
    }

    /// 当前打开了几层列表：调用方用它决定要不要给 `<li>` 画记号。
    pub fn depth(&self) -> usize {
        self.depth
    }

    /// 每个标签到达时调用一次（不带属性的旧入口，等价于 `tag_attrs` 收到
    /// 空属性：`<ol>` 从 1 开始数）。
    pub fn tag(&mut self, name: &[u8], is_close: bool) {
        self.tag_attrs(name, is_close, &[]);
    }

    /// 同上，但带上标签自己的属性。目前只有 `<ol start="N">` 有用：文档里
    /// 被拆成两段的有序列表（`…见 5. 之后` 然后 `<ol start="5">`）应当接着
    /// 数下去，以前一律从 1 重来，两段拼起来就是 1、2、3、4、1、2。
    /// `start` 不是十进制数字时按规范当非法值丢掉，回到 1。
    pub fn tag_attrs(&mut self, name: &[u8], is_close: bool, attrs: &[u8]) {
        let kind = if name_is(name, b"ul") {
            KIND_UL
        } else if name_is(name, b"ol") {
            KIND_OL
        } else {
            return;
        };
        if is_close {
            let mut k = self.depth;
            while k > 0 {
                if self.level[k - 1].kind == kind {
                    /* 索引 k-1 的那层被关掉，它上面的层也不再有意义。 */
                    self.depth = k - 1;
                    return;
                }
                k -= 1;
            }
            return; /* 没有同种开标签：单个 `</ul>` 不改状态 */
        }
        if self.depth < STACK_MAX {
            let (start, style) = if kind == KIND_OL {
                (
                    attr_num(attrs, b"start").unwrap_or(1),
                    style_of(attrs),
                )
            } else {
                (1, STYLE_DEC)
            };
            self.level[self.depth] = Level { kind, style, next: start };
            self.depth += 1;
        }
    }

    /// `<li>` 开始时调用，先把 `value` 属性作用到当前层（`<li value="7">`
    /// 让这一项显示 7，后面的项接着 8、9）。不在列表里、或者属性缺失/非法时
    /// 什么也不做——不推进计数，真正的推进在 `marker()` 里。
    pub fn item(&mut self, attrs: &[u8]) {
        if self.depth == 0 {
            return;
        }
        let level = self.depth - 1;
        if self.level[level].kind != KIND_OL {
            return;
        }
        if let Some(v) = attr_num(attrs, b"value") {
            self.level[level].next = v;
        }
    }

    /// `<li>` 开始时写进 `out` 的记号（含 (N-1) 层缩进），返回写入的字节数；
    /// 不在任何列表里时返回 0（裸 `<li>` 不画记号）。有序列表在这里推进
    /// 自己的计数。缓冲装不下时返回 0 且一个字节都不写：半个记号或半个缩进
    /// 比没有记号更糟（`1.` 的前几个数字会读成正文）。
    ///
    /// 记号需要的最大长度：7 层缩进 14 字节 + 最长罗马记号 `mmmcmxcix. `
    /// 的 17 字节 = 31（十进制最多 `65535. ` 的 7 字节，字母最多 `zzzz. `
    /// 的 6 字节，这些都更短）。调用方传 32 字节的缓冲就够（`browser.rs` 里
    /// 是 `[u8; 32]`），这里先用等长的局部缓冲算好、最后整段拷出，容量不够
    /// 时连缩进都不写。
    pub fn marker(&mut self, out: &mut [u8]) -> usize {
        if self.depth == 0 {
            return 0;
        }
        let level = self.depth - 1;
        let indent = level * INDENT_STEP;
        let mut tmp = [0u8; 32];
        for b in tmp.iter_mut().take(indent) {
            *b = b' ';
        }
        let mlen = match self.level[level].kind {
            KIND_UL => {
                /* 字体里没有 U+2022 这样的项目符号，用 ASCII 的 `- `：
                 * 占一个字符宽，和 `1. ` 一样能把每一项推到文字左边。 */
                tmp[indent] = b'-';
                tmp[indent + 1] = b' ';
                2
            }
            KIND_OL => {
                let c = self.level[level].next;
                self.level[level].next = c.saturating_add(1);
                let style = self.level[level].style;
                let dst = &mut tmp[indent..];
                let mut w = match style {
                    STYLE_ALPHA => put_alpha(dst, c, false),
                    STYLE_ALPHA_UP => put_alpha(dst, c, true),
                    /* type=i 的第 4000 项：罗马数字表示不了，退回十进制，
                     * 而不是画一个 15 个字符宽的假符号。 */
                    STYLE_ROMAN => put_roman(dst, c, false).unwrap_or_else(|| put_decimal(dst, c)),
                    STYLE_ROMAN_UP => put_roman(dst, c, true).unwrap_or_else(|| put_decimal(dst, c)),
                    _ => put_decimal(dst, c),
                };
                dst[w] = b'.';
                dst[w + 1] = b' ';
                w += 2;
                w
            }
            _ => 0,
        };
        let total = indent + mlen;
        if out.len() < total {
            return 0;
        }
        out[..total].copy_from_slice(&tmp[..total]);
        total
    }
}

fn name_is(name: &[u8], want: &[u8]) -> bool {
    name.len() == want.len()
        && name
            .iter()
            .zip(want.iter())
            .all(|(a, b)| a.to_ascii_lowercase() == *b)
}

/// `<ol type="…">` 的写法选择。只认规范里定义的四个字母，其余（含 `type="1"`）
/// 都回十进制。
fn style_of(attrs: &[u8]) -> u8 {
    match attr_raw(attrs, b"type") {
        Some(b"a") => STYLE_ALPHA,
        Some(b"A") => STYLE_ALPHA_UP,
        Some(b"i") => STYLE_ROMAN,
        Some(b"I") => STYLE_ROMAN_UP,
        _ => STYLE_DEC,
    }
}

/// 十进制编号写进 `dst`，返回字节数。`<ol start="0">` 的第一项是 `0.`，不是
/// 光秃秃一个 `.`，所以至少写一位。
fn put_decimal(dst: &mut [u8], v: u16) -> usize {
    let mut d = [0u8; 5];
    let mut k = 0usize;
    let mut x = v;
    while k < d.len() {
        d[k] = b'0' + (x % 10) as u8;
        x /= 10;
        k += 1;
        if x == 0 {
            break;
        }
    }
    for i in 0..k {
        dst[i] = d[k - 1 - i];
    }
    k
}

/// 字母编号：1 → `a`、26 → `z`、27 → `aa`（真浏览器也是这样续排，不是掉成
/// `@`、`[` 或空白）。65535 只要 4 个字母，`dst` 至少 4 字节就行。
fn put_alpha(dst: &mut [u8], mut v: u16, upper: bool) -> usize {
    if v == 0 {
        /* `type=a start=0`：浏览器同样从 a 画起，不是画一个空记号。 */
        v = 1;
    }
    let base = if upper { b'A' } else { b'a' };
    let mut d = [0u8; 4];
    let mut k = 0usize;
    let mut n = v;
    while n > 0 && k < d.len() {
        d[k] = base + (((n - 1) % 26) as u8);
        n = (n - 1) / 26;
        k += 1;
    }
    for i in 0..k {
        dst[i] = d[k - 1 - i];
    }
    k
}

/// 罗马数字的降序拼装表。
const ROMAN_STEPS: [(u16, &[u8]); 13] = [
    (1000, b"m"),
    (900, b"cm"),
    (500, b"d"),
    (400, b"cd"),
    (100, b"c"),
    (90, b"xc"),
    (50, b"l"),
    (40, b"xl"),
    (10, b"x"),
    (9, b"ix"),
    (5, b"v"),
    (4, b"iv"),
    (1, b"i"),
];

/// 罗马编号：1 → `i`、4 → `iv`、3999 → `mmmcmxcix`（15 字节，最长）。0 与
/// 4000 以上返回 `None`，由调用方退回十进制。
fn put_roman(dst: &mut [u8], mut v: u16, upper: bool) -> Option<usize> {
    if v == 0 || v > 3999 {
        return None;
    }
    let mut k = 0usize;
    for (val, sym) in ROMAN_STEPS.iter() {
        while v >= *val {
            if k + sym.len() > dst.len() {
                return None;
            }
            for s in sym.iter() {
                dst[k] = if upper { s.to_ascii_uppercase() } else { *s };
                k += 1;
            }
            v -= *val;
        }
    }
    Some(k)
}

/// 一串字母按罗马数字读出来的值（宽松解析，`iiii` 也会读成 4）；不是罗马
/// 字母时返回 `None`。
fn roman_value(s: &[u8]) -> Option<u16> {
    let mut total: u32 = 0;
    let mut prev: u32 = 0;
    for c in s.iter().rev() {
        let v = match c.to_ascii_lowercase() {
            b'i' => 1,
            b'v' => 5,
            b'x' => 10,
            b'l' => 50,
            b'c' => 100,
            b'd' => 500,
            b'm' => 1000,
            _ => return None,
        };
        if v < prev {
            total -= v;
        } else {
            total += v;
            prev = v;
        }
    }
    if (1..=3999).contains(&total) {
        Some(total as u16)
    } else {
        None
    }
}

/// 是不是规范的罗马数字：读出来的值再写回罗马数字必须和原文一字不差。
/// 这条「往返比较」把 `iiii`、`viv`、`civil` 这类恰好只由罗马字母组成的
/// 普通单词挡在外面（否则行首一句 `civil. …` 的续行会被当成列表续行缩进）。
fn is_canonical_roman(s: &[u8]) -> bool {
    let Some(v) = roman_value(s) else { return false };
    let mut b = [0u8; 16];
    match put_roman(&mut b, v, false) {
        Some(n) => n == s.len() && s.iter().zip(b.iter()).all(|(a, c)| a.to_ascii_lowercase() == *c),
        None => false,
    }
}

/// 行首那串字母是不是字母/罗马记号，返回字母的字节数（`a. ` → 1、`iv. ` →
/// 2、`viii. ` → 4）。要求后面紧跟 `. `，否则只是正文里恰好以字母开头的
/// 一段话。一两字母的只认同一种大小写，`Mr.`、`No.`、`e.g.` 这类缩写因此
/// 不会被误判（`Mr` 大小写混排，直接出局）。
fn letter_marker(rest: &[u8]) -> Option<usize> {
    const MAX_LETTERS: usize = 15;
    let mut w = 0usize;
    while w < rest.len() && w <= MAX_LETTERS && rest[w].is_ascii_alphabetic() {
        w += 1;
    }
    if w == 0 || w > MAX_LETTERS {
        return None;
    }
    if rest.len() < w + 2 || rest[w] != b'.' || rest[w + 1] != b' ' {
        return None;
    }
    let run = &rest[..w];
    let lower = run.iter().all(|c| c.is_ascii_lowercase());
    let upper = run.iter().all(|c| c.is_ascii_uppercase());
    if w <= 2 && (lower || upper) {
        return Some(w);
    }
    if is_canonical_roman(run) {
        return Some(w);
    }
    None
}

/// 从标签的属性区（标签名之后、`>` 之前那一段）里取出一个属性的值，去掉
/// 两侧引号。只认完整属性名：前面必须是空白（或者属性区开头），所以
/// `data-start`、`lastart` 这种长名字不会被当成 `start`。
fn attr_raw<'a>(attrs: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let mut i = 0usize;
    while i + name.len() <= attrs.len() {
        let boundary = i == 0 || attrs[i - 1].is_ascii_whitespace();
        if boundary && name_is(&attrs[i..i + name.len()], name) {
            let mut p = i + name.len();
            while p < attrs.len() && attrs[p].is_ascii_whitespace() {
                p += 1;
            }
            if p >= attrs.len() || attrs[p] != b'=' {
                return None;
            }
            p += 1;
            while p < attrs.len() && attrs[p].is_ascii_whitespace() {
                p += 1;
            }
            let quote = if p < attrs.len() && (attrs[p] == b'"' || attrs[p] == b'\'') {
                let q = attrs[p];
                p += 1;
                Some(q)
            } else {
                None
            };
            let start = p;
            while p < attrs.len() {
                let c = attrs[p];
                let done = match quote {
                    Some(q) => c == q,
                    None => c.is_ascii_whitespace() || c == b'>' || c == b'/',
                };
                if done {
                    break;
                }
                p += 1;
            }
            let val = &attrs[start..p];
            if val.is_empty() {
                return None;
            }
            return Some(val);
        }
        i += 1;
    }
    None
}

/// 从属性区里取一个十进制数字属性。
///
/// 不是纯十进制数字（空、`5x`、`-3`、`1e3`）就返回 `None`，由调用方回落到
/// 缺省值——半信半疑地解析出个位数比按缺省值更糟（编号会跳错一整段）。
fn attr_num(attrs: &[u8], name: &[u8]) -> Option<u16> {
    let val = attr_raw(attrs, name)?;
    let mut v: u32 = 0;
    for c in val {
        if !c.is_ascii_digit() {
            return None;
        }
        v = (v * 10 + (*c - b'0') as u32).min(NUM_MAX as u32);
    }
    Some(v as u16)
}

/// 一行开头的「悬挂缩进前缀」有多少字节：前导空格加上 `- `、`12. `、`a. `、
/// `iv. ` 这几种记号。折行后的续行要跳过这么宽，文字才和第一行的文字对齐，
/// 而不是回到第 0 列（否则一段长项目文字看起来像列表外面另起的一段）。
///
/// 没有记号时只算前导空格，所以 `<pre>` 里作者写的缩进也会遗传给续行；
/// 顶格行返回 0。`-` 后面必须是空格、`12.` / `iv.` 后面也必须是空格，否则这
/// 行只是正文里恰好以 `-` 或字母开头的一段文字（比如命令行示例），不该当
/// 记号缩进。字母记号另外要求是「同大小写的一两个字母」或「规范罗马数字」，
/// 避免把 `Mr.`、`No.`、`civil.` 开头的正文行当成列表续行。
pub fn hang_len(line: &[u8]) -> usize {
    let mut k = 0usize;

    while k < line.len() && line[k] == b' ' {
        k += 1;
    }
    let after_spaces = k;
    if k + 1 < line.len() && line[k] == b'-' && line[k + 1] == b' ' {
        return k + 2;
    }
    let digits = k;
    while k < line.len() && line[k].is_ascii_digit() {
        k += 1;
    }
    if k > digits && k + 1 < line.len() && line[k] == b'.' && line[k + 1] == b' ' {
        return k + 2;
    }
    if let Some(w) = letter_marker(&line[k..]) {
        return k + w + 2;
    }
    after_spaces
}
