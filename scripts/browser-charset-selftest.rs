//! 宿主机用例：GB2312/GBK 正文解码（`apps/src/charset.rs`，浏览器用的同一份）。
//!
//! 锁住两件事：
//!   1. `declared()` 只在响应头 / `<meta>` 里真有 charset=gb* 时才认 GB，头里
//!      声明的 charset 优先于正文，正文散文里的 "charset" 不算数；
//!   2. `to_utf8()` 把 GB2312 字节对（含符号区、一级/二级汉字、全角标点）
//!      转成正确 UTF-8，坏字节回 '?' 而不是静默消失，短缓冲不输出半个字。
//!
//! 期望值来自 Python 的 gb2312 编解码器（与码表生成脚本同一来源）。
//! 编译方式见 scripts/browser-charset-selftest.sh。

#[path = "../apps/src/charset.rs"]
mod charset;

use charset::{bom, bom_len, declared, is_gb_name, to_utf8, utf16_to_utf8};
use charset::{BOM_NONE, BOM_UTF16BE, BOM_UTF16LE, BOM_UTF8};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn ok(&mut self, name: &str, cond: bool, detail: &str) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("FAIL {name}: {detail}");
        }
    }

    fn decode(&mut self, name: &str, src: &[u8], want: &str) {
        let mut out = [0u8; 256];
        let n = to_utf8(src, &mut out);
        let got = &out[..n];
        let match_ok = got == want.as_bytes();
        let detail = format!(
            "输入 {:02X?} 得到 {:?}，期望 {:?}",
            src,
            String::from_utf8_lossy(got),
            want
        );
        self.ok(name, match_ok, &detail);
    }

    fn declare(&mut self, name: &str, head: &str, body: &str, want: bool) {
        let got = declared(head.as_bytes(), body.as_bytes());
        let detail = format!("头 {:?} 正文 {:?} 得到 {got}", head, body);
        self.ok(name, got == want, &detail);
    }

    fn utf16(&mut self, name: &str, src: &[u8], big_endian: bool, want: &str) {
        let mut out = [0u8; 64];
        let n = utf16_to_utf8(src, big_endian, &mut out);
        let got = &out[..n];
        let detail = format!(
            "输入 {:02X?} 得到 {:?}，期望 {:?}",
            src,
            String::from_utf8_lossy(got),
            want
        );
        self.ok(name, got == want.as_bytes(), &detail);
    }
}

