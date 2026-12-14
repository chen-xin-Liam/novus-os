//! HTML 标签自带的强调（浏览器缺省样式表里那几条）。
//!
//! 浏览器的样式只有两个来源：作者写的 CSS 规则，和元素自己的 `style=""`。
//! 缺省样式表一条都没有，于是 `<b>` `<strong>` `<u>` `<del>` `<h1>` 到
//! `<h6>` 这些「语义上就是强调」的标签全被当普通正文画：一页带标题的文章看
//! 起来和 `<pre>` 一样整齐，`<b>` 与旁边的字没有任何区别，`<h2>` 分不出是
//! 小标题还是正文里另起的一行。作者不额外写 CSS 时（绝大多数手写页、README
//! 转出来的页、`<h1>` + `<p>` 的极简页），强调信息整段丢失。
//!
//! 这里只回答一个问题：这个标签给它的内容带上哪几个「强调位」。真正的绘制
//! 仍由 browser 的 CssStyle 负责——粗体是同一串字再画一遍往右挪一个像素，
//! 下划线与删除线是字形下面/腰部那一条一像素的线，斜体走 `nd_text_slant`
//! （`graphics/nd_core.c`）：每一行字素按它离基线的距离往右错开，字宽与
//! 折行宽度都不变，所以 `i` / `em` 只改画出来的样子，不改排版。
//!
//! 纯逻辑，宿主机用例 `scripts/browser-ua-selftest.rs` 编译的就是这份。

/// 粗体：同一串字再画一遍，往右挪一个像素加粗笔画。
pub const BOLD: u8 = 1;
/// 下划线：字形底下画一条一像素的线。
pub const UNDERLINE: u8 = 2;
/// 删除线：字形腰部横穿一条一像素的线（`<del>` / `<s>` / `<strike>`）。
/// 位置比下划线高，所以两者能同时出现（`<del><u>…`）。
pub const STRIKE: u8 = 4;
/// 斜体：`<i>` / `<em>` / `<cite>` / `<var>` / `<dfn>`。
pub const ITALIC: u8 = 8;

/// 一个标签的缺省强调位。未知标签、关闭标签（调用方只传名字）、
/// `bogus` 之类一律返回 0。
pub fn flags(name: &[u8]) -> u8 {
    /* `<h1>`..`<h6>`：六个名字只差最后一个字符。 */
    if name.len() == 2 && (name[0] | 0x20) == b'h' && (b'1'..=b'6').contains(&name[1]) {
        return BOLD;
    }
    const TABLE: [(&[u8], u8); 14] = [
        (b"b", BOLD),
        (b"strong", BOLD),
        (b"th", BOLD),
        (b"dt", BOLD),
        /* `ins` 在缺省样式里和 `<u>` 一样带下划线。 */
        (b"u", UNDERLINE),
        (b"ins", UNDERLINE),
        /* 删除线：`<del>` 是语义上的「删掉的内容」，`<s>` 是「不再正确」，
         * `<strike>` 是历史写法。以前这三者一律不置位，被划掉的价格、
         * 变更记录里的旧句子于是和正文一模一样。 */
        (b"del", STRIKE),
        (b"s", STRIKE),
        (b"strike", STRIKE),
        /* 斜体：缺省样式表里 `<cite>`（作品名）、`<var>`（变量）、
         * `<dfn>`（术语定义）与 `<i>` / `<em>` 同款。 */
        (b"i", ITALIC),
        (b"em", ITALIC),
        (b"cite", ITALIC),
        (b"var", ITALIC),
        (b"dfn", ITALIC),
    ];
    for (t, bits) in TABLE {
        if eq_ci(name, t) {
            return bits;
        }
    }
    0
}

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len()
        && a.iter()
            .zip(b.iter())
            .all(|(x, y)| x.to_ascii_lowercase() == *y)
}