//! 宿主机用例：`<hr>` 分隔线在正文流里的记号（`apps/src/html_rule.rs`，
//! 浏览器 `strip_html` / `wrap` 用的同一份判定）。
//!
//! 浏览器没有绘制指令流：页面被压成一块正文，`wrap` 再切行。`<hr>` 因此
//! 以「整行只有一个记号字节」的形式存在，`draw` 见到这一行改画一条横线。
//! 这些断言把四件事钉住：记号全行唯一才算线、记号前面的空格是缩进（引用块
//! 里的线跟着缩进走）、记号后面还有字就不是线（否则一行正文会被一条线吃
//! 掉）、以及记号本身必须是正文复制时会被丢掉的控制字符，页面里的真文字
//! 撞不上它。
//!
//! 编译方式见 scripts/browser-rule-selftest.sh。

#[path = "../apps/src/html_rule.rs"]
mod html_rule;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 一整行 → 期望的缩进字节数（None 表示不是分隔线）。
    fn one(&mut self, name: &str, line: &[u8], want: Option<usize>) {
        self.checks += 1;
        let got = html_rule::rule_len(line);
        if got != want {
            self.fails += 1;
            println!("  FAIL {}: got {:?} want {:?}", name, got, want);
        }
    }

    fn truth(&mut self, name: &str, ok: bool) {
        self.checks += 1;
        if !ok {
            self.fails += 1;
            println!("  FAIL {}", name);
        }
    }
}

fn main() {
    let mut r = Runner::new();
    const M: u8 = html_rule::MARK;

    /* 记号本身必须是控制字符：正文复制那一支把 `c < 0x20` 整段丢掉，实体
     * 表也解不出控制字符，所以页面里的真文字不可能长成这个字节。 */
    r.truth("mark is a control byte", M < 0x20);
    r.truth("mark is not NUL", M != 0);
    r.truth("mark is not TAB/LF/CR",
            M != b'\t' && M != b'\n' && M != b'\r');

    /* 顶格的一行：记号 + 结尾换行 / 无结尾换行都算，缩进 0。 */
    r.one("bare", &[M], Some(0));
    r.one("bare+nl", &[M, b'\n'], Some(0));

    /* 缩进：空格数原样返回，线从那里起画。 */
    r.one("1 space", b" \x01", Some(1));
    r.one("4 spaces", b"    \x01", Some(4));
    r.one("8 spaces+nl", b"        \x01\n", Some(8));
    /* 16 格是 `bq_indent` 的上限（四层引用块），不能少算。 */
    r.one("16 spaces", b"                \x01", Some(16));

    /* 记号后面还有东西：不是一行线，按普通正文折行。 */
    r.one("trailing space", b"\x01 ", None);
    r.one("trailing space+nl", b"\x01 \n", None);
    r.one("trailing word", b"\x01abc", None);
    r.one("two marks", b"\x01\x01", None);
    r.one("indent then two marks", b"  \x01\x01", None);
    r.one("indent+mark+word+nl", b"  \x01word\n", None);

    /* 不是记号的字节一律放过。 */
    r.one("empty", b"", None);
    r.one("just newline", b"\n", None);
    r.one("text", b"hello", None);
    r.one("indented text", b"   hello", None);
    r.one("other control", &[0x02], None);
    r.one("space only", b"    ", None);

    /* 制表符不是缩进（`bq_indent` 只写空格）：`<pre>` 里以 tab 开头的
     * 代码行不该被当成一条分隔线，即使后面紧跟记号。 */
    r.one("tab indent", b"\t\x01", None);

    /* 标记后面是正文的下一行：只认这一行为线。 */
    r.one("rule then text", b"\x01\nnext line", Some(0));
    r.one("indented rule then text", b"    \x01\ntail", Some(4));

    /* 长串：缩进扫描不能越界，也不能把上一行的空格算进来。 */
    let mut long = [b' '; 64].to_vec();
    long.push(M);
    r.one("64 spaces", &long, Some(64));

    println!("html-rule: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}