//! CSS 颜色名：`color: crimson`、`background-color: whitesmoke` 这一类。
//!
//! 以前浏览器只认 21 个名字（`red` `blue` `gold`…都是手写进 `named_color()`
//! 的一小串）。作者用其余任何一个 CSS 颜色名——`crimson`、`tomato`、
//! `whitesmoke`、`gainsboro`、`steelblue`——`parse_color()` 一律返回 `None`，
//! 那条声明被静默丢掉：标题不着色、卡片底色没有、警示行的红字变成正文色。
//! 页面上看不出「这里少了一条样式」，只能看到一个本该醒目的地方平平无奇。
//!
//! 表里现在是 CSS Color 4 的全部具名颜色（148 个，含 `gray`/`grey` 这种
//! 英美拼写双份和 `aqua`/`cyan`、`fuchsia`/`magenta` 同色异名），值取自
//! CSS Color 4 的定义，没有近似。取全表而不是"够用的一批"，是因为漏掉哪个
//! 名字都只会让声明被静默丢弃，作者看不出区别；`rebeccapurple` 这种只有
//! 一个名字、一个值、没有任何依赖的条目，少它纯粹是表没写完。
//!
//! 名字按规范大小写不敏感；查表前先做大小写折叠，所以表里全小写。
//!
//! `transparent` 不在这里：它不是颜色名，而是「不画」——`parse_color()` 用它
//! 把底色清成 0，和这里返回一个具体颜色是两件事。
//!
//! 纯字节逻辑，宿主机用例 `scripts/browser-css-color-selftest.rs` 编译的就是
//! 这份，逐条钉住 148 个值。