fn main() {
    let mut r = Runner::new();

    /* 1. ASCII 原样通过，GB2312 各段都能还原。 */
    r.decode("纯 ASCII", b"hello", "hello");
    r.decode("中文", &[0xD6, 0xD0, 0xCE, 0xC4, 0xB2, 0xE2, 0xCA, 0xD4], "中文测试");
    r.decode(
        "全角标点",
        &[0xC4, 0xE3, 0xBA, 0xC3, 0xA3, 0xAC, 0xCA, 0xC0, 0xBD, 0xE7, 0xA1, 0xA3],
        "你好，世界。",
    );
    r.decode("中英混排", &[0xD6, 0xD0, 0xCE, 0xC4, 0x20, 0x50, 0x48, 0x50], "中文 PHP");
    r.decode("两侧 ASCII", &[0x61, 0xD6, 0xD0, 0x62], "a中b");
    r.decode("二级汉字", &[0xF6, 0xCE], "鑫");
    r.decode("末行汉字", &[0xF7, 0xFE], "齄");
    r.decode("符号区空格", &[0xA1, 0xA1], "\u{3000}");
    r.decode("CP936 欧元", &[0x80], "\u{20AC}");

    /* 2. 解不出来的字节答 '?'，不吞字也不输出半个字。 */
    r.decode("GBK 扩展区", &[0x81, 0x40], "?");
    r.decode("孤立高位字节", &[0xD6], "");
    r.decode("尾字节非法", &[0xD6, 0x20], "? ");
    r.decode("0xFF 开头", &[0xFF], "?");

    /* 3. 输出缓冲不够时停在字符边界：不越界，也不输出残字节。 */
    let mut small = [0u8; 4];
    let n = to_utf8(&[0xD6, 0xD0, 0xCE, 0xC4], &mut small);
    let trimmed_ok = n <= small.len() && core::str::from_utf8(&small[..n]).is_ok();
    let detail = format!("写入 {n} 字节：{:02X?}", &small[..n]);
    r.ok("短缓冲不残字", trimmed_ok, &detail);

    /* 4. charset 名字。 */
    r.ok("gb2312", is_gb_name(b"gb2312"), "gb2312");
    r.ok("GBK 大写", is_gb_name(b"GBK"), "GBK");
    r.ok("gb18030", is_gb_name(b"gb18030"), "gb18030");
    r.ok("x-gbk", is_gb_name(b"x-gbk"), "x-gbk");
    r.ok("csgb2312", is_gb_name(b"csgb2312"), "csgb2312");
    r.ok("带引号", is_gb_name(b"\"gbk\""), "\"gbk\"");
    r.ok("utf-8 不是 GB", !is_gb_name(b"utf-8"), "utf-8");
    r.ok("big5 不是 GB", !is_gb_name(b"big5"), "big5");

    /* 5. 响应头优先，正文 <meta> 兜底。 */
    r.declare(
        "头 gb2312",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=gb2312\r\n\r\n",
        "<html><body>x</body></html>",
        true,
    );
    r.declare(
        "头大写 GBK",
        "HTTP/1.1 200 OK\r\nCONTENT-TYPE: TEXT/HTML; CHARSET=GBK\r\n\r\n",
        "",
        true,
    );
    r.declare(
        "头 utf-8",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n",
        "",
        false,
    );
    r.declare(
        "头 utf-8 压过正文 meta",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n",
        "<meta charset=gbk>",
        false,
    );
    r.declare(
        "头没写 charset、meta 兜底",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n",
        "<html><head><meta charset=gbk></head></html>",
        true,
    );
    r.declare(
        "meta 引号大写",
        "",
        "<HTML><HEAD><META CHARSET=\"GB2312\"></HEAD>",
        true,
    );
    r.declare(
        "http-equiv 写法",
        "",
        "<meta http-equiv=\"Content-Type\" content=\"text/html; charset=gb2312\">",
        true,
    );
    r.declare("big5 不认", "", "<meta charset=big5>", false);
    r.declare("没有声明", "", "<html><body>中文</body></html>", false);

    /* 6. 只有真的 <meta> 标签才声明编码：别的属性名、注释、脚本里的字符串
     * 都不是声明。这些以前都被当成 gb2312，把 UTF-8 页整页解码成乱码。 */
    r.declare(
        "accept-charset 不是页面编码",
        "",
        "<html><body><form accept-charset=\"gbk\"></form></body></html>",
        false,
    );
    r.declare(
        "头写 utf-8 时 accept-charset 也不改变判定",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n",
        "<form accept-charset=gbk>",
        false,
    );
    r.declare(
        "data-charset 属性不算",
        "",
        "<html><body><div data-charset=gbk>x</div></body></html>",
        false,
    );
    r.declare("注释里的 charset", "", "<!-- charset=gbk --><p>hi</p>", false);
    r.declare(
        "被注释掉的 meta",
        "",
        "<head><!-- <meta charset=gbk> --><meta charset=utf-8></head>",
        false,
    );
    r.declare(
        "script 里的 meta 字符串",
        "",
        "<head><script>var s=\"<meta charset=gbk>\";</script></head>",
        false,
    );
    r.declare(
        "style 里的 meta 字符串",
        "",
        "<head><style>/* <meta charset=gbk> */</style></head>",
        false,
    );
    r.declare(
        "textarea 里的 meta 文本",
        "",
        "<head><textarea><meta charset=gbk></textarea></head>",
        false,
    );
    /* 脚本过后仍要能认出紧跟着的真 meta。 */
    r.declare(
        "script 之后真 meta",
        "",
        "<head><script>x()</script><meta charset=gbk></head>",
        true,
    );
    /* 头里的声明仍然压过正文里的一切（包括注释）。 */
    r.declare(
        "头 gb2312 压过正文注释",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=gb2312\r\n\r\n",
        "<!-- charset=utf-8 --><p>x</p>",
        true,
    );
    /* 404 字节之外才出现的 meta 不参与（只扫开头）。 */
    r.declare("散文里的 charset", "", "<p>charset=gbk 是什么意思</p>", false);
    /* 404 字节之外才出现的 meta 不参与（只扫开头）。 */
    let mut far = vec![b' '; 5000];
    far.extend_from_slice(b"<meta charset=gbk>");
    let far_ok = !declared(b"", &far);
    r.ok("远处 meta 不算", far_ok, "5000 字节之后的 meta 被当成声明");

    /* 7. 字节序标记与 UTF-16。Windows 存的「Unicode」页面是 UTF-16：以前整份
     * 正文被当成 UTF-8/GBK 画，满屏乱码；带 BOM 的 UTF-8 页面则会在第一行前
     * 多出一个 U+FEFF（没有字形但占一格），标题整体右移。 */
    r.ok("UTF-8 BOM", bom(&[0xEF, 0xBB, 0xBF, b'a']) == BOM_UTF8, "EF BB BF");
    r.ok("UTF-16LE BOM", bom(&[0xFF, 0xFE, 0x41, 0x00]) == BOM_UTF16LE, "FF FE");
    r.ok("UTF-16BE BOM", bom(&[0xFE, 0xFF, 0x00, 0x41]) == BOM_UTF16BE, "FE FF");
    r.ok("没有 BOM", bom(b"hello") == BOM_NONE, "hello");
    r.ok("只有两个 BOM 字节", bom(&[0xEF, 0xBB]) == BOM_NONE, "EF BB");
    /* FF FE 也可能是 UTF-32LE 的开头；这个浏览器只认 UTF-16，UTF-32 的正文
     * 仍会乱，但不比现在更糟。 */
    r.ok("UTF-32LE 前缀按 UTF-16LE 认", bom(&[0xFF, 0xFE, 0x00, 0x00]) == BOM_UTF16LE, "FF FE 00 00");
    r.ok("UTF-8 BOM 长度 3", bom_len(BOM_UTF8) == 3, "3");
    r.ok("UTF-16 BOM 长度 2", bom_len(BOM_UTF16LE) == 2 && bom_len(BOM_UTF16BE) == 2, "2");
    r.ok("没有 BOM 长度 0", bom_len(BOM_NONE) == 0, "0");

    /* ASCII 在两种字节序下都还原。 */
    r.utf16("UTF-16LE ASCII", &[0x41, 0x00, 0x42, 0x00], false, "AB");
    r.utf16("UTF-16BE ASCII", &[0x00, 0x41, 0x00, 0x42], true, "AB");
    /* 中文：U+4E2D U+6587 → 2D 4E 87 65（LE）。 */
    r.utf16("UTF-16LE 中文", &[0x2D, 0x4E, 0x87, 0x65], false, "中文");
    r.utf16("UTF-16BE 中文", &[0x4E, 0x2D, 0x65, 0x87], true, "中文");
    /* U+1F600 = D83D DE00：代理对必须合成一个码点，不是两个 U+FFFD。 */
    r.utf16("UTF-16LE 代理对", &[0x3D, 0xD8, 0x00, 0xDE], false, "\u{1F600}");
    r.utf16("UTF-16BE 代理对", &[0xD8, 0x3D, 0xDE, 0x00], true, "\u{1F600}");
    /* 落单的代理：答替换字符，不吞掉整段。 */
    r.utf16("孤立高代理", &[0x3D, 0xD8], false, "\u{FFFD}");
    r.utf16("孤立低代理", &[0x00, 0xDE], false, "\u{FFFD}");
    r.utf16("高代理后接普通字符", &[0x3D, 0xD8, 0x41, 0x00], false, "\u{FFFD}A");
    /* 奇数个字节：最后一个字节不是字符，丢掉。 */
    r.utf16("奇数尾字节", &[0x41, 0x00, 0x42], false, "A");
    r.utf16("空输入", b"", false, "");

    /* 输出缓冲不够时停在码点边界，不写半个 UTF-8 序列。 */
    let mut tiny = [0u8; 2];
    let tn = utf16_to_utf8(&[0x2D, 0x4E], false, &mut tiny);
    let tiny_ok = tn == 0 && core::str::from_utf8(&tiny[..tn]).is_ok();
    r.ok("短缓冲不残字", tiny_ok, "两字节缓冲写出了三字节汉字的半个字");

    println!("charset: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
