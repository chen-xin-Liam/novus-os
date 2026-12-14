//! `<ul>` / `<ol>` 的项目符号与编号（`<li>` 前面那一小段）。
//!
//! 这个浏览器没有 DOM，也没有列表布局：`<ul>` / `<ol>` 在正文里只是「块级
//! 换行」，`<li>` 于是和普通段落一模一样。结果是一页列表看起来就是一串行，
//! 哪一条从哪里开始、一共有几条都看不出来；有序列表（安装步骤、排行、规则
//! 条款）连 `1.` `2.` `3.` 都不画，和无序列表完全分不开；嵌套列表被压平成
//! 一段连续文字。
//!
//! 这里只做一件事：算出「这一项前面该写什么」——无序列表 `- `，有序列表
//! `1. `，并且每一层各自计数（嵌套的 `<ol>` 从 1 重新数，回到外层接着数）。
//! 没有 DOM 树，所以用一个小栈镜像 `ul`/`ol` 的开启顺序：`</ol>` 关掉的是
//! 最近一层 `<ol>`，顺带关掉它上面误嵌套的层（真浏览器遇到标签交错也是按
//! 「关到同种元素为止」处理的）。
//!
//! 纯字节逻辑，宿主机用例 `scripts/browser-list-selftest.rs` 编译的就是这份。

const KIND_UL: u8 = 1;
const KIND_OL: u8 = 2;

/// 列表可以嵌套的层数。浏览器的标签栈本身只有 16 层，8 层列表已经远超
/// 正常页面；再深的层不再进栈，也不编号（画出一个不存在的 `1.` 更糟）。
pub const STACK_MAX: usize = 8;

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

    /// `<li>` 开始时写进 `out` 的记号，返回写入的字节数；不在任何列表里时
    /// 返回 0（裸 `<li>` 不画记号）。有序列表在这里推进自己的计数。
    pub fn marker(&mut self, out: &mut [u8]) -> usize {
        if self.depth == 0 {
            return 0;
        }
        let top = self.depth - 1;
        match self.level[top].kind {
            KIND_UL => {
                /* 字体里没有 U+2022 这样的项目符号，用 ASCII 的 `- `：
                 * 占一个字符宽，和 `1. ` 一样能把每一项推到文字左边。 */
                if out.len() < 2 {
                    return 0;
                }
                out[0] = b'-';
                out[1] = b' ';
                2
            }
            KIND_OL => {
                let c = self.level[top].count.saturating_add(1);
                self.level[top].count = c;
                let mut d = [0u8; 5];
                let mut k = 0usize;
                let mut v = c;
                if v == 0 {
                    d[0] = b'0';
                    k = 1;
                }
                while v > 0 && k < d.len() {
                    d[k] = b'0' + (v % 10) as u8;
                    v /= 10;
                    k += 1;
                }
                if out.len() < k + 2 {
                    return 0;
                }
                for i in 0..k {
                    out[i] = d[k - 1 - i];
                }
                out[k] = b'.';
                out[k + 1] = b' ';
                k + 2
            }
            _ => 0,
        }
    }
}

fn name_is(name: &[u8], want: &[u8]) -> bool {
    name.len() == want.len()
        && name
            .iter()
            .zip(want.iter())
            .all(|(a, b)| a.to_ascii_lowercase() == *b)
}
