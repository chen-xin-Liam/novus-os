//! Host test for `apps/src/html_css_var.rs`: CSS custom property table and
//! `var(--x, fallback)` recursive expansion.

#[path = "../apps/src/html_css_var.rs"]
mod html_css_var;

use html_css_var::{has_var, CssVars};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner { Runner { checks: 0, fails: 0 } }

    fn ok(&mut self, name: &str, cond: bool) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("FAIL {}", name);
        }
    }

    fn exp(&mut self, vars: &CssVars, input: &str, want: &str) {
        self.checks += 1;
        let mut out = [0u8; 256];
        match vars.expand(input.as_bytes(), &mut out) {
            Some(n) if &out[..n] == want.as_bytes() => {}
            got => {
                self.fails += 1;
                println!("FAIL expand {:?}: got {:?}, want {:?}", input,
                         got.map(|n| String::from_utf8_lossy(&out[..n]).to_string()), want);
            }
        }
    }

    fn bad(&mut self, vars: &CssVars, input: &str) {
        self.checks += 1;
        let mut out = [0u8; 256];
        if vars.expand(input.as_bytes(), &mut out).is_some() {
            self.fails += 1;
            println!("FAIL expand {:?}: expected failure", input);
        }
    }
}

fn main() {
    let mut r = Runner::new();
    let mut v = CssVars::new();
    v.set(b"--brand", b"#2563eb");
    v.set(b"  --bg  ", b"  #ffffff  ");
    v.set(b"--fg", b"rgb(15, 23, 42)");
    v.set(b"--accent", b"var(--brand)");
    v.set(b"--pad", b"var(--missing, 12px)");
    v.set(b"--nest", b"var(--missing, rgb(1, 2, 3))");
    v.set(b"bad-name", b"red");
    v.set(b"--", b"red");

    r.ok("get brand", v.get(b"--brand") == Some(&b"#2563eb"[..]));
    r.ok("trimmed set/get", v.get(b"--bg") == Some(&b"#ffffff"[..]));
    r.ok("missing get", v.get(b"--nope").is_none());
    r.ok("bad name ignored", v.get(b"bad-name").is_none());
    r.ok("empty name ignored", v.get(b"--").is_none());

    r.exp(&v, "var(--brand)", "#2563eb");
    r.exp(&v, "1px solid var(--brand)", "1px solid #2563eb");
    r.exp(&v, "var(--brand) var(--bg)", "#2563eb #ffffff");
    r.exp(&v, "rgb(0 0 0 / var(--op, 1))", "rgb(0 0 0 / 1)");
    r.exp(&v, "VAR(--brand)", "#2563eb");
    r.exp(&v, "var( --brand )", "#2563eb");
    r.exp(&v, "var(--accent)", "#2563eb");
    r.exp(&v, "var(--pad)", "12px");
    r.exp(&v, "var(--nest)", "rgb(1, 2, 3)");
    r.exp(&v, "myvar(--brand)", "myvar(--brand)");
    r.exp(&v, "no-vars-here", "no-vars-here");

    r.bad(&v, "var(--missing)");
    r.bad(&v, "1px solid var(--missing)");
    r.bad(&v, "var(--missing, var(--also-missing))");
    r.bad(&v, "var(brand)");

    /* 覆盖（后面的 :root 覆盖前面的） */
    v.set(b"--brand", b"#000000");
    r.exp(&v, "var(--brand)", "#000000");
    r.ok("overwrite keeps one slot", v.get(b"--brand") == Some(&b"#000000"[..]));

    /* 大小写敏感：CSS 自定义属性名区分大小写。 */
    v.set(b"--Brand", b"#111111");
    r.exp(&v, "var(--Brand)", "#111111");
    r.exp(&v, "var(--brand)", "#000000");

    /* 自引用与长链必须在有限深度内失败而不是递归爆栈。 */
    let mut cyc = CssVars::new();
    cyc.set(b"--a", b"var(--b)");
    cyc.set(b"--b", b"var(--a)");
    r.bad(&cyc, "var(--a)");
    let mut chain = CssVars::new();
    for i in 0..12u8 {
        let name = format!("--v{}", i);
        let val = if i == 0 { "1px".to_string() } else { format!("var(--v{})", i - 1) };
        chain.set(name.as_bytes(), val.as_bytes());
    }
    r.bad(&chain, "var(--v11)");
    r.exp(&chain, "var(--v3)", "1px");

    /* 输出空间不足要拒绝，不能悄悄截断成另一个颜色值。 */
    let mut tiny = [0u8; 3];
    r.ok("overflow refused", v.expand(b"var(--brand)", &mut tiny).is_none());

    r.ok("has_var true", has_var(b"color: var(--x)"));
    r.ok("has_var false", !has_var(b"color: red"));
    r.ok("has_var not myvar", !has_var(b"myvar(--x)"));

    println!("browser-css-var: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
