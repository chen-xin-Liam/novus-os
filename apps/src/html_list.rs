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
//! 纯字节逻辑，宿主机用例 `scripts/browser-list-selftest.rs` 编译的就是这份。

const KIND_UL: u8 = 1;
const KIND_OL: u8 = 2;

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
    /// 这一层下一个项目该用的编号。`<ol>` 打开时是 `start`（缺省 1），
    /// 每画一个记号就 +1；`<li value="7">` 会把它改成 7。
    next: u16,
}

impl Level {
    const fn none() -> Level {
        Level { kind: 0, next: 1 }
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
            let start = if kind == KIND_OL {
                attr_num(attrs, b"start").unwrap_or(1)
            } else {
                1
            };
            self.level[self.depth] = Level { kind, next: start };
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
    /// 记号需要的最大长度：7 层缩进 14 字节 + `12. ` 的 4 字节 = 18。调用方
    /// 传 24 字节的缓冲就够（`browser.rs` 里是 `[u8; 24]`），这里先用等长的
    /// 局部缓冲算好、最后整段拷出，容量不够时连缩进都不写。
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
                let mut d = [0u8; 5];
                let mut k = 0usize;
                let mut v = c;
                /* 至少写一位：`<ol start="0">` 的第一项是 `0.`，不是光秃秃
                 * 一个 `.`（真的按 `<ol>` 的语义画出来）。 */
                while k < d.len() {
                    d[k] = b'0' + (v % 10) as u8;
                    v /= 10;
                    k += 1;
                    if v == 0 {
                        break;
                    }
                }
                for i in 0..k {
                    tmp[indent + i] = d[k - 1 - i];
                }
                tmp[indent + k] = b'.';
                tmp[indent + k + 1] = b' ';
                k + 2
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

/// 从标签的属性区（标签名之后、`>` 之前那一段）里取出一个十进制数字属性。
///
/// 只认完整属性名：前面必须是空白（或者属性区开头），所以 `data-start`、
/// `lastart` 这种长名字不会被当成 `start`；值带不带引号都行。不是纯十进制
/// 数字（空、`5x`、`-3`、`1e3`）就返回 `None`，由调用方回落到缺省值——半信
/// 半疑地解析出个位数比按缺省值更糟（编号会跳错一整段）。
fn attr_num(attrs: &[u8], name: &[u8]) -> Option<u16> {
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
            let mut v: u32 = 0;
            for c in val {
                if !c.is_ascii_digit() {
                    return None;
                }
                v = (v * 10 + (*c - b'0') as u32).min(NUM_MAX as u32);
            }
            return Some(v as u16);
        }
        i += 1;
    }
    None
}

/// 一行开头的「悬挂缩进前缀」有多少字节：前导空格加上 `- ` 或 `12. `。
/// 折行后的续行要跳过这么宽，文字才和第一行的文字对齐，而不是回到第 0 列
/// （否则一段长项目文字看起来像列表外面另起的一段）。
///
/// 没有记号时只算前导空格，所以 `<pre>` 里作者写的缩进也会遗传给续行；
/// 顶格行返回 0。`-` 后面必须是空格、`12.` 后面也必须是空格，否则这行只是
/// 正文里恰好以 `-` 开头的一段文字（比如命令行示例），不该当记号缩进。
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
    after_spaces
}
