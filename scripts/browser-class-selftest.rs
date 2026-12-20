//! 宿主机用例：`class` 属性里的类名匹配（多类名支持）。
//!
//! `class="btn btn-primary"` 里的元素同时属于 `.btn` 和 `.btn-primary`。
//! 浏览器以前拿整个属性串去和选择器里的单个名字比**整串相等**，于是只要
//! 元素写了两个类名，它谁也匹配不上——真实页面里几乎每个元素都挂着一串
//! 工具类（Bootstrap / Tailwind），这批样式整批失效。
//!
//! 判定逻辑放在 `apps/src/html_css_decl.rs::class_has()`：按 CSS 空白切分，
//! **整词**相等才算命中（`btn-primary` 不能命中 `.btn`）。
//!
//! 编译方式见 scripts/browser-class-selftest.sh。

#[path = "../apps/src/html_css_decl.rs"]
mod html_css_decl;

use html_css_decl::class_has;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// `attr` 里找 `name`，期望 `want`。
    fn has(&mut self, attr: &str, name: &str, want: bool) {
        self.checks += 1;
        let got = class_has(attr.as_bytes(), name.as_bytes());
        if got != want {
            self.fails += 1;
            println!("FAIL class_has({:?}, {:?}): want {}, got {}", attr, name, want, got);
        }
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- 1. 单个类名：这就是以前唯一能工作的情形，不能改坏 ---- */
    r.has("btn", "btn", true);
    r.has("card", "card", true);
    r.has("nav-item", "nav-item", true);
    r.has("col-md-6", "col-md-6", true);
    r.has("grid_2", "grid_2", true);

    /* ---- 2. 多个类名：本批修复的核心 ---- */
    r.has("btn btn-primary", "btn", true);
    r.has("btn btn-primary", "btn-primary", true);
    r.has("btn btn-primary", "primary", false);
    r.has("btn btn-primary", "btn-primar", false);
    r.has("btn btn-primary", "btn-primary-x", false);
    r.has("a b c", "c", true);
    r.has("a b c", "b", true);
    r.has("a b c", "a", true);
    r.has("a b c", "d", false);

    /* ---- 3. 整词相等，不能用子串 ---- */
    r.has("btn-primary", "btn", false);
    r.has("btn-primary", "primary", false);
    r.has("nav-item", "nav", false);
    r.has("wide-2", "wide", false);
    r.has("btn", "btnx", false);
    r.has("btnx", "btn", false);

    /* ---- 4. 空白：首尾、连续、制表/换行/回车/换页都算分隔符 ---- */
    r.has("  card  ", "card", true);
    r.has("card   wide", "wide", true);
    r.has("\tcard", "card", true);
    r.has("card\nwide", "wide", true);
    r.has("card\r\nwide", "wide", true);
    r.has("a\tb\nc\rd\u{0c}e", "e", true);
    r.has("a\tb\nc\rd\u{0c}e", "c", true);
    r.has(" a \n b ", "b", true);

    /* ---- 5. 空属性 / 空名字 / 纯空白 ---- */
    r.has("", "card", false);
    r.has("   ", "card", false);
    r.has("\t\n ", "card", false);
    r.has("card", "", false);
    r.has("", "", false);
    r.has("a b", "", false);

    /* ---- 6. 大小写：与浏览器既有行为保持一致（见 class_has 注释） ---- */
    r.has("Card", "card", true);
    r.has("card", "CARD", true);
    r.has("BTN btn-Primary", "btn-primary", true);

    /* ---- 7. 超长工具类串：尾巴上的类名也要能命中 ----
     * 真实页面（Tailwind 风格）一条 class 动辄一百多字节，开元素缓冲
     * 已经是 128 字节；这里直接喂 200+ 字节验证扫描不会在中途停住。 */
    r.has(
        "flex items-center justify-between px-4 py-2 bg-white text-sm font-medium shadow-sm rounded-md ring-1 ring-black/5 hover:bg-gray-50 focus:outline-none",
        "focus:outline-none",
        true,
    );
    r.has(
        "flex items-center justify-between px-4 py-2 bg-white text-sm font-medium shadow-sm rounded-md ring-1 ring-black/5 hover:bg-gray-50 focus:outline-none",
        "items-center",
        true,
    );
    r.has(
        "flex items-center justify-between px-4 py-2 bg-white text-sm font-medium shadow-sm rounded-md ring-1 ring-black/5 hover:bg-gray-50 focus:outline-none",
        "outline-none",
        false,
    );

    /* ---- 8. 重复类名与末尾无空白 ---- */
    r.has("x x", "x", true);
    r.has("x y", "y", true);

    println!("html_css_decl(class): {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
