//! 宿主机用例：HTML 字符引用解码表（`apps/src/html_entity.rs`）。
//!
//! 旧实现只认九个名字，其余（`&copy; &middot; &times; &sect; …`）原样留在
//! 正文里，页脚显示成 "&copy; 2026"；数字引用则一直是对的，所以同一个符号
//! 在不同站点上一半正常一半乱。这些断言把"名字表 + 数字引用 + 拒绝边界"
//! 三件事钉住。
//!
//! 编译方式见 scripts/browser-html-selftest.sh。

#[path = "../apps/src/html_entity.rs"]
mod html_entity;

use html_entity::{at, decode};

/* `a!(runner, "&nbsp", in_attr, want)`：一处字符引用从 `&` 开始的完整解析结果
 * （字符 + 吃掉的字节数），比单独测 `decode` 更能钉住「省略分号」的边界。 */
macro_rules! a {
    ($r:expr, $src:expr, $attr:expr, $want:expr) => {
        $r.one($src, $attr, $want)
    };
}

/// HTML 4.01 的完整名单（252 个减去五个零宽/不可见的名字，另加 XML 的
/// `&apos;`）：一个都不许少，少一个就是正文里多一段字面量 `&…;`。
/// `ensp`/`emsp`/`thinsp` 这一列写的是空格：它们按可折叠空白解码（折行器要
/// 把它们当断点），不是 U+2002/U+2003/U+2009。
const FULL: [(&[u8], char); 248] = [
    (b"AElig", '\u{C6}'), (b"Aacute", '\u{C1}'), (b"Acirc", '\u{C2}'),
    (b"Agrave", '\u{C0}'), (b"Alpha", '\u{391}'), (b"Aring", '\u{C5}'),
    (b"Atilde", '\u{C3}'), (b"Auml", '\u{C4}'), (b"Beta", '\u{392}'),
    (b"Ccedil", '\u{C7}'), (b"Chi", '\u{3A7}'), (b"Dagger", '\u{2021}'),
    (b"Delta", '\u{394}'), (b"ETH", '\u{D0}'), (b"Eacute", '\u{C9}'),
    (b"Ecirc", '\u{CA}'), (b"Egrave", '\u{C8}'), (b"Epsilon", '\u{395}'),
    (b"Eta", '\u{397}'), (b"Euml", '\u{CB}'), (b"Gamma", '\u{393}'),
    (b"Iacute", '\u{CD}'), (b"Icirc", '\u{CE}'), (b"Igrave", '\u{CC}'),
    (b"Iota", '\u{399}'), (b"Iuml", '\u{CF}'), (b"Kappa", '\u{39A}'),
    (b"Lambda", '\u{39B}'), (b"Mu", '\u{39C}'), (b"Ntilde", '\u{D1}'),
    (b"Nu", '\u{39D}'), (b"OElig", '\u{152}'), (b"Oacute", '\u{D3}'),
    (b"Ocirc", '\u{D4}'), (b"Ograve", '\u{D2}'), (b"Omega", '\u{3A9}'),
    (b"Omicron", '\u{39F}'), (b"Oslash", '\u{D8}'), (b"Otilde", '\u{D5}'),
    (b"Ouml", '\u{D6}'), (b"Phi", '\u{3A6}'), (b"Pi", '\u{3A0}'),
    (b"Prime", '\u{2033}'), (b"Psi", '\u{3A8}'), (b"Rho", '\u{3A1}'),
    (b"Scaron", '\u{160}'), (b"Sigma", '\u{3A3}'), (b"THORN", '\u{DE}'),
    (b"Tau", '\u{3A4}'), (b"Theta", '\u{398}'), (b"Uacute", '\u{DA}'),
    (b"Ucirc", '\u{DB}'), (b"Ugrave", '\u{D9}'), (b"Upsilon", '\u{3A5}'),
    (b"Uuml", '\u{DC}'), (b"Xi", '\u{39E}'), (b"Yacute", '\u{DD}'),
    (b"Yuml", '\u{178}'), (b"Zeta", '\u{396}'), (b"aacute", '\u{E1}'),
    (b"acirc", '\u{E2}'), (b"acute", '\u{B4}'), (b"aelig", '\u{E6}'),
    (b"agrave", '\u{E0}'), (b"alefsym", '\u{2135}'), (b"alpha", '\u{3B1}'),
    (b"amp", '\u{26}'), (b"and", '\u{2227}'), (b"ang", '\u{2220}'),
    (b"aring", '\u{E5}'), (b"asymp", '\u{2248}'), (b"atilde", '\u{E3}'),
    (b"auml", '\u{E4}'), (b"bdquo", '\u{201E}'), (b"beta", '\u{3B2}'),
    (b"brvbar", '\u{A6}'), (b"bull", '\u{2022}'), (b"cap", '\u{2229}'),
    (b"ccedil", '\u{E7}'), (b"cedil", '\u{B8}'), (b"cent", '\u{A2}'),
    (b"chi", '\u{3C7}'), (b"circ", '\u{2C6}'), (b"clubs", '\u{2663}'),
    (b"cong", '\u{2245}'), (b"copy", '\u{A9}'), (b"crarr", '\u{21B5}'),
    (b"cup", '\u{222A}'), (b"curren", '\u{A4}'), (b"dArr", '\u{21D3}'),
    (b"dagger", '\u{2020}'), (b"darr", '\u{2193}'), (b"deg", '\u{B0}'),
    (b"delta", '\u{3B4}'), (b"diams", '\u{2666}'), (b"divide", '\u{F7}'),
    (b"eacute", '\u{E9}'), (b"ecirc", '\u{EA}'), (b"egrave", '\u{E8}'),
    (b"empty", '\u{2205}'), (b"emsp", ' '), (b"ensp", ' '),
    (b"epsilon", '\u{3B5}'), (b"equiv", '\u{2261}'), (b"eta", '\u{3B7}'),
    (b"eth", '\u{F0}'), (b"euml", '\u{EB}'), (b"euro", '\u{20AC}'),
    (b"exist", '\u{2203}'), (b"fnof", '\u{192}'), (b"forall", '\u{2200}'),
    (b"frac12", '\u{BD}'), (b"frac14", '\u{BC}'), (b"frac34", '\u{BE}'),
    (b"frasl", '\u{2044}'), (b"gamma", '\u{3B3}'), (b"ge", '\u{2265}'),
    (b"gt", '\u{3E}'), (b"hArr", '\u{21D4}'), (b"harr", '\u{2194}'),
    (b"hearts", '\u{2665}'), (b"hellip", '\u{2026}'), (b"iacute", '\u{ED}'),
    (b"icirc", '\u{EE}'), (b"iexcl", '\u{A1}'), (b"igrave", '\u{EC}'),
    (b"image", '\u{2111}'), (b"infin", '\u{221E}'), (b"int", '\u{222B}'),
    (b"iota", '\u{3B9}'), (b"iquest", '\u{BF}'), (b"isin", '\u{2208}'),
    (b"iuml", '\u{EF}'), (b"kappa", '\u{3BA}'), (b"lArr", '\u{21D0}'),
    (b"lambda", '\u{3BB}'), (b"lang", '\u{27E8}'), (b"laquo", '\u{AB}'),
    (b"larr", '\u{2190}'), (b"lceil", '\u{2308}'), (b"ldquo", '\u{201C}'),
    (b"le", '\u{2264}'), (b"lfloor", '\u{230A}'), (b"lowast", '\u{2217}'),
    (b"loz", '\u{25CA}'), (b"lsaquo", '\u{2039}'), (b"lsquo", '\u{2018}'),
    (b"lt", '\u{3C}'), (b"macr", '\u{AF}'), (b"mdash", '\u{2014}'),
    (b"micro", '\u{B5}'), (b"middot", '\u{B7}'), (b"minus", '\u{2212}'),
    (b"mu", '\u{3BC}'), (b"nabla", '\u{2207}'), (b"nbsp", '\u{A0}'),
    (b"ndash", '\u{2013}'), (b"ne", '\u{2260}'), (b"ni", '\u{220B}'),
    (b"not", '\u{AC}'), (b"notin", '\u{2209}'), (b"nsub", '\u{2284}'),
    (b"ntilde", '\u{F1}'), (b"nu", '\u{3BD}'), (b"oacute", '\u{F3}'),
    (b"ocirc", '\u{F4}'), (b"oelig", '\u{153}'), (b"ograve", '\u{F2}'),
    (b"oline", '\u{203E}'), (b"omega", '\u{3C9}'), (b"omicron", '\u{3BF}'),
    (b"oplus", '\u{2295}'), (b"or", '\u{2228}'), (b"ordf", '\u{AA}'),
    (b"ordm", '\u{BA}'), (b"oslash", '\u{F8}'), (b"otilde", '\u{F5}'),
    (b"otimes", '\u{2297}'), (b"ouml", '\u{F6}'), (b"para", '\u{B6}'),
    (b"part", '\u{2202}'), (b"permil", '\u{2030}'), (b"perp", '\u{22A5}'),
    (b"phi", '\u{3C6}'), (b"pi", '\u{3C0}'), (b"piv", '\u{3D6}'),
    (b"plusmn", '\u{B1}'), (b"pound", '\u{A3}'), (b"prime", '\u{2032}'),
    (b"prod", '\u{220F}'), (b"prop", '\u{221D}'), (b"psi", '\u{3C8}'),
    (b"quot", '\u{22}'), (b"rArr", '\u{21D2}'), (b"radic", '\u{221A}'),
    (b"rang", '\u{27E9}'), (b"raquo", '\u{BB}'), (b"rarr", '\u{2192}'),
    (b"rceil", '\u{2309}'), (b"rdquo", '\u{201D}'), (b"real", '\u{211C}'),
    (b"reg", '\u{AE}'), (b"rfloor", '\u{230B}'), (b"rho", '\u{3C1}'),
    (b"rsaquo", '\u{203A}'), (b"rsquo", '\u{2019}'), (b"sbquo", '\u{201A}'),
    (b"scaron", '\u{161}'), (b"sdot", '\u{22C5}'), (b"sect", '\u{A7}'),
    (b"sigma", '\u{3C3}'), (b"sigmaf", '\u{3C2}'), (b"sim", '\u{223C}'),
    (b"spades", '\u{2660}'), (b"sub", '\u{2282}'), (b"sube", '\u{2286}'),
    (b"sum", '\u{2211}'), (b"sup", '\u{2283}'), (b"sup1", '\u{B9}'),
    (b"sup2", '\u{B2}'), (b"sup3", '\u{B3}'), (b"supe", '\u{2287}'),
    (b"szlig", '\u{DF}'), (b"tau", '\u{3C4}'), (b"there4", '\u{2234}'),
    (b"theta", '\u{3B8}'), (b"thetasym", '\u{3D1}'), (b"thinsp", ' '),
    (b"thorn", '\u{FE}'), (b"tilde", '\u{2DC}'), (b"times", '\u{D7}'),
    (b"trade", '\u{2122}'), (b"uArr", '\u{21D1}'), (b"uacute", '\u{FA}'),
    (b"uarr", '\u{2191}'), (b"ucirc", '\u{FB}'), (b"ugrave", '\u{F9}'),
    (b"uml", '\u{A8}'), (b"upsih", '\u{3D2}'), (b"upsilon", '\u{3C5}'),
    (b"uuml", '\u{FC}'), (b"weierp", '\u{2118}'), (b"xi", '\u{3BE}'),
    (b"yacute", '\u{FD}'), (b"yen", '\u{A5}'), (b"yuml", '\u{FF}'),
    (b"zeta", '\u{3B6}'), (b"apos", '\u{27}'),
];

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn one(&mut self, src: &[u8], in_attr: bool, want: Option<(char, usize)>) {
        self.checks += 1;
        let got = at(src, in_attr);
        if got != want {
            self.fails += 1;
            println!(
                "FAIL at {:?} (attr {}): want {:?}, got {:?}",
                core::str::from_utf8(src).unwrap_or("<bytes>"),
                in_attr,
                want,
                got
            );
        }
    }

    fn is(&mut self, name: &[u8], want: Option<char>) {
        self.checks += 1;
        let got = decode(name);
        if got != want {
            self.fails += 1;
            println!(
                "FAIL {:?}: want {:?}, got {:?}",
                core::str::from_utf8(name).unwrap_or("<bytes>"),
                want,
                got
            );
        }
    }
}

