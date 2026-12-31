//! 宿主机用例：`apps/src/html_tag.rs`（属性读取 / `<title>` / 非文本元素占位）。
//!
//! 这里钉住三件在浏览器里看得见的事：
//!
//! * `<title>A&amp;B</title>` 的窗口标题必须是 "A&B"——正文早就解码引用，
//!   标题不解码，同一个页面两处对同一串字节给出两种结果。
//! * `<img>` / `<input>` 不能整段消失：以前图片站是一页空白、登录页只剩
//!   "用户名 密码 登录"，现在至少留一行占位，且 `hidden` 字段不留。
//! * 属性名大小写不敏感、值里的字符引用解码、值不存在时返回 None。
//!
//! 编译方式见 scripts/browser-tag-selftest.sh。

#[path = "../apps/src/html_entity.rs"]
mod html_entity;
#[path = "../apps/src/html_tag.rs"]
mod html_tag;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn num(&mut self, what: &str, got: usize, want: usize) {
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {}: want {}, got {}", what, want, got);
        }
    }

    fn attr(&mut self, what: &str, tag: &[u8], name: &[u8], want: Option<&[u8]>) {
        let mut buf = [0u8; 64];
        let got = html_tag::attr(tag, name, &mut buf);
        self.checks += 1;
        match (got, want) {
            (None, None) => {}
            (Some(n), Some(w)) => {
                if &buf[..n] != w {
                    self.fails += 1;
                    println!(
                        "FAIL {}: want {:?}, got {:?}",
                        what,
                        core::str::from_utf8(w).unwrap_or("<bytes>"),
                        core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>")
                    );
                }
            }
            (got, want) => {
                self.fails += 1;
                println!("FAIL {}: want {:?}, got {:?}", what, want, got);
            }
        }
    }

    fn title(&mut self, what: &str, html: &[u8], want: &[u8], cap: usize) {
        let mut buf = [0u8; 32];
        let n = html_tag::title(html, &mut buf[..cap]);
        self.checks += 1;
        if &buf[..n] != want {
            self.fails += 1;
            println!(
                "FAIL {}: want {:?}, got {:?}",
                what,
                core::str::from_utf8(want).unwrap_or("<bytes>"),
                core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>")
            );
        }
    }

    fn ph(&mut self, what: &str, tag: &[u8], name: &[u8], want: &[u8]) {
        let mut buf = [0u8; 64];
        let n = html_tag::placeholder(name, tag, &mut buf);
        self.checks += 1;
        if &buf[..n] != want {
            self.fails += 1;
            println!(
                "FAIL {}: want {:?}, got {:?}",
                what,
                core::str::from_utf8(want).unwrap_or("<bytes>"),
                core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>")
            );
        }
    }

    fn anchor(&mut self, what: &str, tag: &[u8], attrs: &[u8], want: Option<&[u8]>) {
        let mut buf = [0u8; 40];
        let n = html_tag::anchor_name(tag, attrs, &mut buf);
        self.checks += 1;
        let got = if n > 0 { Some(&buf[..n]) } else { None };
        if got != want {
            self.fails += 1;
            println!(
                "FAIL {}: want {:?}, got {:?}",
                what,
                want.map(|w| core::str::from_utf8(w).unwrap_or("<bytes>")),
                got.map(|g| core::str::from_utf8(g).unwrap_or("<bytes>"))
            );
        }
    }

    fn base(&mut self, what: &str, html: &[u8], want: Option<&[u8]>) {
        let mut buf = [0u8; 512];
        let n = html_tag::base_href(html, &mut buf);
        self.checks += 1;
        let got = if n > 0 { Some(&buf[..n]) } else { None };
        if got != want {
            self.fails += 1;
            println!(
                "FAIL {}: want {:?}, got {:?}",
                what,
                want.map(|w| core::str::from_utf8(w).unwrap_or("<bytes>")),
                got.map(|g| core::str::from_utf8(g).unwrap_or("<bytes>"))
            );
        }
    }
}

