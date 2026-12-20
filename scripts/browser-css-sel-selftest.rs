//! 宿主机用例：选择器能不能进规则表（长度 + 记号数）。
//!
//! `browser.rs::parse_css()` 以前在这里写死 `sel.len() >= 32`，而
//! `CssRule.sel` 早就是 128 字节，于是长度 32 字节及以上的选择器**整条静默
//! 丢弃**：`div.content > ul.list li.item a`（37 字节）、
//! `.nav-item.active > .dropdown-toggle`（35 字节）这类完全正常的后代链写在
//! `<style>` 里等于没写，页面上一个像素都不变，也没有任何日志可看。
//!
//! 判定现在收在 `apps/src/html_css_decl.rs::sel_fits()`：非空、长度不超过
//! `RULE_SEL_MAX`（= `CssRule.sel` 的宽度）、记号数不超过 `RULE_SEL_TOKENS`
//! （= `split_selector` 记号表的深度，超了拆不完会拿祖先去对元素，属于错误
//! 命中而不是「没有样式」）。
//!
//! 编译方式见 scripts/browser-css-sel-selftest.sh。

#[path = "../apps/src/html_css_decl.rs"]
mod html_css_decl;

use html_css_decl::{sel_fits, RULE_SEL_MAX, RULE_SEL_TOKENS};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn fits(&mut self, sel: &str, want: bool) {
        self.checks += 1;
        let got = sel_fits(sel.as_bytes());
        if got != want {
            self.fails += 1;
            println!("FAIL sel_fits({:?}) [len={}]: want {}, got {}",
                     sel, sel.len(), want, got);
        }
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- 1. 既有能工作的短选择器，不能改坏 ---- */
    r.fits("*", true);
    r.fits("p", true);
    r.fits("div", true);
    r.fits(".cls", true);
    r.fits("#main", true);
    r.fits("p.intro", true);
    r.fits("a#top.link", true);
    r.fits("div.a p", true);
    r.fits("div.a > p", true);

    /* ---- 2. 本批修复的核心：32 字节以上不再被丢 ---- */
    r.fits("div.content > ul.list li.item a", true);        /* 37 字节 */
    r.fits(".nav-item.active > .dropdown-toggle", true);    /* 35 字节 */
    r.fits("div.article-body > p.lead span.bold-text", true);
    r.fits(".header .nav ul li a.link-active", true);

    /* ---- 3. 长度边界：31/32/64 都要收，128 收满，129 才丢 ---- */
    let m31 = "a".repeat(31);
    let m32 = "a".repeat(32);
    let m64 = "a".repeat(64);
    let m128 = "a".repeat(RULE_SEL_MAX);
    let m129 = "a".repeat(RULE_SEL_MAX + 1);
    r.fits(&m31, true);
    r.fits(&m32, true);
    r.fits(&m64, true);
    r.fits(&m128, true);
    r.fits(&m129, false);

    /* ---- 4. 记号数边界：16 收，17 丢（拆不完会错误命中） ---- */
    let t16 = vec!["i"; RULE_SEL_TOKENS].join(" ");
    let t17 = vec!["i"; RULE_SEL_TOKENS + 1].join(" ");
    r.fits(&t16, true);
    r.fits(&t17, false);
    /* `>` 也是分隔符：`a > b > ...` 同样计数 */
    let c16 = vec!["i"; RULE_SEL_TOKENS].join(" > ");
    let c17 = vec!["i"; RULE_SEL_TOKENS + 1].join(" > ");
    r.fits(&c16, true);
    r.fits(&c17, false);
    /* 连续空白不能把一个记号数成两个 */
    r.fits("  div.a    >    p.b   ", true);
    r.fits("div.a\t>\np.b", true);

    /* ---- 5. 空与纯分隔符不能占一条规则 ---- */
    r.fits("", false);
    r.fits("   ", false);
    r.fits("\t\n", false);
    r.fits(">", false);
    r.fits(" > > ", false);

    /* ---- 6. 单个超长记号（没有空白）同样按长度判 ---- */
    r.fits(&format!(".{}", "x".repeat(RULE_SEL_MAX - 1)), true);   /* 128 字节 */
    r.fits(&format!(".{}", "x".repeat(RULE_SEL_MAX)), false);      /* 129 字节 */

    println!("html_css_decl(sel_fits): {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
