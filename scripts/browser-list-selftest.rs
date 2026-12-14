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

    println!("html-list: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