fn main() {
    let mut r = Runner::new();

    /* 老表里的五个基本引用：不能因为改表而退化。 */
    r.is(b"amp", Some('&'));
    r.is(b"lt", Some('<'));
    r.is(b"gt", Some('>'));
    r.is(b"quot", Some('"'));
    r.is(b"apos", Some('\''));
    /* `&nbsp;` 是 U+00A0，不是可折叠的空格：折行器拿它当普通字符，正文里的
     * "10&nbsp;km" 才是一个整词，`&nbsp;&nbsp;&nbsp;&nbsp;` 才占四格宽度。
     * 这三个名字仍然只是空白，两者不能混成一个。 */
    r.is(b"nbsp", Some('\u{00A0}'));
    r.is(b"ensp", Some(' '));
    r.is(b"emsp", Some(' '));
    r.is(b"thinsp", Some(' '));

    /* 新补的名字：页脚/条款/价格里最常见的那些。 */
    r.is(b"copy", Some('\u{00A9}'));
    r.is(b"reg", Some('\u{00AE}'));
    r.is(b"trade", Some('\u{2122}'));
    r.is(b"middot", Some('\u{00B7}'));
    r.is(b"times", Some('\u{00D7}'));
    r.is(b"sect", Some('\u{00A7}'));
    r.is(b"laquo", Some('\u{00AB}'));
    r.is(b"raquo", Some('\u{00BB}'));
    r.is(b"mdash", Some('\u{2014}'));
    r.is(b"hellip", Some('\u{2026}'));
    r.is(b"euro", Some('\u{20AC}'));
    r.is(b"larr", Some('\u{2190}'));
    r.is(b"alpha", Some('\u{03B1}'));

    /* Latin-1 的字母与符号：德语、法语、西班牙语、葡萄牙语、北欧站点把它们
     * 写成分号引用（"M&uuml;nchen"、"Fran&ccedil;ais"、"Espa&ntilde;a"、
     * "&Aring;land"），表里没有就整串按字面画出来，一个词中间夹着
     * "&uuml;"，读起来像页面坏了。大小写两种写法都要在表里。 */
    r.is(b"uuml", Some('\u{00FC}'));
    r.is(b"Uuml", Some('\u{00DC}'));
    r.is(b"auml", Some('\u{00E4}'));
    r.is(b"ouml", Some('\u{00F6}'));
    r.is(b"szlig", Some('\u{00DF}'));
    r.is(b"eacute", Some('\u{00E9}'));
    r.is(b"egrave", Some('\u{00E8}'));
    r.is(b"ecirc", Some('\u{00EA}'));
    r.is(b"agrave", Some('\u{00E0}'));
    r.is(b"ccedil", Some('\u{00E7}'));
    r.is(b"ntilde", Some('\u{00F1}'));
    r.is(b"Ntilde", Some('\u{00D1}'));
    r.is(b"aacute", Some('\u{00E1}'));
    r.is(b"iacute", Some('\u{00ED}'));
    r.is(b"oacute", Some('\u{00F3}'));
    r.is(b"uacute", Some('\u{00FA}'));
    r.is(b"aring", Some('\u{00E5}'));
    r.is(b"Aring", Some('\u{00C5}'));
    r.is(b"oslash", Some('\u{00F8}'));
    r.is(b"Oslash", Some('\u{00D8}'));
    r.is(b"aelig", Some('\u{00E6}'));
    r.is(b"AElig", Some('\u{00C6}'));
    r.is(b"thorn", Some('\u{00FE}'));
    r.is(b"yuml", Some('\u{00FF}'));
    /* 同一段码位里的符号：报价单、条款页、法语排版常见。 */
    r.is(b"iexcl", Some('\u{00A1}'));
    r.is(b"iquest", Some('\u{00BF}'));
    r.is(b"curren", Some('\u{00A4}'));
    r.is(b"brvbar", Some('\u{00A6}'));
    r.is(b"uml", Some('\u{00A8}'));
    r.is(b"ordf", Some('\u{00AA}'));
    r.is(b"ordm", Some('\u{00BA}'));
    r.is(b"not", Some('\u{00AC}'));
    r.is(b"macr", Some('\u{00AF}'));
    r.is(b"acute", Some('\u{00B4}'));
    r.is(b"micro", Some('\u{00B5}'));
    r.is(b"cedil", Some('\u{00B8}'));
    /* 名字大小写敏感：`&Auml;` 与 `&auml;` 是两个不同的字符，不能互相顶替。 */
    r.is(b"Auml", Some('\u{00C4}'));
    r.is(b"times", Some('\u{00D7}'));
    r.is(b"divide", Some('\u{00F7}'));

    /* 全量名单：HTML 4.01 的每一个名字都要解出来。表里少一个名字，页面上就
     * 多一段字面量 `&rArr;` / `&isin;` / `&lambda;`，而这批符号在正文里出现
     * 的频率一点都不比 `&copy;` 低。这条循环把「少一个」直接变成用例失败。 */
    for &(name, ch) in FULL.iter() {
        r.is(name, Some(ch));
    }

    /* 数字引用：十进制/十六进制/大小写 x。 */
    r.is(b"#169", Some('\u{00A9}'));
    r.is(b"#xA9", Some('\u{00A9}'));
    r.is(b"#XA9", Some('\u{00A9}'));
    r.is(b"#20013", Some('\u{4E2D}'));
    r.is(b"#x4E2D", Some('\u{4E2D}'));
    r.is(b"#x1F600", Some('\u{1F600}'));

    /* 拒绝边界：未知名字、空名字、越界码位、代理区、C0 控制符、过长名字。 */
    r.is(b"bogus", None);
    r.is(b"", None);
    r.is(b"#", None);
    r.is(b"#x", None);
    r.is(b"#xZZ", None);
    r.is(b"#1114112", None); /* > 0x10FFFF */
    r.is(b"#xD800", None);   /* 代理区 */
    r.is(b"#1", None);       /* C0 控制符 */
    r.is(b"abcdefghijk", None);

    /* 省略分号（HTML 的 "missing-semicolon-after-character-reference"）。
     * 浏览器把 `&nbsp` `&copy` `&#169` 照引用解码，页面里写的字面量就消失；
     * 这里钉住三件事：正文里 legacy 名字与数字引用都能省分号、非 legacy 名字
     * 不能省、属性值里后面紧跟字母数字或 `=` 时必须保持字面量。 */
    a!(&mut r, b"&nbsp", false, Some(('\u{00A0}', 5)));
    a!(&mut r, b"&copy 2026", false, Some(('\u{00A9}', 5)));
    a!(&mut r, b"&ampx", false, Some(('&', 4)));
    a!(&mut r, b"&#169", false, Some(('\u{00A9}', 5)));
    a!(&mut r, b"&#xA9", false, Some(('\u{00A9}', 5)));
    a!(&mut r, b"&nbsp;", false, Some(('\u{00A0}', 6)));
    a!(&mut r, b"&hellip2", false, None);
    a!(&mut r, b"&trade", false, None);
    a!(&mut r, b"&copy=2", true, None);
    a!(&mut r, b"&ampx", true, None);
    a!(&mut r, b"&nbsp x", true, Some(('\u{00A0}', 5)));
    a!(&mut r, b"&amp;b=2", true, Some(('&', 5)));
    /* `notin` 现在在表里，而且 HTML 4 名字都能省分号，所以 `&notin` 是
     * U+2209（∉）而不是以前那个 `&not` + "in"（¬in）——后者只是表里缺名字
     * 时「最长匹配退化到 `not`」的副产物，没有页面希望自己的 `&notin` 变成
     * "¬in"。真正该退化的是 `&notit`（"notit" 里只有 `not` 是完整名字）。 */
    a!(&mut r, b"&notin", false, Some(('\u{2209}', 6)));
    a!(&mut r, b"&notit", false, Some(('\u{00AC}', 4)));
    a!(&mut r, b"&not", false, Some(('\u{00AC}', 4))); /* 表尾也能省分号 */
    a!(&mut r, b"&not ", false, Some(('\u{00AC}', 4)));
    /* 语法上是数字引用、码位非法时规范给 U+FFFD（0 / 代理区 / 超出 10FFFF），
     * 而不是把 `&#0` 原样留在正文或地址里。 */
    a!(&mut r, b"&#0", false, Some(('\u{FFFD}', 3)));
    a!(&mut r, b"&#xD800;", false, Some(('\u{FFFD}', 8)));
    a!(&mut r, b"&#1114112", false, Some(('\u{FFFD}', 9)));

    println!("html-entity: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
