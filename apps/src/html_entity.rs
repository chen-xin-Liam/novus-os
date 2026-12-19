//! HTML 字符引用的解码表（浏览器正文用）。
//!
//! 以前这里只认 `&amp; &lt; &gt; &quot; &apos; &nbsp; &mdash; &ndash; &hellip;`
//! 九个名字，其余一律原样留在正文里：页脚写 `&copy; 2026` 就显示成
//! "&copy; 2026"，条款页的 `&sect;` `&middot;` `&times;` 也全是字面量。
//! 数字引用（`&#169;` `&#xA9;`）当时是认的，所以同一个符号在不同站点上
//! 一半正常一半乱，看起来像站点自己的问题。
//!
//! 现在把名字表收在一处，浏览器只调用 `decode()`；表里没有的名字返回
//! `None`，由调用方保留 `&` 原样输出（未知引用本来就是这样处理的）。
//! 纯字节逻辑，宿主机用例 scripts/browser-html-selftest.rs 直接编译这份代码。

/// 这些名字在正文里就是空白。
///
/// `&nbsp;` 不在这里：它解成 U+00A0，而不是可折叠的空格。两者的区别在排版
/// 阶段才看得出来——`&nbsp;` 不做换行点、不与相邻空白合并，正文里的
/// `10&nbsp;km` 是一整个词，用 `&nbsp;&nbsp;&nbsp;&nbsp;` 缩进就是四个字符宽。
/// 以前它和 `ensp/emsp/thinsp` 一起被折成一个空格，于是"25&nbsp;°C"在行尾
/// 断成"25"和"°C"，手写的缩进全被吃掉。
const SPACES: [&[u8]; 3] = [b"ensp", b"emsp", b"thinsp"];

/// `(名字, 字符)`：真实页面里出现频率高、且不依赖字体的符号。
const NAMED: [(&[u8], char); 60] = [
    (b"amp", '&'),
    (b"lt", '<'),
    (b"gt", '>'),
    (b"quot", '"'),
    (b"apos", '\''),
    (b"copy", '\u{00A9}'),
    (b"reg", '\u{00AE}'),
    (b"trade", '\u{2122}'),
    (b"times", '\u{00D7}'),
    (b"divide", '\u{00F7}'),
    (b"middot", '\u{00B7}'),
    (b"deg", '\u{00B0}'),
    (b"plusmn", '\u{00B1}'),
    (b"sup1", '\u{00B9}'),
    (b"sup2", '\u{00B2}'),
    (b"sup3", '\u{00B3}'),
    (b"frac12", '\u{00BD}'),
    (b"frac14", '\u{00BC}'),
    (b"frac34", '\u{00BE}'),
    (b"laquo", '\u{00AB}'),
    (b"raquo", '\u{00BB}'),
    (b"bull", '\u{2022}'),
    (b"hellip", '\u{2026}'),
    (b"mdash", '\u{2014}'),
    (b"ndash", '\u{2013}'),
    (b"lsquo", '\u{2018}'),
    (b"rsquo", '\u{2019}'),
    (b"ldquo", '\u{201C}'),
    (b"rdquo", '\u{201D}'),
    (b"sbquo", '\u{201A}'),
    (b"bdquo", '\u{201E}'),
    (b"dagger", '\u{2020}'),
    (b"Dagger", '\u{2021}'),
    (b"sect", '\u{00A7}'),
    (b"para", '\u{00B6}'),
    (b"permil", '\u{2030}'),
    (b"euro", '\u{20AC}'),
    (b"pound", '\u{00A3}'),
    (b"yen", '\u{00A5}'),
    (b"cent", '\u{00A2}'),
    (b"larr", '\u{2190}'),
    (b"rarr", '\u{2192}'),
    (b"uarr", '\u{2191}'),
    (b"darr", '\u{2193}'),
    (b"harr", '\u{2194}'),
    (b"minus", '\u{2212}'),
    (b"le", '\u{2264}'),
    (b"ge", '\u{2265}'),
    (b"ne", '\u{2260}'),
    (b"asymp", '\u{2248}'),
    (b"infin", '\u{221E}'),
    (b"sum", '\u{2211}'),
    (b"radic", '\u{221A}'),
    (b"alpha", '\u{03B1}'),
    (b"beta", '\u{03B2}'),
    (b"gamma", '\u{03B3}'),
    (b"delta", '\u{03B4}'),
    (b"pi", '\u{03C0}'),
    (b"sigma", '\u{03C3}'),
    (b"omega", '\u{03C9}'),
];

