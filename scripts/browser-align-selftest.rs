//! 宿主机用例：水平对齐（`apps/src/html_align.rs`，浏览器
//! `apply_decl` / `effective_style` / `wrap` / `draw` 用的同一份判定）。
//!
//! 钉住三件事：`text-align:` 与 HTML4 `align=` 的词表（大小写、前后空白、
//! `start`/`end` 别名、不认识的词不许被当成左对齐）、后一条声明能否盖住
//! 前一条（`text-align: left` 要能把外层的 center 改回来），以及居中和右
//! 对齐的像素偏移——缩进必须在留白之外，行比可用宽度还宽时退回缩进位置。
//!
//! 编译方式见 scripts/browser-align-selftest.sh。

#[path = "../apps/src/html_align.rs"]
mod html_align;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn value(&mut self, name: &str, v: &[u8], want: u8) {
        self.checks += 1;
        let got = html_align::of_value(v);
        if got != want {
            self.fails += 1;
            println!("  FAIL {}: got {} want {}", name, got, want);
        }
    }

    fn over(&mut self, name: &str, base: u8, new: u8, want: u8) {
        self.checks += 1;
        let got = html_align::over(base, new);
        if got != want {
            self.fails += 1;
            println!("  FAIL {}: got {} want {}", name, got, want);
        }
    }

    fn off(&mut self, name: &str, a: u8, ind: i16, w: i16, avail: i16, want: i16) {
        self.checks += 1;
        let got = html_align::offset(a, ind, w, avail);
        if got != want {
            self.fails += 1;
            println!("  FAIL {}: got {} want {}", name, got, want);
        }
    }
}

fn main() {
    let mut r = Runner::new();
    const L: u8 = html_align::LEFT;
    const C: u8 = html_align::CENTER;
    const R: u8 = html_align::RIGHT;
    const U: u8 = html_align::UNSET;

    /* 三个值必须互不相同，而且 UNSET 不能和任何一个撞上，否则“没写”
     * 会被当成“左对齐”，内层的 center 就再也盖不回来了。 */
    r.checks += 1;
    if U == L || U == C || U == R || L == C || L == R || C == R {
        r.fails += 1;
        println!("  FAIL alignment constants collide");
    }

    /* 词表：CSS 的取值，大小写与前后的空白都不算数。 */
    r.value("center", b"center", C);
    r.value("CENTER", b"CENTER", C);
    r.value("Center+spaces", b"  Center\t", C);
    r.value("center+nl", b"\ncenter\r\n", C);
    r.value("middle", b"middle", C);
    r.value("left", b"left", L);
    r.value("start", b"start", L);
    r.value("right", b"right", R);
    r.value("end", b"end", R);

    /* 不认识的词保持 UNSET：撑满一行（justify）这个浏览器做不到，拼错的
     * 值也不许把外层判定吞掉。 */
    r.value("justify", b"justify", U);
    r.value("empty", b"", U);
    r.value("spaces only", b"   ", U);
    r.value("centre", b"centre", U);
    r.value("centerx", b"centerx", U);
    r.value("c", b"c", U);
    r.value("numeric", b"2", U);

    /* 后一条盖前一条，UNSET 不覆盖。 */
    r.over("unset keeps base", L, U, L);
    r.over("center over left", L, C, C);
    r.over("left over center", C, L, L);
    r.over("right over unset", U, R, R);
    r.over("both unset", U, U, U);

    /* 左对齐：偏移就是缩进，逐像素和以前一样。 */
    r.off("left no indent", L, 0, 200, 1000, 0);
    r.off("left indent", L, 24, 200, 1000, 24);
    r.off("unset is left", U, 48, 120, 800, 48);
    r.off("left negative indent", L, -8, 120, 800, 0);

    /* 居中：留白左右均分，(1000-200)/2 = 400。 */
    r.off("center", C, 0, 200, 1000, 400);
    r.off("center odd room", C, 0, 201, 1000, 399);
    /* 缩进算在留白之外：24 + (1000-24-200)/2 = 24 + 388。 */
    r.off("center indent", C, 24, 200, 1000, 412);
    r.off("center fills width", C, 0, 1000, 1000, 0);
    r.off("center wider than line", C, 0, 1200, 1000, 0);
    r.off("center room left", C, 300, 100, 1000, 600);

    /* 右对齐：右缘贴齐可用宽度，但不许跑到缩进左边去。 */
    r.off("right", R, 0, 200, 1000, 800);
    r.off("right indent ignored when far", R, 24, 200, 1000, 800);
    r.off("right wider than line", R, 0, 1200, 1000, 0);
    r.off("right clamp to indent", R, 900, 200, 1000, 900);

    /* 负数宽度/缩进不该算出负偏移：一行空文字的居中就是居中。 */
    r.off("center negative width", C, -5, -20, 1000, 500);
    r.off("avail smaller than indent", C, 300, 100, 100, 300);

    println!("html-align: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}