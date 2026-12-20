//! 宿主机用例：`<ul>` / `<ol>` 的项目符号与编号（`apps/src/html_list.rs`，
//! 浏览器 strip_html 用的同一份代码）。
//!
//! 浏览器没有 DOM：`<ul>` / `<ol>` 以前只是「块级换行」，`<li>` 于是和普通
//! 段落一样，一页列表是一串没有记号的行，有序列表的 `1.` `2.` `3.` 从来没
//! 画出来，嵌套列表被压平。这些断言把「记号是什么、每一层各数各的、关标签
//! 关到同种层、超出栈深不编号、每深一层多缩进两格」五件事钉住。
//!
//! 编译方式见 scripts/browser-list-selftest.sh。

#[path = "../apps/src/html_list.rs"]
mod html_list;

use html_list::Lists;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 把一串标签喂给状态机（`/tag` 是关标签），每个 `<li>` 取一次记号，
    /// 拼起来和一个期望串比较。
    fn run(&mut self, name: &str, ops: &[&str], want: &str) {
        let mut l = Lists::new();
        let mut got = String::new();

        for op in ops {
            if *op == "li" {
                let mut buf = [0u8; 24];
                let n = l.marker(&mut buf);
                got.push_str(core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>"));
                got.push('|');
            } else if let Some(tag) = op.strip_prefix('/') {
                l.tag(tag.as_bytes(), true);
            } else {
                l.tag(op.as_bytes(), false);
            }
        }
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {name}: want {:?}, got {:?}", want, got);
        }
    }

    fn num(&mut self, name: &str, got: usize, want: usize) {
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {name}: want {}, got {}", want, got);
        }
    }

    /// 带属性的标签序列：`"ol start=\"5\""` 是开标签带属性，`"/ol"` 是关
    /// 标签，`"li"` 取一个记号，`"li value=\"7\""` 先作用 `value` 再取记号。
    fn run_attrs(&mut self, name: &str, ops: &[&str], want: &str) {
        let mut l = Lists::new();
        let mut got = String::new();

        for op in ops {
            if *op == "li" {
                let mut buf = [0u8; 24];
                let n = l.marker(&mut buf);
                got.push_str(core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>"));
                got.push('|');
            } else if let Some(rest) = op.strip_prefix("li ") {
                l.item(rest.as_bytes());
                let mut buf = [0u8; 24];
                let n = l.marker(&mut buf);
                got.push_str(core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>"));
                got.push('|');
            } else if let Some(tag) = op.strip_prefix('/') {
                l.tag_attrs(tag.as_bytes(), true, &[]);
            } else if let Some((tag, attrs)) = op.split_once(' ') {
                l.tag_attrs(tag.as_bytes(), false, attrs.as_bytes());
            } else {
                l.tag_attrs(op.as_bytes(), false, &[]);
            }
        }
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {name}: want {:?}, got {:?}", want, got);
        }
    }

    /// 悬挂缩进前缀的字节数（html_list::hang_len）。
    fn hang(&mut self, name: &str, line: &str, want: usize) {
        self.num(name, html_list::hang_len(line.as_bytes()), want);
    }
}