/// Latin-1 的字母与符号引用（U+00A1..U+00FF）。
///
/// 上面的 `NAMED` 只收「页脚、条款、价格」那批符号，欧洲语言自己的字母一个都
/// 没有：德语 `M&uuml;nchen`、法语 `Fran&ccedil;ais`、西班牙语 `Espa&ntilde;a`、
/// 瑞典语 `&Aring;land` 于是整串按字面画出来——同一个词中间夹着 `&uuml;`，
/// 读者看到的是页面的源码而不是页面。这些名字是 HTML 规范里固定的一批（每个
/// Latin-1 码位至多一个名字），没有取舍空间，缺一个就是缺一个。
///
/// `&shy;`（U+00AD，软连字符）**不在**表里：它本身不可见，字体给它的是占位
/// 宽度，解出来会画成一个空框；保留字面量至少还是可读的文字。
const LATIN1: [(&[u8], char); 74] = [
    (b"iexcl", '\u{00A1}'),
    (b"curren", '\u{00A4}'),
    (b"brvbar", '\u{00A6}'),
    (b"uml", '\u{00A8}'),
    (b"ordf", '\u{00AA}'),
    (b"not", '\u{00AC}'),
    (b"macr", '\u{00AF}'),
    (b"acute", '\u{00B4}'),
    (b"micro", '\u{00B5}'),
    (b"cedil", '\u{00B8}'),
    (b"ordm", '\u{00BA}'),
    (b"iquest", '\u{00BF}'),
    (b"Agrave", '\u{00C0}'),
    (b"Aacute", '\u{00C1}'),
    (b"Acirc", '\u{00C2}'),
    (b"Atilde", '\u{00C3}'),
    (b"Auml", '\u{00C4}'),
    (b"Aring", '\u{00C5}'),
    (b"AElig", '\u{00C6}'),
    (b"Ccedil", '\u{00C7}'),
    (b"Egrave", '\u{00C8}'),
    (b"Eacute", '\u{00C9}'),
    (b"Ecirc", '\u{00CA}'),
    (b"Euml", '\u{00CB}'),
    (b"Igrave", '\u{00CC}'),
    (b"Iacute", '\u{00CD}'),
    (b"Icirc", '\u{00CE}'),
    (b"Iuml", '\u{00CF}'),
    (b"ETH", '\u{00D0}'),
    (b"Ntilde", '\u{00D1}'),
    (b"Ograve", '\u{00D2}'),
    (b"Oacute", '\u{00D3}'),
    (b"Ocirc", '\u{00D4}'),
    (b"Otilde", '\u{00D5}'),
    (b"Ouml", '\u{00D6}'),
    (b"Oslash", '\u{00D8}'),
    (b"Ugrave", '\u{00D9}'),
    (b"Uacute", '\u{00DA}'),
    (b"Ucirc", '\u{00DB}'),
    (b"Uuml", '\u{00DC}'),
    (b"Yacute", '\u{00DD}'),
    (b"THORN", '\u{00DE}'),
    (b"szlig", '\u{00DF}'),
    (b"agrave", '\u{00E0}'),
    (b"aacute", '\u{00E1}'),
    (b"acirc", '\u{00E2}'),
    (b"atilde", '\u{00E3}'),
    (b"auml", '\u{00E4}'),
    (b"aring", '\u{00E5}'),
    (b"aelig", '\u{00E6}'),
    (b"ccedil", '\u{00E7}'),
    (b"egrave", '\u{00E8}'),
    (b"eacute", '\u{00E9}'),
    (b"ecirc", '\u{00EA}'),
    (b"euml", '\u{00EB}'),
    (b"igrave", '\u{00EC}'),
    (b"iacute", '\u{00ED}'),
    (b"icirc", '\u{00EE}'),
    (b"iuml", '\u{00EF}'),
    (b"eth", '\u{00F0}'),
    (b"ntilde", '\u{00F1}'),
    (b"ograve", '\u{00F2}'),
    (b"oacute", '\u{00F3}'),
    (b"ocirc", '\u{00F4}'),
    (b"otilde", '\u{00F5}'),
    (b"ouml", '\u{00F6}'),
    (b"oslash", '\u{00F8}'),
    (b"ugrave", '\u{00F9}'),
    (b"uacute", '\u{00FA}'),
    (b"ucirc", '\u{00FB}'),
    (b"uuml", '\u{00FC}'),
    (b"yacute", '\u{00FD}'),
    (b"thorn", '\u{00FE}'),
    (b"yuml", '\u{00FF}'),
];

