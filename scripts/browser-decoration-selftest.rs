//! 宿主机用例：`text-decoration` 的取值解析。
//!
//! 过去这条声明只认两个正向词：见到 `underline` 就置下划线、见到
//! `line-through` 就置删除线，别的值（包括 `none`）什么都不做。配合层叠里的
//! `st.underline |=`，结果是「线只能加、不能去」：`a { text-decoration:
//! underline }` 加上 `.plain { text-decoration: none }` 后链接照样带下划线，
//! `<u style="text-decoration:none">` 也去不掉。导航条、按钮式链接都用这个
//! 写法，页面上就是一行行多余的横线。
//!
//! 现在解析结果表示**最终状态**（有没有下划线、有没有删除线），调用方拿它
//! 直接赋值，`none` 自然就能取消外层的线。判定放在
//! `apps/src/html_css_decl.rs::decoration()`，这里直接驱动那份代码。
//!
//! 编译方式见 scripts/browser-decoration-selftest.sh。

#[path = "../apps/src/html_css_decl.rs"]
mod html_css_decl;

use html_css_decl::decoration;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 一条声明值期望落成 (下划线, 删除线)。
    fn deco(&mut self, val: &str, want: (bool, bool)) {
        self.checks += 1;
        let got = decoration(val.as_bytes());
        if got != want {
            self.fails += 1;
            println!("FAIL decoration({:?}): want {:?}, got {:?}", val, want, got);
        }
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- 1. 单个词 ---- */
    r.deco("underline", (true, false));
    r.deco("line-through", (false, true));
    r.deco("none", (false, false));
    r.deco("overline", (false, false));
    r.deco("blink", (false, false));
    r.deco("", (false, false));

    /* ---- 2. 大小写、空白、!important ---- */
    r.deco("UNDERLINE", (true, false));
    r.deco("Line-Through", (false, true));
    r.deco("  none  ", (false, false));
    r.deco("\tunderline\r\n", (true, false));
    r.deco("underline !important", (true, false));
    r.deco("none ! IMPORTANT", (false, false));
    r.deco("line-through!important", (false, true));

    /* ---- 3. 多个词 ---- */
    r.deco("underline line-through", (true, true));
    r.deco("line-through underline", (true, true));
    r.deco("underline   overline", (true, false));
    r.deco("none underline", (false, false));
    r.deco("underline none", (false, false));

    /* ---- 4. 词边界：不能用子串判定 ---- */
    r.deco("no-underline", (false, false));
    r.deco("underlines", (false, false));
    r.deco("xunderline", (false, false));
    r.deco("line-throughs", (false, false));
    r.deco("nonexistent", (false, false));
    /* `overline` 里没有 `line-through`，但 `line` 与 `through` 分开写也不算。 */
    r.deco("line through", (false, false));

    /* ---- 5. 值里带引号 / 括号这类噪声不改变结论 ---- */
    r.deco("underline /* x */", (true, false));

    println!("html_css_decl(decoration): {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