fn main() {
    let mut r = Runner::new();

    /* 1. 两种列表各自的记号。 */
    r.run("ul 两项", &["ul", "li", "li", "/ul"], "- |- |");
    r.run("ol 三项", &["ol", "li", "li", "li", "/ol"], "1. |2. |3. |");

    /* 2. 每一层各数各的：嵌套的 <ol> 从 1 重新数，回到外层接着数。
     *    记号按层缩进两格，所以里层比外层多两个前导空格。 */
    r.run(
        "嵌套 ol 里再开 ol",
        &["ol", "li", "ol", "li", "li", "/ol", "li", "/ol"],
        "1. |  1. |  2. |2. |",
    );
    r.run(
        "ul 里嵌 ol",
        &["ul", "li", "ol", "li", "/ol", "li", "/ul"],
        "- |  1. |- |",
    );
    r.run(
        "三层缩进",
        &["ul", "li", "ol", "li", "ul", "li", "/ul", "/ol", "/ul"],
        "- |  1. |    - |",
    );

    /* 3. 关标签关到同种层：交错的 `</ol>` 把上面的 `<ul>` 一起关掉。 */
    r.run("交错关标签", &["ol", "ul", "/ol", "li"], "|");
    r.run("只关不开的列表", &["/ul", "li", "/ol"], "|");

    /* 4. 裸 <li>（不在任何列表里）不画记号，也不推进任何计数。 */
    r.run("裸 li", &["li", "ul", "li", "/ul", "li"], "|- ||");

    /* 5. 两位数编号：宽度增加时不能丢字节、顺序不能反。 */
    let mut ops: Vec<&str> = vec!["ol"];
    for _ in 0..12 {
        ops.push("li");
    }
    ops.push("/ol");
    r.run("第 12 项", &ops, "1. |2. |3. |4. |5. |6. |7. |8. |9. |10. |11. |12. |");

    /* 6. 标签名大小写不敏感（`<UL>` 是合法的）。 */
    r.run("大写标签", &["UL", "li", "/UL"], "- |");
    r.run("混合大小写", &["Ol", "li", "/oL"], "1. |");

    /* 7. 缩进量就是 (层数-1)*INDENT_STEP 个空格，且不随项目编号的位数变化：
     *    第 10 项的文字起点和第 1 项对齐，靠的是记号本身多出来的数字宽度
     *    而不是缩进。 */
    {
        let mut l = Lists::new();
        l.tag(b"ol", false);
        let mut buf = [0u8; 24];
        for _ in 0..9 {
            l.marker(&mut buf);
        }
        let n = l.marker(&mut buf); /* 第 10 项 */
        let got = core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>");
        r.num("第 10 项无缩进", got.len() - got.trim_start_matches(' ').len(), 0);
        r.num("第 10 项长 4 字节", n, 4);
    }
    {
        let mut l = Lists::new();
        l.tag(b"ul", false);
        l.tag(b"ol", false);
        l.tag(b"ul", false);
        let mut buf = [0u8; 24];
        let n = l.marker(&mut buf);
        let got = core::str::from_utf8(&buf[..n]).unwrap_or("<bytes>");
        r.num("三层 ul 记号长 6", n, 6);
        r.num("三层 ul 缩进 4 格", got.len() - got.trim_start_matches(' ').len(), 4);
    }

    /* 8. 栈深上限：第 9 层不进栈，但已有的记号仍然对；关回去后回到 0。 */
    {
        let mut l = Lists::new();
        for _ in 0..12 {
            l.tag(b"ul", false);
        }
        let mut buf = [0u8; 24];
        r.num("深栈记号长 16", l.marker(&mut buf), 16);
        r.num("深栈深度钳制", l.depth(), html_list::STACK_MAX);
        for _ in 0..12 {
            l.tag(b"ul", true);
        }
        r.num("深栈关完", l.depth(), 0);
        r.num("深栈关完后无记号", l.marker(&mut buf), 0);
    }

    /* 9. 缓冲区装不下时不写出半个记号：宁可没有记号，也不能只留 `1.` 的
     *    前几个字节（那会把编号读成正文的一部分），也不能只留缩进。 */
    {
        let mut l = Lists::new();
        l.tag(b"ul", false);
        let mut buf = [0u8; 1];
        r.num("ul 短缓冲", l.marker(&mut buf), 0);
        let mut l2 = Lists::new();
        l2.tag(b"ol", false);
        let mut buf2 = [0u8; 2];
        r.num("ol 短缓冲", l2.marker(&mut buf2), 0);
        /* 嵌套层：缩进占满缓冲时也不写半个记号。 */
        let mut l3 = Lists::new();
        l3.tag(b"ul", false);
        l3.tag(b"ul", false);
        let mut buf3 = [0u8; 3];
        r.num("嵌套短缓冲不写半个缩进", l3.marker(&mut buf3), 0);
        let mut buf4 = [0u8; 4];
        r.num("嵌套缓冲刚好", l3.marker(&mut buf4), 4);
    }

    /* 10. 悬挂缩进前缀：折行续行要跳过「前导空格 + 记号」那么宽，文字才和
     *     第一行对齐。前缀按字节算，由浏览器换算成像素。 */
    r.hang("顶格正文", "hello", 0);
    r.hang("无序记号", "- alpha", 2);
    r.hang("有序记号", "3. three", 3);
    r.hang("两位数记号", "12. twelve", 4);
    r.hang("一层缩进的记号", "  - inner", 4);
    r.hang("三层缩进的有序记号", "      7. seven", 9);
    r.hang("只有前导空格（pre 缩进）", "    return 1", 4);
    r.hang("横线但不是记号", "-alpha", 0);
    r.hang("数字但不是编号", "2026 plan", 0);
    r.hang("点号后没空格", "1.first", 0);
    r.hang("空行", "", 0);
    r.hang("只有空格", "    ", 4);

    /* 11. `<ol start="N">`：被拆成两段的有序列表要接着数，不是每段从 1
     *     重来（以前 `start` 属性根本没被读，1、2、3 后面接 1、2）。 */
    r.run_attrs("ol start=5", &["ol start=\"5\"", "li", "li", "li", "/ol"],
                "5. |6. |7. |");
    r.run_attrs("ol start 不带引号", &["ol start=7", "li"], "7. |");
    r.run_attrs("ol start 两侧空白", &["ol  start = \"4\" ", "li"], "4. |");
    r.run_attrs("ol start=0", &["ol start=\"0\"", "li", "li"], "0. |1. |");

    /* 12. `start` 非法时不半信半疑：空值、带字母、负数、缺等号，一律当没有
     *     这个属性，编号从 1 开始。 */
    r.run_attrs("start 非数字", &["ol start=\"abc\"", "li"], "1. |");
    r.run_attrs("start 负数", &["ol start=\"-3\"", "li"], "1. |");
    r.run_attrs("start 空值", &["ol start=\"\"", "li"], "1. |");
    r.run_attrs("start 缺等号", &["ol start", "li"], "1. |");
    r.run_attrs("start 数字后缀", &["ol start=\"5x\"", "li"], "1. |");

    /* 13. 属性名要完整：`data-start` / `lastart` 不能被当成 `start`。 */
    r.run_attrs("data-start 不算", &["ol data-start=\"9\"", "li"], "1. |");
    r.run_attrs("lastart 不算", &["ol lastart=\"9\"", "li"], "1. |");

    /* 14. 编号上限：65535 之后不再增长（5 位数记号已经是极限，再宽就把
     *     正文挤出右边界）。 */
    r.run_attrs("start 超上限", &["ol start=\"999999\"", "li", "li"],
                "65535. |65535. |");

    /* 15. `<li value="N">`：单项改号，后面的项接着数；`value` 不是数字就当
     *     没写；不在有序列表里（`<ul>`）也没有任何作用。 */
    r.run_attrs("li value 改号", &["ol", "li", "li value=\"7\"", "li"],
                "1. |7. |8. |");
    r.run_attrs("li value 非法", &["ol", "li", "li value=\"x\"", "li"],
                "1. |2. |3. |");
    r.run_attrs("li value 在 ul 里无效", &["ul", "li value=\"4\"", "li"],
                "- |- |");
    r.run_attrs("嵌套层里的 value", &["ol", "ol", "li value=\"9\""],
                "  9. |");
    r.run_attrs("ul 里嵌 ol start", &["ul", "ol start=\"3\"", "li", "/ol"],
                "  3. |");

    /* 16. 关掉再开一段：`start` 只作用于它自己那一层，外层计数不受影响。 */
    r.run_attrs(
        "两段 ol 各自计数",
        &["ol", "li", "li", "/ol", "ol start=\"10\"", "li", "li", "/ol"],
        "1. |2. |10. |11. |",
    );

    /* 17. `<ol type="a|A|i|I">`：记号的写法。以前 `type` 完全不读，
     *     `<ol type="a">` 和 `<ol>` 画出来一模一样（全是 `1. 2. 3.`），
     *     步骤、条款列表的编号指向是错的。 */
    r.run_attrs("type=a", &["ol type=\"a\"", "li", "li", "li", "/ol"], "a. |b. |c. |");
    r.run_attrs("type=A", &["ol type=\"A\"", "li", "li", "/ol"], "A. |B. |");
    r.run_attrs("type=i", &["ol type=\"i\"", "li", "li", "li", "li", "/ol"],
                "i. |ii. |iii. |iv. |");
    r.run_attrs("type=I", &["ol type=\"I\"", "li", "li", "/ol"], "I. |II. |");

    /* 18. 非法/缺省 type 一律回到十进制，而不是沿用上一个列表的写法。 */
    r.run_attrs("type=1", &["ol type=\"1\"", "li"], "1. |");
    r.run_attrs("type=x", &["ol type=\"x\"", "li"], "1. |");
    r.run_attrs("type=空", &["ol type=\"\"", "li"], "1. |");
    r.run_attrs("没有 type", &["ol", "li"], "1. |");
    r.run_attrs("data-type 不算", &["ol data-type=\"a\"", "li"], "1. |");
    r.run_attrs("type 单引号", &["ol type='i'", "li", "li"], "i. |ii. |");
    /* `type` 只对 `<ol>` 有意义：`<ul>` 仍是 `- `。 */
    r.run_attrs("ul 上的 type 无效", &["ul type=\"i\"", "li"], "- |");

    /* 19. 字母按 26 进制续排（真浏览器 `z` 之后是 `aa`，不是 `@`/`[`），
     *     并且和 `start` 叠加时先取 start 再换算。 */
    r.run_attrs("a 到 z 再到 aa", &["ol type=\"a\" start=\"26\"", "li", "li", "li"],
                "z. |aa. |ab. |");
    r.run_attrs("start 27", &["ol type=\"a\" start=\"27\"", "li"], "aa. |");
    r.run_attrs("A 到 Z 再到 AA", &["ol type=\"A\" start=\"26\"", "li", "li"],
                "Z. |AA. |");
    r.run_attrs("type=a start=0", &["ol type=\"a\" start=\"0\"", "li"], "a. |");

    /* 20. 罗马数字的表头与进位：iv/ix/xl/mcm。 */
    r.run_attrs("罗马 4 与 9", &["ol type=\"i\" start=\"4\"", "li", "li", "li"],
                "iv. |v. |vi. |");
    r.run_attrs("罗马 9 与 10", &["ol type=\"i\" start=\"9\"", "li", "li"],
                "ix. |x. |");
    r.run_attrs("罗马 40 与 90", &["ol type=\"I\" start=\"40\"", "li", "li"],
                "XL. |XLI. |");
    r.run_attrs("罗马 1990", &["ol type=\"I\" start=\"1990\"", "li"],
                "MCMXC. |");
    /* 1..=3999 之外没有罗马写法：退回十进制，不画一个 15 字符宽的假符号。 */
    r.run_attrs("罗马 3999 之后", &["ol type=\"i\" start=\"3999\"", "li", "li"],
                "mmmcmxcix. |4000. |");
    r.run_attrs("罗马 start=0 退回", &["ol type=\"i\" start=\"0\"", "li"], "0. |");

    /* 21. 每一层的写法各管各的：外层的 type 不会被内层的 `<ol>` 继承，
     *     内层的 type 也不会回写外层。 */
    r.run_attrs("ul 里嵌 type=i", &["ul", "ol type=\"i\"", "li", "/ol"],
                "  i. |");
    r.run_attrs("内层覆盖外层", &["ol type=\"i\"", "li", "ol", "li", "/ol", "li"],
                "i. |  1. |ii. |");
    r.run_attrs("type 不跨列表残留",
                &["ol type=\"i\"", "li", "/ol", "ol", "li", "/ol"],
                "i. |1. |");

    /* 22. 悬挂缩进也要认得字母/罗马记号，否则 `a. ` 开头的项折行后回到第
     *     0 列，和列表外面的正文混在一起；反过来 `Mr.` `civil.` 这类正文
     *     不能被当成记号。 */
    r.hang("字母记号", "a. alpha", 3);
    r.hang("两字母记号", "ab. item", 4);
    r.hang("大写字母记号", "A. alpha", 3);
    r.hang("罗马记号 iv", "iv. four", 4);
    r.hang("罗马记号 viii", "viii. eight", 6);
    r.hang("罗马记号 MCMXC", "MCMXC. 1990", 7);
    r.hang("缩进的字母记号", "    c. nested", 7);
    r.hang("缩写不算记号", "Mr. Smith", 0);
    r.hang("No. 不算记号", "No. 5", 0);
    r.hang("civil 不是罗马数字", "civil. rights", 0);
    r.hang("ivy 不是记号", "ivy. plants", 0);
    r.hang("三字母非罗马", "abc. text", 0);
    r.hang("字母后没空格", "a.alpha", 0);

    println!("html-list: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
