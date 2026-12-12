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

use html_entity::decode;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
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
    r.is(b"nbsp", Some(' '));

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
    r.is(b"ensp", Some(' '));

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

    println!("html-entity: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
