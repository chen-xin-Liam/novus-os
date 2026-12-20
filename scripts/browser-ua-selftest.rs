//! 宿主机用例：HTML 标签自带的强调位（`apps/src/html_ua.rs`，浏览器
//! `effective_style()` 用的同一份代码）。
//!
//! 浏览器没有缺省样式表：样式只有作者 CSS 和内联 `style=""` 两路，`<b>`
//! `<strong>` `<h1>`..`<h6>` `<th>` `<u>` 于是和正文一模一样。这些断言把
//! 「哪些标签算粗体、哪些算下划线、名字怎么匹配、哪些看着像但不是」钉住，
//! 其中最容易错的是 `h7` / `h0` / `u2` / `thx` 这种差一个字符的邻居。
//!
//! 编译方式见 scripts/browser-ua-selftest.sh。

#[path = "../apps/src/html_ua.rs"]
mod html_ua;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn one(&mut self, name: &str, want: u8) {
        self.checks += 1;
        let got = html_ua::flags(name.as_bytes());
        if got != want {
            self.fails += 1;
            println!(
                "  FAIL {:?}: got {} want {}",
                name, got, want
            );
        }
    }
}

fn main() {
    let mut r = Runner::new();
    const B: u8 = html_ua::BOLD;
    const U: u8 = html_ua::UNDERLINE;
    const S: u8 = html_ua::STRIKE;
    const I: u8 = html_ua::ITALIC;
    const P: u8 = html_ua::SUP;
    const S2: u8 = html_ua::SUB;
    const M: u8 = html_ua::MARK;
    const G: u8 = html_ua::BIG;

    /* 粗体：语义标签就该粗。 */
    r.one("b", B);
    r.one("strong", B);
    r.one("th", B);
    r.one("dt", B);

    /* 六个标题级别都要粗，一个都不能漏。前两级另带 2 倍字号：字模只有一套
     * 5x7 小字，光加粗会把笔画糊在一起（真实截图里 `<h2>` 比正文更难点），
     * 放大才是缺省样式表里标题的本意。三级往下只加粗，分级因此还分得开。 */
    r.one("h1", B | G);
    r.one("h2", B | G);
    r.one("h3", B);
    r.one("h4", B);
    r.one("h5", B);
    r.one("h6", B);
    r.one("H1", B | G);
    r.one("H2", B | G);

    /* 大小写：HTML 标签名不区分大小写。 */
    r.one("B", B);
    r.one("Strong", B);
    r.one("H3", B);
    r.one("TH", B);

    /* 下划线：`<u>` 和 `<ins>`。 */
    r.one("u", U);
    r.one("ins", U);
    r.one("U", U);

    /* 删除线：`<del>` 语义上「删掉的内容」、`<s>`「不再正确」、`<strike>`
     * 历史写法。三个都要穿过字腰，而不是画在字底下（那是下划线）。 */
    r.one("del", S);
    r.one("s", S);
    r.one("strike", S);
    r.one("DEL", S);
    r.one("S", S);

    /* 斜体：`<i>` 与 `<em>` 是语义上的强调，`<cite>`（作品名）、`<var>`
     * （变量）、`<dfn>`（术语）在缺省样式表里也是斜体。 */
    r.one("i", I);
    r.one("em", I);
    r.one("cite", I);
    r.one("var", I);
    r.one("dfn", I);
    r.one("I", I);
    r.one("EM", I);
    r.one("Cite", I);

    /* 上下标：脚注编号、幂次、化学式。`<sup>` 抬基线、`<sub>` 压基线，
     * 两者不能混成一个位，否则 `H2O` 的 2 会往上跑。 */
    r.one("sup", P);
    r.one("sub", S2);
    r.one("SUP", P);
    r.one("Sub", S2);

    /* 荧光笔：`<mark>` 要一段底色，否则「命中词」和正文没有区别。 */
    r.one("mark", M);
    r.one("MARK", M);

    /* 邻居：差一个字符的都不是。 */
    r.one("h7", 0);
    r.one("h0", 0);
    r.one("h", 0);
    r.one("hh", 0);
    r.one("u2", 0);
    r.one("thx", 0);
    r.one("ins2", 0);
    r.one("del2", 0);
    r.one("s2", 0);
    r.one("strik", 0);
    r.one("ii", 0);
    r.one("emm", 0);
    r.one("cites", 0);
    r.one("vary", 0);
    r.one("dfnx", 0);

    /* 上下标的近邻：`supper`/`subs` 是别的词，`marquee` 是滚动字幕，
     * `<mark>` 的底色不该糊到它上面。 */
    r.one("supper", 0);
    r.one("subs", 0);
    r.one("su", 0);
    r.one("sb", 0);
    r.one("marker", 0);
    r.one("marquee", 0);

    /* 普通标签、空标签、以及「看着强调其实不是」的。 */
    r.one("p", 0);
    r.one("div", 0);
    r.one("span", 0);
    r.one("", 0);
    r.one("abbr", 0);

    println!(
        "html-ua: {} checks, {} failures",
        r.checks, r.fails
    );
    if r.fails != 0 {
        std::process::exit(1);
    }
}