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
const SPACES: [&[u8]; 4] = [b"nbsp", b"ensp", b"emsp", b"thinsp"];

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
    None
}
