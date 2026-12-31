//! 宿主机用例：CSS 声明拆分与 `display: none` 判定。
//!
//! 浏览器此前完全不认 `display`，`display: none` 的块被当普通段落画进正文
//! （导航菜单、弹窗、给手机准备的另一套正文都会重复出现）。落地时分派逻辑
//! 留在 `browser.rs` 的 `apply_decl()`，但「一条声明怎么拆」和「display 的
//! 值是不是 none」抽到了 `apps/src/html_css_decl.rs`，这里直接驱动那份代码。
//!
//! 断言分三组：
//!   1. `split_decl()`：冒号两侧空白、没有冒号、空属性名、值里带冒号
//!      （`background: url(http://h/a.png)` 的第二个冒号不能当分隔符用）。
//!   2. `is_none_value()`：大小写、前后空白、尾部 `!important`，以及必须
//!      被拒绝的近邻（`nonexistent`、`block`、`inline-block`、空值）。
//!   3. `display_none()`：一整串声明里只有 `display` 属性命中；`background:
//!      none`、注释掉的 `display`、`visibility: hidden` 都不算。
//!
//! 编译方式见 scripts/browser-display-selftest.sh。

#[path = "../apps/src/html_align.rs"]
mod html_align;
#[path = "../apps/src/html_color.rs"]
mod html_color;
#[path = "../apps/src/html_css_color.rs"]
mod html_css_color;
#[path = "../apps/src/html_css_decl.rs"]
mod html_css_decl;

