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
    a!(&mut r, b"&notin", false, Some(('\u{00AC}', 4))); /* 最长匹配是 `not` */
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