fn eq(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| x == y)
}

fn digit(c: u8, radix: u32) -> Option<u32> {
    let v = match c {
        b'0'..=b'9' => (c - b'0') as u32,
        b'a'..=b'f' => (c - b'a') as u32 + 10,
        b'A'..=b'F' => (c - b'A') as u32 + 10,
        _ => return None,
    };
    if v < radix {
        Some(v)
    } else {
        None
    }
}

fn numeric(name: &[u8]) -> Option<char> {
    let (radix, digits) = if name.len() > 1 && (name[1] == b'x' || name[1] == b'X') {
        (16u32, &name[2..])
    } else {
        (10u32, &name[1..])
    };
    if digits.is_empty() {
        return None;
    }
    let mut v: u32 = 0;
    for &c in digits {
        v = v.checked_mul(radix)?.checked_add(digit(c, radix)?)?;
        if v > 0x10FFFF {
            return None;
        }
    }
    /* C0 控制符（换行除外的那批）在 HTML 里本来就是非法引用，显示成方块
     * 不如当它不存在，保留原样由调用方处理。代理区同理。 */
    if v < 0x20 && v != 0x09 && v != 0x0A {
        return None;
    }
    if (0xD800..=0xDFFF).contains(&v) {
        return None;
    }
    /* HTML 规范 13.2.5.80：80..9F 这一段的数字引用不是它写的那一个码位，而是
     * windows-1252 在同位置上的字符。老编辑器（Word 粘贴、早期 CMS、GBK 页面
     * 转 UTF-8 时的漏网字符）把弯引号、破折号、项目符号写成 `&#146;` `&#150;`
     * `&#149;`，照原码解出来是一个 C1 控制符——字体里没有这个字形，正文里
     * 显示成方框，`don't` 就成了 `don□t`。浏览器都按下面这张表解释。
     * 0x81/0x8D/0x8F/0x90/0x9D 在 windows-1252 里没有定义，规范让它们保持
     * 原码位。 */
    const C1_REMAP: [u32; 32] = [
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
        0x2039, 0x0152, 0x008D, 0x017D, 0x008F, 0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
        0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
    ];
    if (0x80..=0x9F).contains(&v) {
        v = C1_REMAP[(v - 0x80) as usize];
    }
    char::from_u32(v)
}

/// 解码 `&…;` 中间的那段名字（`amp`、`#169`、`#xA9`）。不认识返回 `None`。
pub fn decode(name: &[u8]) -> Option<char> {
    /* 最长的是 `#x10FFFF` 9 个字节；再长的名字不可能是引用。 */
    if name.is_empty() || name.len() > 10 {
        return None;
    }
    if name[0] == b'#' {
        return numeric(name);
    }
    /* 不换行空格（U+00A0）：宽度是字体自己的空白字形，折行器把它当普通字符，
     * 于是它既不会成为断点，也不会和旁边的空格合并。 */
    if eq(name, b"nbsp") {
        return Some('\u{00A0}');
    }
    for s in SPACES {
        if eq(name, s) {
            return Some(' ');
        }
    }
    for &(n, c) in NAMED.iter() {
        if eq(name, n) {
            return Some(c);
        }
    }
    for &(n, c) in LATIN1.iter() {
        if eq(name, n) {
            return Some(c);
        }
    }
    None
}