/// `(名字, 0xRRGGBB)`。名字必须全小写：查表前先做大小写折叠。
/// 按字母序排列，方便和规范表逐行对照；`scripts/browser-css-color-selftest.rs`
/// 会把每个名字和值都验一遍。
const NAMED: [(&[u8], u32); 148] = [
    (b"aliceblue", 0xF0F8FF),
    (b"antiquewhite", 0xFAEBD7),
    (b"aqua", 0x00FFFF),
    (b"aquamarine", 0x7FFFD4),
    (b"azure", 0xF0FFFF),
    (b"beige", 0xF5F5DC),
    (b"bisque", 0xFFE4C4),
    (b"black", 0x000000),
    (b"blanchedalmond", 0xFFEBCD),
    (b"blue", 0x0000FF),
    (b"blueviolet", 0x8A2BE2),
    (b"brown", 0xA52A2A),
    (b"burlywood", 0xDEB887),
    (b"cadetblue", 0x5F9EA0),
    (b"chartreuse", 0x7FFF00),
    (b"chocolate", 0xD2691E),
    (b"coral", 0xFF7F50),
    (b"cornflowerblue", 0x6495ED),
    (b"cornsilk", 0xFFF8DC),
    (b"crimson", 0xDC143C),
    (b"cyan", 0x00FFFF),
    (b"darkblue", 0x00008B),
    (b"darkcyan", 0x008B8B),
    (b"darkgoldenrod", 0xB8860B),
    (b"darkgray", 0xA9A9A9),
    (b"darkgreen", 0x006400),
    (b"darkgrey", 0xA9A9A9),
    (b"darkkhaki", 0xBDB76B),
    (b"darkmagenta", 0x8B008B),
    (b"darkolivegreen", 0x556B2F),
    (b"darkorange", 0xFF8C00),
    (b"darkorchid", 0x9932CC),
    (b"darkred", 0x8B0000),
    (b"darksalmon", 0xE9967A),
    (b"darkseagreen", 0x8FBC8F),
    (b"darkslateblue", 0x483D8B),
    (b"darkslategray", 0x2F4F4F),
    (b"darkslategrey", 0x2F4F4F),
    (b"darkturquoise", 0x00CED1),
    (b"darkviolet", 0x9400D3),
    (b"deeppink", 0xFF1493),
    (b"deepskyblue", 0x00BFFF),
    (b"dimgray", 0x696969),
    (b"dimgrey", 0x696969),
    (b"dodgerblue", 0x1E90FF),
    (b"firebrick", 0xB22222),
    (b"floralwhite", 0xFFFAF0),
    (b"forestgreen", 0x228B22),
    (b"fuchsia", 0xFF00FF),
    (b"gainsboro", 0xDCDCDC),
    (b"ghostwhite", 0xF8F8FF),
    (b"gold", 0xFFD700),
    (b"goldenrod", 0xDAA520),
    (b"gray", 0x808080),
    (b"green", 0x008000),
    (b"greenyellow", 0xADFF2F),
    (b"grey", 0x808080),
    (b"honeydew", 0xF0FFF0),
    (b"hotpink", 0xFF69B4),
    (b"indianred", 0xCD5C5C),
    (b"indigo", 0x4B0082),
    (b"ivory", 0xFFFFF0),
    (b"khaki", 0xF0E68C),
    (b"lavender", 0xE6E6FA),
    (b"lavenderblush", 0xFFF0F5),
    (b"lawngreen", 0x7CFC00),
    (b"lemonchiffon", 0xFFFACD),
    (b"lightblue", 0xADD8E6),
    (b"lightcoral", 0xF08080),
    (b"lightcyan", 0xE0FFFF),
    (b"lightgoldenrodyellow", 0xFAFAD2),
    (b"lightgray", 0xD3D3D3),
    (b"lightgreen", 0x90EE90),
    (b"lightgrey", 0xD3D3D3),
    (b"lightpink", 0xFFB6C1),
    (b"lightsalmon", 0xFFA07A),
    (b"lightseagreen", 0x20B2AA),
    (b"lightskyblue", 0x87CEFA),
    (b"lightslategray", 0x778899),
    (b"lightslategrey", 0x778899),
    (b"lightsteelblue", 0xB0C4DE),
    (b"lightyellow", 0xFFFFE0),
    (b"lime", 0x00FF00),
    (b"limegreen", 0x32CD32),
    (b"linen", 0xFAF0E6),
    (b"magenta", 0xFF00FF),
    (b"maroon", 0x800000),
    (b"mediumaquamarine", 0x66CDAA),
    (b"mediumblue", 0x0000CD),
    (b"mediumorchid", 0xBA55D3),
    (b"mediumpurple", 0x9370DB),
    (b"mediumseagreen", 0x3CB371),
    (b"mediumslateblue", 0x7B68EE),
    (b"mediumspringgreen", 0x00FA9A),
    (b"mediumturquoise", 0x48D1CC),
    (b"mediumvioletred", 0xC71585),
    (b"midnightblue", 0x191970),
    (b"mintcream", 0xF5FFFA),
    (b"mistyrose", 0xFFE4E1),
    (b"moccasin", 0xFFE4B5),
    (b"navajowhite", 0xFFDEAD),
    (b"navy", 0x000080),
    (b"oldlace", 0xFDF5E6),
    (b"olive", 0x808000),
    (b"olivedrab", 0x6B8E23),
    (b"orange", 0xFFA500),
    (b"orangered", 0xFF4500),
    (b"orchid", 0xDA70D6),
    (b"palegoldenrod", 0xEEE8AA),
    (b"palegreen", 0x98FB98),
    (b"paleturquoise", 0xAFEEEE),
    (b"palevioletred", 0xDB7093),
    (b"papayawhip", 0xFFEFD5),
    (b"peachpuff", 0xFFDAB9),
    (b"peru", 0xCD853F),
    (b"pink", 0xFFC0CB),
    (b"plum", 0xDDA0DD),
    (b"powderblue", 0xB0E0E6),
    (b"purple", 0x800080),
    (b"rebeccapurple", 0x663399),
    (b"red", 0xFF0000),
    (b"rosybrown", 0xBC8F8F),
    (b"royalblue", 0x4169E1),
    (b"saddlebrown", 0x8B4513),
    (b"salmon", 0xFA8072),
    (b"sandybrown", 0xF4A460),
    (b"seagreen", 0x2E8B57),
    (b"seashell", 0xFFF5EE),
    (b"sienna", 0xA0522D),
    (b"silver", 0xC0C0C0),
    (b"skyblue", 0x87CEEB),
    (b"slateblue", 0x6A5ACD),
    (b"slategray", 0x708090),
    (b"slategrey", 0x708090),
    (b"snow", 0xFFFAFA),
    (b"springgreen", 0x00FF7F),
    (b"steelblue", 0x4682B4),
    (b"tan", 0xD2B48C),
    (b"teal", 0x008080),
    (b"thistle", 0xD8BFD8),
    (b"tomato", 0xFF6347),
    (b"turquoise", 0x40E0D0),
    (b"violet", 0xEE82EE),
    (b"wheat", 0xF5DEB3),
    (b"white", 0xFFFFFF),
    (b"whitesmoke", 0xF5F5F5),
    (b"yellow", 0xFFFF00),
    (b"yellowgreen", 0x9ACD32),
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
