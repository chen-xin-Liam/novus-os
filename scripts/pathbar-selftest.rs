//! 宿主机用例：文件管理器地址栏的编辑状态与路径解析。
//!
//! 直接编译 `apps/src/pathbar.rs`（文件管理器实际用的同一份代码）。
//! 每条都对应一个真会遇到的场景：
//! - 点进地址栏后打字，路径要**替换**而不是接在旧路径后面——qemu 里就是
//!   这样看到 `/disk0/anim.gif/disk0/scene.gif` 然后报"打不开"；
//! - 地址栏里的退格是删字符，绝不能当成「返回上级」（列表里的退格才是）；
//! - `/disk0` 输入回车进盘、`novusfs` 相对当前目录拼接、末尾斜杠、
//!   重斜杠、两端空白、中文目录名都要落到正确的绝对路径；
//! - 装不下就报错（返回 None），不许截断成别的目录。
//!
//! 编译方式见 scripts/pathbar-selftest.sh。

#[path = "../apps/src/pathbar.rs"]
mod pathbar;

use pathbar::{resolve, Bar, CAP};

fn main() {
    let mut checks = 0u32;
    let mut bad = 0u32;

    fn eq_str(name: &str, got: &str, want: &str, bad: &mut u32) {
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {:?}, want {:?}", name, got, want);
        }
    }

    fn eq_bool(name: &str, got: bool, want: bool, bad: &mut u32) {
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {}, want {}", name, got, want);
        }
    }

    fn res(name: &str, cur: &str, typed: &str, want: Option<&str>, bad: &mut u32) {
        let mut out = [0u8; CAP];
        let got = resolve(cur, typed, &mut out).map(|n| core::str::from_utf8(&out[..n]).unwrap().to_string());
        let want = want.map(|s| s.to_string());
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {:?}, want {:?}", name, got, want);
        }
    }

    /* ---- 点进去：全选、第一个字符替换 ---------------------------------- */
    let mut b = Bar::new();
    eq_str("new.", b.text(), "", &mut bad);
    eq_bool("new.empty", b.is_empty(), true, &mut bad);
    b.start("/disk0");
    eq_str("start", b.text(), "/disk0", &mut bad);
    eq_bool("start.all", b.select_all(), true, &mut bad);
    eq_bool("start.insert", b.insert("x"), true, &mut bad);
    eq_str("replace", b.text(), "x", &mut bad);
    eq_bool("replace.cleared-all", b.select_all(), false, &mut bad);
    eq_bool("append", b.insert("y"), true, &mut bad);
    eq_str("append.text", b.text(), "xy", &mut bad);

    /* qemu 里真实看到的坏路径：旧路径 + 新路径。修好后必须是新路径本身。 */
    let mut b = Bar::new();
    b.start("/disk0/anim.gif");
    eq_bool("qemu.insert", b.insert("/disk0/scene.gif"), true, &mut bad);
    eq_str("qemu.text", b.text(), "/disk0/scene.gif", &mut bad);

    /* ---- 装不下 / 非法输入不改动已有内容 ------------------------------- */
    let mut b = Bar::new();
    b.start("/a");
    eq_bool("empty-insert", b.insert(""), false, &mut bad);
    eq_str("empty-insert.keep", b.text(), "/a", &mut bad);
    eq_bool("newline-insert", b.insert("x\ny"), false, &mut bad);
    eq_bool("tab-insert", b.insert("x\ty"), false, &mut bad);
    eq_str("control-keep", b.text(), "/a", &mut bad);

    /* 容量：CAP-1 是能存下的最长长度（含开头的 '/'）。 */
    let mut b = Bar::new();
    let mut s = String::from("/");
    while s.len() < CAP - 1 {
        s.push('a');
    }
    b.clear();
    eq_bool("fill-to-cap", b.insert(&s), true, &mut bad);
    eq_str("cap.text", b.text(), &s, &mut bad);
    if b.len() != s.len() {
        bad += 1;
        println!("FAIL cap.len: got {}, want {}", b.len(), s.len());
    }
    eq_bool("cap.overflow", b.insert("b"), false, &mut bad);
    eq_str("cap.overflow.keep", b.text(), &s, &mut bad);

    /* ---- 退格：删字符，不是返回上级 ------------------------------------ */
    let mut b = Bar::new();
    b.clear();
    b.insert("/disk0"); /* 手打过内容的普通状态（非全选） */
    eq_bool("back.one", b.back(), true, &mut bad);
    eq_str("back.text", b.text(), "/disk", &mut bad);
    eq_bool("back.two", b.back(), true, &mut bad);
    eq_str("back.two.text", b.text(), "/dis", &mut bad);
    let mut empty = Bar::new();
    eq_bool("back.empty", empty.back(), false, &mut bad);

    let mut b = Bar::new();
    b.clear();
    b.insert("/tmp/中");
    eq_bool("back.multibyte", b.back(), true, &mut bad);
    eq_str("back.multibyte.text", b.text(), "/tmp/", &mut bad);

    let mut b = Bar::new();
    b.start("/disk0");
    eq_bool("back.select-all", b.back(), true, &mut bad);
    eq_str("back.select-all.text", b.text(), "", &mut bad);
    eq_bool("back.select-all.all", b.select_all(), false, &mut bad);

    let mut b = Bar::new();
    b.clear();
    b.insert("/ab"); /* 手打过内容的普通状态（非全选） */
    eq_bool("del", b.del(), true, &mut bad);
    eq_str("del.text", b.text(), "/a", &mut bad);

    let mut b = Bar::new();
    b.start("/a/b");
    b.clear();
    eq_str("clear", b.text(), "", &mut bad);
    eq_bool("clear.empty", b.is_empty(), true, &mut bad);

    /* ---- 解析成绝对路径 -------------------------------------------------- */
    res("abs", "/disk0", "/disk0", Some("/disk0"), &mut bad);
    res("abs.file", "/", "/disk0/ANIM.GIF", Some("/disk0/ANIM.GIF"), &mut bad);
    res("root", "/disk0", "/", Some("/"), &mut bad);
    res("rel", "/disk0", "novusfs", Some("/disk0/novusfs"), &mut bad);
    res("rel.trailing", "/disk0/", "novusfs/", Some("/disk0/novusfs"), &mut bad);
    res("rel.no-base", "", "disk0", Some("/disk0"), &mut bad);
    res("rel.bad-base", "disk0", "x", Some("/x"), &mut bad);
    res("trim", "/", "  /disk0  ", Some("/disk0"), &mut bad);
    res("trim.tab", "/", "\t/disk0\t", Some("/disk0"), &mut bad);
    res("slashes", "/", "///a//b///", Some("/a/b"), &mut bad);
    res("double.root", "/", "//x", Some("/x"), &mut bad);
    res("chinese", "/", "中文目录", Some("/中文目录"), &mut bad);
    res("chinese.rel", "/home", "中文/目录", Some("/home/中文/目录"), &mut bad);
    res("space.name", "/", "/my dir/a b.txt", Some("/my dir/a b.txt"), &mut bad);
    res("dot.segment", "/disk0", ".", Some("/disk0/."), &mut bad);
    res("not-prefix-concat", "/a", "b", Some("/a/b"), &mut bad);

    res("empty", "/", "", None, &mut bad);
    res("blank", "/", "   ", None, &mut bad);
    res("inner-tab", "/", "a\tb", None, &mut bad);
    res("inner-ctrl", "/", "a\u{1}b", None, &mut bad);
    res("del-char", "/", "a\u{7f}b", None, &mut bad);

    let mut long = String::from("/");
    while long.len() < CAP {
        long.push('a');
    }
    res("too-long", "/", &long, None, &mut bad);
    let mut edge = String::from("/");
    while edge.len() < CAP - 1 {
        edge.push('a');
    }
    res("edge-long", "/", &edge, Some(&edge), &mut bad);
    res("too-long.rel", "/", &format!("x/{}", long), None, &mut bad);

    /* UTF-8 全长截断：超长的中文相对路径返回 None，不会留下半个字符。 */
    let mut cjk = String::from("/");
    while cjk.len() < CAP {
        cjk.push('中');
    }
    res("cjk-too-long", "/", &cjk, None, &mut bad);

    checks += 58;
    println!("pathbar-selftest: {} checks, {} failures", checks, bad);
    if bad != 0 {
        std::process::exit(1);
    }
}

