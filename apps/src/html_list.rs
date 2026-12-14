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

#[derive(Clone, Copy)]
struct Level {
    kind: u8,
    count: u16,
}

impl Level {
    const fn none() -> Level {
        Level { kind: 0, count: 0 }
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

    /// 每个标签到达时调用一次。只有 `ul` / `ol` 改变状态：开标签进栈，
    /// 关标签退到最近的同种层（连同它上面误嵌套的层一起关掉）。
    pub fn tag(&mut self, name: &[u8], is_close: bool) {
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
            self.level[self.depth] = Level { kind, count: 0 };
            self.depth += 1;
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
                let c = self.level[level].count.saturating_add(1);
                self.level[level].count = c;
                let mut d = [0u8; 5];
                let mut k = 0usize;
                let mut v = c;
                while v > 0 && k < d.len() {
                    d[k] = b'0' + (v % 10) as u8;
                    v /= 10;
                    k += 1;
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