use html_css_decl::{display_none, display_value, is_bold, is_italic, is_none_value,
                    split_decl, strip_comments_in_place, value};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn ok(&mut self, what: &str, cond: bool) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("FAIL {}", what);
        }
    }

    /* 注释摘除：把 src 拷进一块缓冲区就地压，再比字符串。 */
    fn strip(&mut self, src: &str, want: &str) {
        self.checks += 1;
        let mut buf = [0u8; 256];
        let n = src.len().min(buf.len());
        buf[..n].copy_from_slice(&src.as_bytes()[..n]);
        let kept = strip_comments_in_place(&mut buf[..n]);
        let got = core::str::from_utf8(&buf[..kept]).unwrap_or("<bytes>");
        if got != want {
            self.fails += 1;
            println!("FAIL strip {:?}: want {:?}, got {:?}", src, want, got);
        }
    }

    /* 摘掉注释之后，块里那条声明还在不在（浏览器随即按 ';' 切 + split_decl）。 */
    fn block_has(&mut self, css: &str, prop: &str, val: &str) {
        self.checks += 1;
        let mut buf = [0u8; 256];
        let n = css.len().min(buf.len());
        buf[..n].copy_from_slice(&css.as_bytes()[..n]);
        let kept = strip_comments_in_place(&mut buf[..n]);
        let body = match buf[..kept].iter().position(|c| *c == b'{') {
            /* 声明体到 `}` 为止（`}` 也被摘注释的逻辑保留着）。 */
            Some(o) => match buf[..kept].iter().rposition(|c| *c == b'}') {
                Some(c) if c > o => &buf[o + 1..c],
                _ => &buf[o + 1..kept],
            },
            None => &buf[..0],
        };
        let want_prop = prop.as_bytes();
        let want_val = val.as_bytes();
        let mut found = false;
        for decl in body.split(|c| *c == b';') {
            if let Some((p, v)) = split_decl(decl) {
                if p.eq_ignore_ascii_case(want_prop) && v.eq_ignore_ascii_case(want_val) {
                    found = true;
                }
            }
        }
        if !found {
            self.fails += 1;
            println!("FAIL block_has {:?}: no {}:{}", css, prop, val);
        }
    }

    fn split(&mut self, decl: &str, want: Option<(&str, &str)>) {
        self.checks += 1;
        let got = split_decl(decl.as_bytes());
        let got_s = got.map(|(p, v)| {
            (
                core::str::from_utf8(p).unwrap_or("<bytes>"),
                core::str::from_utf8(v).unwrap_or("<bytes>"),
            )
        });
        if got_s != want {
            self.fails += 1;
            println!("FAIL split {:?}: want {:?}, got {:?}", decl, want, got_s);
        }
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- 1. split_decl ---- */
    r.split("color: red", Some(("color", "red")));
    r.split("display : none", Some(("display", "none")));
    r.split("\tfont-weight\t:\tbold\t", Some(("font-weight", "bold")));
    r.split("display:none;", Some(("display", "none;")));
    r.split("background: url(http://h/a.png)", Some(("background", "url(http://h/a.png)")));
    r.split("display", None);
    r.split(": none", None);
    r.split("", None);
    r.split("   ", None);
    /* 空值要原样交出去（`color:` 是空值而不是没有冒号）。 */
    r.split("color:", Some(("color", "")));

    /* ---- 2. is_none_value ---- */
    r.ok("none", is_none_value(b"none"));
    r.ok("NONE", is_none_value(b"NONE"));
    r.ok("none padded", is_none_value(b"  none\t\r\n"));
    r.ok("none important", is_none_value(b"none !important"));
    r.ok("none IMPORTANT", is_none_value(b"none ! IMPORTANT"));
    r.ok("block", !is_none_value(b"block"));
    r.ok("inline-block", !is_none_value(b"inline-block"));
    r.ok("nonexistent", !is_none_value(b"nonexistent"));
    r.ok("none!important typo", !is_none_value(b"none !importantly"));
    r.ok("empty", !is_none_value(b""));
    r.ok("hidden-not-none", !is_none_value(b"hidden"));

    /* ---- 3. display_none ---- */
    r.ok("single", display_none(b"display:none"));
    r.ok("with siblings", display_none(b"color:red; display: none; font-weight:bold"));
    r.ok("spaces", display_none(b"  DISPLAY  :  None  "));
    r.ok("important", display_none(b"display:none !important"));
    r.ok("bg none is not display", !display_none(b"background:none"));
    r.ok("no display", !display_none(b"color:red;font-weight:bold"));
    r.ok("visibility hidden", !display_none(b"visibility:hidden"));
    r.ok("block", !display_none(b"display:block"));
    r.ok("empty", !display_none(b""));
    r.ok("display without colon", !display_none(b"display none"));
    /* `none` 出现在别的属性值里不是声明：按 `;` 切分之后这一整条是
     * `background:url(...)`，属性名不是 display。 */
    r.ok("display:none inside url", !display_none(b"background:url(display:none)"));

    /* ---- 4. display_value：层叠里后面的声明赢 ----
     * 「见到 none 就算隐藏」会把作者显式改回来的块一起吞掉，所以同一串声明
     * 里 `display` 出现多次时，结果必须是最后一条。 */
    r.ok("value none", display_value(b"display:none") == Some(true));
    r.ok("value block", display_value(b"display:block") == Some(false));
    r.ok("value absent", display_value(b"color:red;font-weight:bold").is_none());
    r.ok("value empty", display_value(b"").is_none());
    r.ok("value important", display_value(b"color:red; DISPLAY : NONE !important ;") == Some(true));
    r.ok("last wins: none then block", display_value(b"display:none; display:block") == Some(false));
    r.ok("last wins: block then none", display_value(b"display:block; display:none") == Some(true));
    r.ok("last wins hides nothing", !display_none(b"display:none;display:block"));
    r.ok("last wins hides", display_none(b"display:block;display:none"));
    r.ok("bg none then display block",
          display_value(b"background:none;display:block") == Some(false));

    /* ---- 5. strip_comments_in_place：`/* … */` 不再留在声明里 ----
     *
     * 注释以前只在规则之间被跳过，进了 `{ … }` 就按 `;` 硬切，于是注释跟着
     * 后面那条声明一起变成一个属性名匹配不上的声明被整条丢掉；注释里带 `}`
     * 还会让块提前结束。这里既测「注释被摘掉」，也测「摘掉之后真能切出那条
     * 声明」——后者才是页面上亏掉一个 `text-align` 的那一步。 */
    r.strip("a/*x*/b", "ab");
    r.strip("/* lead */color:red", "color:red");
    r.strip("a*b", "a*b");                 /* 不是注释 */
    r.strip("a/b", "a/b");                 /* 不是注释 */
    r.strip("a/*x*/", "a");
    r.strip("a/*b", "a");                 /* 未闭合：吃到文本尾 */
    r.strip("/*", "");
    r.strip("p{color:red;/* } */font-weight:bold}", "p{color:red;font-weight:bold}");
    r.strip(".a{/* 圆角; 阴影 */text-align:center}", ".a{text-align:center}");
    r.strip("div/*c*/.a{color:red}", "div.a{color:red}");
    r.strip("/* a *//* b */x", "x");
    r.strip("", "");

    /* 整块模拟浏览器的那一步：摘注释 → 按 ';' 切 → split_decl，确认
     * `font-weight` / `text-align` 这两条声明真的还在。 */
    r.block_has("p{color:red;/* } note */font-weight:bold}", "font-weight", "bold");
    r.block_has(".a{/* 说明 */text-align:center}", "text-align", "center");
    r.block_has(".b{color:red;/* a; b */display:none}", "display", "none");

    /* ---- 6. `!important`：右值统一剥掉再解析 ----
     *
     * 以前只有 display / visibility / text-decoration 三条会剥，其余属性拿
     * `split_decl()` 的整串值去比：`color: red !important` 在 `parse_color()`
     * 里认不出颜色名，`text-align: center !important` 在 `of_value()` 里落进
     * UNSET，`font-weight: bold !important` 两串比较都不相等——整条声明被静默
     * 丢掉，页面按继承值画。这里既钉剥法本身（`value()`），也钉它接上颜色、
     * 对齐、字重三条解析之后的结果。 */
    r.ok("value strips important", value(b"red !important") == b"red");
    r.ok("value strips padded", value(b"  red  !IMPORTANT  ") == b"red");
    r.ok("value strips no space", value(b"bold!important") == b"bold");
    r.ok("value plain passthrough", value(b"red") == b"red");
    r.ok("value bang space", value(b"red ! important") == b"red");
    r.ok("value keeps typo", value(b"red !importantx") == b"red !importantx");
    r.ok("value keeps url bang", value(b"url(a!important)") == b"url(a!important)");
    r.ok("value lone important", value(b"!important") == b"");
    r.ok("value empty", value(b"") == b"");

    r.ok("bold", is_bold(b"bold"));
    r.ok("bold important", is_bold(b"bold !important"));
    r.ok("bolder IMPORTANT", is_bold(b"BOLDER !IMPORTANT"));
    r.ok("700 important", is_bold(b"700 !important"));
    r.ok("normal not bold", !is_bold(b"normal"));
    r.ok("500 important not bold", !is_bold(b"500 !important"));
    r.ok("boldx not bold", !is_bold(b"boldx"));
    r.ok("empty not bold", !is_bold(b""));

    r.ok("italic important", is_italic(b"italic !important"));
    r.ok("oblique", is_italic(b"oblique"));
    r.ok("normal not italic", !is_italic(b"normal"));
    r.ok("italics not italic", !is_italic(b"italics"));

    /* 颜色：带 `!important` 的值经 `value()` 之后必须还能解析出来。 */
    r.ok("color red important", html_css_color::parse(value(b"red !important")) == Some(0xFF0000));
    r.ok("color hex important", html_css_color::parse(value(b"#3366ff !important")) == Some(0x3366FF));
    r.ok("color rgb important", html_css_color::parse(value(b"rgb(1,2,3) !important")) == Some(0x010203));
    r.ok("color raw important refused",
          html_css_color::parse(b"red !important").is_none());
    r.ok("align center important",
          html_align::of_value(value(b"center !important")) == html_align::CENTER);
    r.ok("align justify important",
          html_align::of_value(value(b"justify!important")) == html_align::JUSTIFY);
    r.ok("align raw important unset",
          html_align::of_value(b"center !important") == html_align::UNSET);

    /* ---- 现代网站补充：根选择器 / 字号抬升 / sr-only 裁剪隐藏 ---- */
    r.ok("root :root", html_css_decl::root_selector(b":root"));
    r.ok("root html", html_css_decl::root_selector(b"html"));
    r.ok("root html.dark", html_css_decl::root_selector(b"html.dark"));
    r.ok("root not .dark", !html_css_decl::root_selector(b".dark"));
    r.ok("root not body", !html_css_decl::root_selector(b"body"));
    r.ok("font 16px normal", html_css_decl::font_size_big(b"16px") == Some(false));
    r.ok("font 24px big", html_css_decl::font_size_big(b"24px") == Some(true));
    r.ok("font 1.5rem big", html_css_decl::font_size_big(b"1.5rem") == Some(true));
    r.ok("font 2em big", html_css_decl::font_size_big(b"2em") == Some(true));
    r.ok("font 1.25rem normal", html_css_decl::font_size_big(b"1.25rem") == Some(false));
    r.ok("font 18pt big", html_css_decl::font_size_big(b"18pt") == Some(true));
    r.ok("font 12pt normal", html_css_decl::font_size_big(b"12pt") == Some(false));
    r.ok("font larger big", html_css_decl::font_size_big(b"larger") == Some(true));
    r.ok("font unknown none", html_css_decl::font_size_big(b"calc(1px + 1vw)") == None);
    r.ok("clip rect zeros hides", html_css_decl::clip_hides(b"rect(0, 0, 0, 0)"));
    r.ok("clip rect px hides", html_css_decl::clip_hides(b"rect(0px 0px 0px 0px)"));
    r.ok("clip rect nonzero no", !html_css_decl::clip_hides(b"rect(0, 0, 2px, 0)"));
    r.ok("clip-path inset 50 hides", html_css_decl::clip_hides(b"inset(50%)"));
    r.ok("clip-path inset 0 no", !html_css_decl::clip_hides(b"inset(0)"));
    let mut ub = [0u8; 64];
    let n = html_css_decl::css_unescape(b"hover\\:bg-blue-500", &mut ub).unwrap_or(0);
    r.ok("unescape colon", &ub[..n] == b"hover:bg-blue-500");
    let n = html_css_decl::css_unescape(b"md\\:flex", &mut ub).unwrap_or(0);
    r.ok("unescape md flex", &ub[..n] == b"md:flex");
    let n = html_css_decl::css_unescape(b"w-1\\/2", &mut ub).unwrap_or(0);
    r.ok("unescape slash", &ub[..n] == b"w-1/2");
    let n = html_css_decl::css_unescape(b"\\32 xl\\:block", &mut ub).unwrap_or(0);
    r.ok("unescape hex space", &ub[..n] == b"2xl:block");
    r.ok("custom prop", html_css_decl::is_custom_prop(b"--brand"));
    r.ok("not custom prop", !html_css_decl::is_custom_prop(b"-brand"));

    println!("html_css_decl: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