fn comment_case(r: &mut Runner, what: &str, src: &[u8], want: Option<&[u8]>) {
    let got = html_tag::comment_end(src, 0);
    r.checks += 1;
    match (got, want) {
        (None, None) => {}
        (Some(n), Some(w)) => {
            if &src[..n] != w {
                r.fails += 1;
                println!(
                    "FAIL {}: want {:?}, got {:?}",
                    what,
                    core::str::from_utf8(w).unwrap_or("<bytes>"),
                    core::str::from_utf8(&src[..n]).unwrap_or("<bytes>")
                );
            }
        }
        (got, want) => {
            r.fails += 1;
            println!("FAIL {}: want {:?}, got {:?}", what, want, got);
        }
    }
}

fn raw_case(
    r: &mut Runner,
    what: &str,
    src: &[u8],
    from: usize,
    name: &[u8],
    want: Option<(&[u8], &[u8])>,
) {
    let got = html_tag::raw_text_end(src, from, name);
    r.checks += 1;
    let ok = match (got, want) {
        (None, None) => true,
        (Some((be, nx)), Some((wb, wt))) => &src[from..be] == wb && &src[nx..] == wt,
        _ => false,
    };
    if !ok {
        r.fails += 1;
        println!(
            "FAIL {}: want {:?}, got {:?}",
            what,
            want.map(|(b, t)| (
                core::str::from_utf8(b).unwrap_or("<bytes>").to_owned(),
                core::str::from_utf8(t).unwrap_or("<bytes>").to_owned()
            )),
            got.map(|(be, nx)| (
                core::str::from_utf8(&src[from..be]).unwrap_or("<bytes>").to_owned(),
                core::str::from_utf8(&src[nx..]).unwrap_or("<bytes>").to_owned()
            ))
        );
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- 属性值 ------------------------------------------------------- */
    r.attr("double quoted", b" href=\"/a\" class=x", b"href", Some(b"/a"));
    r.attr("single quoted", b" href='/b'", b"href", Some(b"/b"));
    r.attr("bare value", b" href=/c/d", b"href", Some(b"/c/d"));
    r.attr("name is case-insensitive", b" HREF=\"/e\"", b"href", Some(b"/e"));
    r.attr("entity decoded", b" alt=\"C&amp;J\"", b"alt", Some(b"C&J"));
    r.attr("numeric entity", b" alt=\"&#xA9;2026\"", b"alt", Some(b"\xc2\xa92026"));
    /* C1 区间的数字引用按 windows-1252 解释（HTML 规范 13.2.5.80）：老编辑器把
     * 弯引号、短破折号写成 `&#146;` `&#150;`，照原码会变成一个字体里没有的
     * 控制符（页面上是方框），而不是它本来的标点。 */
    r.attr(
        "cp1252 &#146; is a right quote",
        b" alt=\"don&#146;t\"",
        b"alt",
        Some("don\u{2019}t".as_bytes()),
    );
    r.attr(
        "cp1252 &#150; is an en dash",
        b" alt=\"1&#150;2\"",
        b"alt",
        Some("1\u{2013}2".as_bytes()),
    );
    r.attr(
        "cp1252 &#128; is the euro sign",
        b" alt=\"&#128;5\"",
        b"alt",
        Some("\u{20AC}5".as_bytes()),
    );
    r.attr("tab and newline dropped", b" alt=\"a\tb\nc\"", b"alt", Some(b"abc"));
    r.attr("spaces around =", b" href = \"/f\"", b"href", Some(b"/f"));
    r.attr("missing attribute", b" class=x", b"href", None);
    r.attr("empty quoted value", b" alt=\"\"", b"alt", Some(b""));
    r.attr("prefix is not a match", b" altx=\"no\"", b"alt", None);
    r.attr("attr without value", b" alt", b"alt", Some(b""));
    r.attr("unknown entity kept", b" alt=\"a&nope;b\"", b"alt", Some(b"a&nope;b"));
    /* 省略分号：属性值里的 legacy 名字照样解码，但后面紧跟字母数字或 `=`
     * 时必须保持字面量（HTML 13.2.5.72），否则一条带查询串的链接会被改字。 */
    r.attr(
        "no semicolon legacy in attr",
        b" alt=\"a&nbsp b\"",
        b"alt",
        Some("a\u{00A0} b".as_bytes()),
    );
    r.attr(
        "no semicolon before alnum stays literal",
        b" href=\"/x?a&copy=2\"",
        b"href",
        Some(b"/x?a&copy=2"),
    );
    r.attr(
        "no semicolon before letter stays literal",
        b" href=\"/a&nbspx\"",
        b"href",
        Some(b"/a&nbspx"),
    );
    r.attr(
        "semicolon still decoded in attr",
        b" href=\"/x?a=1&amp;b=2\"",
        b"href",
        Some(b"/x?a=1&b=2"),
    );
    r.attr(
        "numeric without semicolon",
        b" alt=\"x&#169\"",
        b"alt",
        Some(b"x\xc2\xa9"),
    );
    /* 大于号就是标签结束：切片里带 '>' 时必须在它那里停，而不是原地打转。
     * 这里的三条以前会让进程一直转下去（用例挂死，不是失败）——属性名扫描
     * 见到 '>' 得空名字、又不是 '='，外层循环原地重来。 */
    r.attr("'>' ends the tag", b"> href=\"/a\"", b"href", None);
    r.attr("'>' after a value", b"a=1>href=\"/b\"", b"href", None);
    r.attr("attr before '>' still found", b" href=\"/c\">junk", b"href", Some(b"/c"));
    /* 值超长：宁可不认，也不把截断的地址/文案交给页面。 */
    {
        let mut big = [b'x'; 200];
        for (i, b) in b" alt=\"".iter().enumerate() {
            big[i] = *b;
        }
        big[199] = b'"';
        let mut buf = [0u8; 16];
        r.num("value too long is refused", html_tag::attr(&big, b"alt", &mut buf).is_none() as usize, 1);
    }

    /* ---- <title> ------------------------------------------------------ */
    r.title("plain", b"<html><title>Hello</title>", b"Hello", 32);
    r.title("amp decoded", b"<title>A&amp;B</title>", b"A&B", 32);
    r.title("numeric decoded", b"<title>&#x4E2D;&#x6587;</title>", "\u{4E2D}\u{6587}".as_bytes(), 32);
    r.title("pretty printed", b"<head>\n<title>\n  Dev\n  Ops\n</title>", b"Dev Ops", 32);
    r.title("nested tag dropped", b"<title>a<b>c</b>d</title>", b"acd", 32);
    r.title("titlex is not title", b"<titlex>no</titlex><title>yes</title>", b"yes", 32);
    r.title("missing title", b"<p>none</p>", b"", 32);
    r.title("whitespace only", b"<title>   </title>", b"", 32);
    r.title("no close tag", b"<title>open", b"open", 32);
    /* 标题是正文，不是属性值：省略分号的 legacy 名字没有「后跟字母数字就
     * 不解码」那条限制，`&nbsp` `&copy` 都按引用走。 */
    r.title(
        "no semicolon nbsp in title",
        b"<title>A&nbspB</title>",
        "A\u{00A0}B".as_bytes(),
        32,
    );
    r.title(
        "no semicolon copy in title",
        "<title>&copy 2026 某站</title>".as_bytes(),
        "\u{00A9} 2026 某站".as_bytes(),
        32,
    );
    /* 中文标题在 32 字节缓冲里通常切在序列中间：必须退到边界。 */
    r.title("truncate on char boundary", "<title>abcdefghij中文</title>".as_bytes(), b"abcdefghij", 12);
    r.title("out cap respected", b"<title>abcdef</title>", b"abc", 4);

    /* ---- <img> -------------------------------------------------------- */
    r.ph("img with alt", " src=\"/a.png\" alt=\"架构图\"".as_bytes(), b"img", "[图片: 架构图]".as_bytes());
    r.ph("img without alt", b" src=\"/a.png\"", b"img", "[图片]".as_bytes());
    r.ph("img alt entity", " alt=\"C&amp;J 合影\"".as_bytes(), b"img", "[图片: C&J 合影]".as_bytes());
    r.ph("img tag case", b" alt=x", b"IMG", "[图片: x]".as_bytes());

    /* ---- <input> ------------------------------------------------------ */
    r.ph("input default is text", b" name=user", b"input", "[输入框]".as_bytes());
    r.ph("input password", b" type=\"password\"", b"input", "[输入框]".as_bytes());
    r.ph("input submit with value", " type=submit value=\"登录\"".as_bytes(), b"input", "[按钮: 登录]".as_bytes());
    r.ph("input submit without value", b" type=\"submit\"", b"input", "[按钮]".as_bytes());
    r.ph("input button", " type=button value=\"搜索\"".as_bytes(), b"input", "[按钮: 搜索]".as_bytes());
    r.ph("input hidden leaves nothing", b" type=\"hidden\" name=csrf value=t", b"input", b"");
    r.ph("input checkbox", b" type=checkbox", b"input", "[选项]".as_bytes());
    r.ph("input radio", b" type=\"radio\"", b"input", "[选项]".as_bytes());

    /* ---- 媒体/内嵌占位 ------------------------------------------------ */
    r.ph("iframe placeholder", b" src=\"https://x\"", b"iframe", "[内嵌内容]".as_bytes());
    r.ph("video placeholder", b" src=\"a.mp4\"", b"video", "[视频]".as_bytes());
    r.ph("audio placeholder", b" src=\"a.mp3\"", b"audio", "[音频]".as_bytes());

    /* ---- 布尔属性读取 ------------------------------------------------- */
    let has = html_tag::has_attr;
    if !has(b" id=x hidden", b"hidden") { r.checks += 1; r.fails += 1; println!("FAIL has_attr hidden"); } else { r.checks += 1; }
    if !has(b" HIDDEN", b"hidden") { r.checks += 1; r.fails += 1; println!("FAIL has_attr case"); } else { r.checks += 1; }
    if !has(b" open hidden", b"open") { r.checks += 1; r.fails += 1; println!("FAIL has_attr open"); } else { r.checks += 1; }
    if has(b" data-hidden", b"hidden") { r.checks += 1; r.fails += 1; println!("FAIL has_attr data-hidden"); } else { r.checks += 1; }
    if has(b" aria-hidden=\"true\"", b"hidden") { r.checks += 1; r.fails += 1; println!("FAIL has_attr aria-hidden"); } else { r.checks += 1; }
    if !has(b" aria-hidden=\"true\"", b"aria-hidden") { r.checks += 1; r.fails += 1; println!("FAIL has_attr aria-hidden name"); } else { r.checks += 1; }

    /* ---- 别的标签不留占位 --------------------------------------------- */
    r.ph("span leaves nothing", b" class=x", b"span", b"");
    r.ph("br leaves nothing", b"", b"br", b"");

    /* ---- 页内锚点：《a href="#x"> 滚动到哪个 id ------------------------ */
    r.anchor("h2 id", b"h2", b" id=\"part2\"", Some(b"part2"));
    r.anchor("a name", b"a", b" name=\"top\"", Some(b"top"));
    r.anchor("a id wins over name", b"a", b" id=\"x\" name=\"y\"", Some(b"x"));
    r.anchor("attr name case", b"h3", b" ID=Intro", Some(b"Intro"));
    r.anchor("id entity decoded", b"div", b" id=\"C&amp;J\"", Some(b"C&J"));
    r.anchor("id with space rejected", b"div", b" id=\"two words\"", None);
    r.anchor("empty id rejected", b"div", b" id=\"\"", None);
    r.anchor("name only counts on a", b"meta", b" name=\"keywords\"", None);
    r.anchor("a without anchor", b"a", b" href=\"/x\"", None);
    r.anchor("forty bytes fit", b"div", format!(" id=\"{}\"", "a".repeat(40)).as_bytes(),
             Some("a".repeat(40).as_bytes()));
    r.anchor("forty-one refused", b"div", format!(" id=\"{}\"", "a".repeat(41)).as_bytes(), None);

    /* ---- <base href>：相对链接的根 ------------------------------------- */
    r.base("head base", b"<head><base href=\"/deep/sub/\"></head>", Some(b"/deep/sub/"));
    r.base("absolute base", b"<BASE HREF=\"http://h/x/\">", Some(b"http://h/x/"));
    r.base("single quotes", b"<base href='/s/'>", Some(b"/s/"));
    r.base("attribute order", b"<base target=_blank href=\"/t/\">", Some(b"/t/"));
    r.base("entity decoded", b"<base href=\"/a?x=1&amp;y=2\">", Some(b"/a?x=1&y=2"));
    r.base("relative base kept", b"<base href=\"sub/\">", Some(b"sub/"));
    r.base("basefont is not base", b"<basefont href=\"/no\">", None);
    r.base("baseline is not base", b"<baseline href=\"/no\">", None);
    r.base("no href means no base", b"<base target=_self>", None);
    r.base("first base wins", b"<base href=\"/one/\"><base href=\"/two/\">", Some(b"/one/"));
    r.base("targetless base skipped",
           b"<base target=_blank><base href=\"/real/\">", Some(b"/real/"));
    r.base("inside a comment", b"<!-- <base href=\"/fake/\"> --><base href=\"/ok/\">",
           Some(b"/ok/"));
    r.base("inside a script", b"<script>var s='<base href=\"/fake/\">';</script><base href=\"/ok2/\">",
           Some(b"/ok2/"));
    r.base("unclosed comment eats the rest",
           b"<!-- <base href=\"/fake/\"> <base href=\"/also/\">", None);
    r.base("no base at all", b"<html><body><a href=\"a.html\">x</a></body></html>", None);
    r.base("base in body still counts", b"<body><base href=\"/b/\"><p>x</p>", Some(b"/b/"));
    /* 缓冲装不下就不认：截断的相对根会把链接指到另一个目录。 */
    {
        let mut big = Vec::new();
        big.extend_from_slice(b"<base href=\"/");
        big.extend_from_slice("a".repeat(600).as_bytes());
        big.extend_from_slice(b"\">");
        let mut buf = [0u8; 64];
        r.num("overlong base refused",
              html_tag::base_href(&big, &mut buf) as usize, 0);
    }

    /* 注释：里面的标签和文字都不属于页面。只找最近的 '>' 的扫描器会在
     * `<!-- <p>旧</p> -->` 的第一个标签处把注释切断，被注释掉的内容就成了
     * 可见正文；`base_href` 早就跳过注释，绘制这一路没有。 */
    comment_case(&mut r, "plain comment", b"<!-- plain --><p>x", Some(b"<!-- plain -->"));
    comment_case(&mut r, "comment with markup",
                 b"<!-- <p>hidden</p> --><p>x", Some(b"<!-- <p>hidden</p> -->"));
    comment_case(&mut r, "comment with '>' inside",
                 b"<!-- a > b --><p>x", Some(b"<!-- a > b -->"));
    comment_case(&mut r, "empty comment abbreviation", b"<!--><p>x", Some(b"<!-->"));
    comment_case(&mut r, "dash comment abbreviation", b"<!---><p>x", Some(b"<!--->"));
    comment_case(&mut r, "unclosed comment", b"<!-- <p>x", None);
    comment_case(&mut r, "bare opener", b"<!--", None);
    comment_case(&mut r, "not a comment", b"<!- x --><p>x", None);
    comment_case(&mut r, "at is past end", b"<p>", None);

    /* script/style/title 的收尾必须是同一个元素名：以前三个名字谁都算，
     * `<script>` 里出现 "</style>" 就把脚本切一半、剩下的代码当正文画出来。 */
    raw_case(&mut r, "script body and tail",
             b"<script>var a=1;</script><p>x</p>", 8, b"script",
             Some((b"var a=1;", b"<p>x</p>")));
    raw_case(&mut r, "style close inside script is text",
             b"<script>var s=\"</style>\";</script><p>x", 8, b"script",
             Some((b"var s=\"</style>\";", b"<p>x")));
    raw_case(&mut r, "script close inside style is text",
             b"<style>a{content:\"</script>\"}</style><p>x", 7, b"style",
             Some((b"a{content:\"</script>\"}", b"<p>x")));
    raw_case(&mut r, "longer name is not a close",
             b"<script>x</scriptx>y</script><p>z", 8, b"script",
             Some((b"x</scriptx>y", b"<p>z")));
    raw_case(&mut r, "close tag with space before >",
             b"<script>x</SCRIPT ><p>y", 8, b"script",
             Some((b"x", b"<p>y")));
    raw_case(&mut r, "no close tag",
             b"<script>var a=1;", 8, b"script", None);
    raw_case(&mut r, "close without > ends the document",
             b"<script>x</script", 8, b"script", Some((b"x", b"")));
    raw_case(&mut r, "empty body",
             b"<script></script><p>x", 8, b"script", Some((b"", b"<p>x")));
    raw_case(&mut r, "title uses its own close",
             b"<title>A</title><p>x", 7, b"title",
             Some((b"A", b"<p>x")));
    raw_case(&mut r, "from past end", b"<script></script>", 17, b"script", None);

    println!(
        "browser-tag-selftest: {} checks, {} failures",
        r.checks, r.fails
    );
    if r.fails != 0 {
        std::process::exit(1);
    }
}
