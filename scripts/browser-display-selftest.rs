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

#[path = "../apps/src/html_css_decl.rs"]
mod html_css_decl;

use html_css_decl::{display_none, display_value, is_none_value, split_decl};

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

    println!("html_css_decl: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
