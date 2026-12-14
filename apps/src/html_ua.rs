//! HTML 标签自带的强调（浏览器缺省样式表里那几条）。
//!
//! 浏览器的样式只有两个来源：作者写的 CSS 规则，和元素自己的 `style=""`。
//! 缺省样式表一条都没有，于是 `<b>` `<strong>` `<i>` `<em>` `<u>` `<h1>` 到
//! `<h6>` 这些「语义上就是强调」的标签全被当普通正文画：一页带标题的文章看
//! 起来和 `<pre>` 一样整齐，`<b>` 与旁边的字没有任何区别，`<h2>` 分不出是
//! 小标题还是正文里另起的一行。作者不额外写 CSS 时（绝大多数手写页、README
//! 转出来的页、`<h1>` + `<p>` 的极简页），强调信息整段丢失。
//!
//! 这里只回答一个问题：这个标签给它的内容带上哪几个「强调位」。真正的绘制
//! 仍由 browser 的 CssStyle 负责——粗体是同一串字再画一遍往右挪一个像素，
//! 下划线是字形底下那条一像素的线；斜体没有实现（字体没有倾斜变体，硬拧会
//! 糊字），所以 `i` / `em` 在这里不置位，宁可当正文也不假装斜了。
//!
//! 纯逻辑，宿主机用例 `scripts/browser-ua-selftest.rs` 编译的就是这份。

/// 粗体：同一串字再画一遍，往右挪一个像素加粗笔画。
pub const BOLD: u8 = 1;
/// 下划线：字形底下画一条一像素的线。
pub const UNDERLINE: u8 = 2;

/// 一个标签的缺省强调位。未知标签、关闭标签（调用方只传名字）、
/// `bogus` 之类一律返回 0。
pub fn flags(name: &[u8]) -> u8 {
    /* `<h1>`..`<h6>`：六个名字只差最后一个字符。 */
    if name.len() == 2 && (name[0] | 0x20) == b'h' && (b'1'..=b'6').contains(&name[1]) {
        return BOLD;
    }
    const TABLE: [&[u8]; 6] = [b"b", b"strong", b"th", b"dt", b"u", b"ins"];
    for (i, t) in TABLE.iter().enumerate() {
        if !eq_ci(name, t) {
            continue;
        }
        /* 前四个是粗体，后两个是下划线。`ins` 在缺省样式里也带下划线，
         * 和 `<u>` 一样；`del`/`s` 要的是删除线，这里没有那种笔画，不置位。 */
        return if i < 4 { BOLD } else { UNDERLINE };
    }
    0
}

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len()
        && a.iter()
            .zip(b.iter())
            .all(|(x, y)| x.to_ascii_lowercase() == *y)
}