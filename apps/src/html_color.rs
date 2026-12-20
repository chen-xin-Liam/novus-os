//! CSS 颜色名：`color: crimson`、`background-color: whitesmoke` 这一类。
//!
//! 以前浏览器只认 21 个名字（`red` `blue` `gold`…都是手写进 `named_color()`
//! 的一小串）。作者用其余任何一个 CSS 颜色名——`crimson`、`tomato`、
//! `whitesmoke`、`gainsboro`、`steelblue`——`parse_color()` 一律返回 `None`，
//! 那条声明被静默丢掉：标题不着色、卡片底色没有、警示行的红字变成正文色。
//! 页面上看不出「这里少了一条样式」，只能看到一个本该醒目的地方平平无奇。
//!
//! 表里收的是实体页面真会写的名字：灰阶（分隔线、卡片底、说明文字）、
//! 蓝/红/绿家族（链接、警示、成功）、暖色（高亮、标签）。每个值都是 CSS
//! Color 3 里的定义值，没有近似。名字按规范大小写不敏感。
//!
//! `transparent` 不在这里：它不是颜色名，而是「不画」——`parse_color()` 用它
//! 把底色清成 0，和这里返回一个具体颜色是两件事。
//!
//! 纯字节逻辑，宿主机用例 `scripts/browser-color-selftest.rs` 编译的就是这份。

/// `(名字, 0xRRGGBB)`。名字必须全小写：查表前先做大小写折叠。
const NAMED: [(&[u8], u32); 65] = [
    /* 十六个 HTML4 基础色，加上它们的老写法（aqua/cyan、fuchsia/magenta
     * 是同一个颜色两个名字）。 */
    (b"black", 0x000000),
    (b"white", 0xFFFFFF),
    (b"red", 0xFF0000),
    (b"lime", 0x00FF00),
    (b"green", 0x008000),
    (b"blue", 0x0000FF),
    (b"yellow", 0xFFFF00),
    (b"cyan", 0x00FFFF),
    (b"aqua", 0x00FFFF),
    (b"magenta", 0xFF00FF),
    (b"fuchsia", 0xFF00FF),
    (b"silver", 0xC0C0C0),
    (b"gray", 0x808080),
    (b"grey", 0x808080),
    (b"maroon", 0x800000),
    (b"olive", 0x808000),
    (b"navy", 0x000080),
    (b"teal", 0x008080),
    (b"purple", 0x800080),
    (b"orange", 0xFFA500),
    /* 灰阶：说明文字、分隔线、卡片底、禁用态。`<hr color=gray>` 之外，
     * 这是页面里出现频率最高的一族。 */
    (b"whitesmoke", 0xF5F5F5),
    (b"gainsboro", 0xDCDCDC),
    (b"lightgray", 0xD3D3D3),
    (b"lightgrey", 0xD3D3D3),
    (b"darkgray", 0xA9A9A9),
    (b"darkgrey", 0xA9A9A9),
    (b"dimgray", 0x696969),
    (b"dimgrey", 0x696969),
    (b"slategray", 0x708090),
    (b"slategrey", 0x708090),
    /* 蓝：链接、强调、标题。`royalblue`/`dodgerblue` 是自建站最爱。 */
    (b"steelblue", 0x4682B4),
    (b"royalblue", 0x4169E1),
    (b"dodgerblue", 0x1E90FF),
    (b"cornflowerblue", 0x6495ED),
    (b"skyblue", 0x87CEEB),
    (b"lightblue", 0xADD8E6),
    (b"deepskyblue", 0x00BFFF),
    (b"midnightblue", 0x191970),
    /* 红/橙：警示、错误、价格。 */
    (b"crimson", 0xDC143C),
    (b"firebrick", 0xB22222),
    (b"indianred", 0xCD5C5C),
    (b"salmon", 0xFA8072),
    (b"tomato", 0xFF6347),
    (b"coral", 0xFF7F50),
    (b"brown", 0xA52A2A),
    (b"darkred", 0x8B0000),
    /* 绿：成功、通过、勾选。 */
    (b"seagreen", 0x2E8B57),
    (b"forestgreen", 0x228B22),
    (b"limegreen", 0x32CD32),
    (b"olivedrab", 0x6B8E23),
    /* 黄/棕：高亮、标签、引用。 */
    (b"gold", 0xFFD700),
    (b"khaki", 0xF0E68C),
    (b"wheat", 0xF5DEB3),
    (b"sienna", 0xA0522D),
    /* 粉/紫：标签、徽章。 */
    (b"hotpink", 0xFF69B4),
    (b"pink", 0xFFC0CB),
    (b"plum", 0xDDA0DD),
    (b"orchid", 0xDA70D6),
    (b"violet", 0xEE82EE),
    /* 米白/冷白：整页底色（`ivory` `azure` `linen`）比纯白柔和，
     * 老站点和 Markdown 主题大量使用。 */
    (b"ivory", 0xFFFFF0),
    (b"linen", 0xFAF0E6),
    (b"beige", 0xF5F5DC),
    (b"lavender", 0xE6E6FA),
    (b"azure", 0xF0FFFF),
    (b"aliceblue", 0xF0F8FF),
];

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len()
        && a.iter()
            .zip(b.iter())
            .all(|(x, y)| x.to_ascii_lowercase() == *y)
}

/// 颜色名 → `0xRRGGBB`。不认识的返回 `None`（由调用方保留「没有颜色」）。
pub fn rgb(name: &[u8]) -> Option<u32> {
    for &(n, v) in NAMED.iter() {
        if eq_ci(name, n) {
            return Some(v);
        }
    }
    None
}

/// 表里有多少个名字。用例用它确认表没有被误删短。
pub fn count() -> usize {
    NAMED.len()
}
