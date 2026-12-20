//! 宿主机用例：`visibility` 的取值解析。
//!
//! `visibility: hidden` 和 `display: none` 不是一回事：前者**占位**、只是不画
//! 字（提示层、`skip-link`、占位标签都用它），后者连位置都没有。以前浏览器
//! 把 `visibility` 当成不认识的属性整条丢掉，用它的页面就把本该藏起来的字
//! 画在正文里。
//!
//! 取值判定放在 `apps/src/html_css_decl.rs::visibility_value()`：
//! `Some(true)` = 不画、`Some(false)` = 显示、`None` = 不是这个属性认得的词
//! （`inherit` / `initial` / 拼错的值），调用方遇到 `None` 必须保持原判定。
//!
//! 编译方式见 scripts/browser-visibility-selftest.sh。

#[path = "../apps/src/html_css_decl.rs"]
mod html_css_decl;

use html_css_decl::visibility_value;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 一条声明值期望落成的结果。
    fn vis(&mut self, val: &str, want: Option<bool>) {
        self.checks += 1;
        let got = visibility_value(val.as_bytes());
        if got != want {
            self.fails += 1;
            println!("FAIL visibility_value({:?}): want {:?}, got {:?}", val, want, got);
        }
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- 1. 三个认得的词 ---- */
    r.vis("hidden", Some(true));
    r.vis("collapse", Some(true));
    r.vis("visible", Some(false));

    /* ---- 2. 大小写、前后空白、`!important` ---- */
    r.vis("HIDDEN", Some(true));
    r.vis("Hidden", Some(true));
    r.vis("VISIBLE", Some(false));
    r.vis("  hidden  ", Some(true));
    r.vis("\tvisible\r\n", Some(false));
    r.vis("hidden !important", Some(true));
    r.vis("visible ! IMPORTANT", Some(false));
    r.vis("collapse!important", Some(true));

    /* ---- 3. 不认得的词必须返回 None ----
     * 返回 `Some(false)` 会把祖先继承下来的隐藏状态清掉：一个写了
     * `visibility: inherit` 的元素于是从本该隐藏的块里露出来。 */
    r.vis("inherit", None);
    r.vis("initial", None);
    r.vis("unset", None);
    r.vis("revert", None);
    r.vis("", None);
    r.vis("   ", None);
    r.vis("hid den", None);

    /* ---- 4. 词边界：不能用子串判定 ---- */
    r.vis("xhidden", None);
    r.vis("hidden-x", None);
    r.vis("invisible", None);
    r.vis("vis-hidden", None);
    r.vis("collapsed", None);
    r.vis("visible-x", None);
    r.vis("none", None);

    println!("html_css_decl(visibility): {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
