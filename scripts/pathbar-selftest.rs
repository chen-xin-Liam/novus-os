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

use pathbar::{crumb_label, crumbs, drop_last, inside, numbered, resolve, Bar, CAP, MAX_CRUMBS};

static mut CHECKS: u32 = 0;

fn tick() {
    unsafe { CHECKS += 1 }
}

fn main() {
    let mut bad = 0u32;

    fn eq_str(name: &str, got: &str, want: &str, bad: &mut u32) {
        tick();
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {:?}, want {:?}", name, got, want);
        }
    }

    fn eq_bool(name: &str, got: bool, want: bool, bad: &mut u32) {
        tick();
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {}, want {}", name, got, want);
        }
    }

    fn eq_usize(name: &str, got: usize, want: usize, bad: &mut u32) {
        tick();
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {}, want {}", name, got, want);
        }
    }

    fn res(name: &str, cur: &str, typed: &str, want: Option<&str>, bad: &mut u32) {
        tick();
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
    tick();
    if b.len() != s.len() {
        bad += 1;
        println!("FAIL cap.len: got {}, want {}", b.len(), s.len());
    }
    eq_bool("cap.overflow", b.insert("b"), false, &mut bad);
    eq_str("cap.overflow.keep", b.text(), &s, &mut bad);

    /* 全选之后粘一段装不下的文字：必须原样保留选中和文字。以前先清行
     * 再判容量，返回 false 的同时把整行清空了，用户看到的是空地址栏。 */
    {
        let mut b = Bar::new();
        b.start("/disk0/a");
        eq_bool("sel.all", b.select_all(), true, &mut bad);
        let long = "x".repeat(CAP + 32);
        eq_bool("sel.overflow", b.insert(&long), false, &mut bad);
        eq_str("sel.overflow.keep", b.text(), "/disk0/a", &mut bad);
        eq_bool("sel.overflow.sel-kept", b.select_all(), true, &mut bad);
        /* 装得下的替换照旧：全选被粘贴内容替换掉。 */
        eq_bool("sel.replace", b.insert("/disk1"), true, &mut bad);
        eq_str("sel.replace.text", b.text(), "/disk1", &mut bad);
        eq_bool("sel.replace.sel-off", b.select_all(), false, &mut bad);
    }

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

    /* Delete 删插入点后面那个字符：插入点在行尾时什么也不删。 */
    let mut b = Bar::new();
    b.clear();
    b.insert("/ab");
    eq_bool("del.at-end", b.del(), false, &mut bad);
    eq_str("del.at-end.text", b.text(), "/ab", &mut bad);
    eq_bool("del.left", b.left(), true, &mut bad);
    eq_bool("del.left2", b.left(), true, &mut bad);
    eq_bool("del.mid", b.del(), true, &mut bad);
    eq_str("del.mid.text", b.text(), "/b", &mut bad);

    let mut b = Bar::new();
    b.start("/disk0");
    eq_bool("del.select-all", b.del(), true, &mut bad);
    eq_str("del.select-all.text", b.text(), "", &mut bad);

    let mut b = Bar::new();
    b.start("/a/b");
    b.clear();
    eq_str("clear", b.text(), "", &mut bad);
    eq_bool("clear.empty", b.is_empty(), true, &mut bad);

    /* ---- 插入点：方向键 / Home / End，在中间插和删 ---------------------- */
    let mut b = Bar::new();
    b.clear();
    b.insert("/ac");
    eq_bool("mid.left", b.left(), true, &mut bad);
    eq_bool("mid.insert", b.insert("b"), true, &mut bad);
    eq_str("mid.text", b.text(), "/abc", &mut bad);
    if b.caret() != 3 {
        bad += 1;
        println!("FAIL mid.caret: got {}, want 3", b.caret());
    }
    tick();

    let mut b = Bar::new();
    b.clear();
    b.insert("/abc");
    eq_bool("back.mid.left1", b.left(), true, &mut bad);
    eq_bool("back.mid.left2", b.left(), true, &mut bad);
    eq_bool("back.mid", b.back(), true, &mut bad);
    eq_str("back.mid.text", b.text(), "/bc", &mut bad);

    let mut b = Bar::new();
    b.clear();
    b.insert("/\u{4e2d}x"); /* "/中x" = 1 + 3 + 1 字节 */
    if b.caret() != 5 {
        bad += 1;
        println!("FAIL cjk.caret: got {}, want 5", b.caret());
    }
    tick();
    eq_bool("cjk.left.one", b.left(), true, &mut bad);
    eq_bool("cjk.left.two", b.left(), true, &mut bad);
    if b.caret() != 1 {
        bad += 1;
        println!("FAIL cjk.caret.after: got {}, want 1", b.caret());
    }
    tick();
    eq_bool("cjk.back", b.back(), true, &mut bad);
    eq_str("cjk.back.text", b.text(), "\u{4e2d}x", &mut bad);
    eq_str("cjk.head", b.head(), "", &mut bad);

    /* 全选状态下按方向键等于收起选择：文本不变，插入点落到那一端。 */
    let mut b = Bar::new();
    b.start("/disk0");
    eq_bool("sel.left", b.left(), true, &mut bad);
    eq_bool("sel.left.all", b.select_all(), false, &mut bad);
    eq_str("sel.left.text", b.text(), "/disk0", &mut bad);
    if b.caret() != 0 {
        bad += 1;
        println!("FAIL sel.left.caret: got {}, want 0", b.caret());
    }
    tick();

    let mut b = Bar::new();
    b.start("/disk0");
    eq_bool("sel.right", b.right(), true, &mut bad);
    eq_bool("sel.right.all", b.select_all(), false, &mut bad);
    if b.caret() != 6 {
        bad += 1;
        println!("FAIL sel.right.caret: got {}, want 6", b.caret());
    }
    tick();

    let mut b = Bar::new();
    b.clear();
    b.insert("/ab");
    eq_bool("home", b.home(), true, &mut bad);
    if b.caret() != 0 {
        bad += 1;
        println!("FAIL home.caret: got {}, want 0", b.caret());
    }
    tick();
    eq_str("home.head", b.head(), "", &mut bad);
    eq_bool("end", b.end(), true, &mut bad);
    if b.caret() != 3 {
        bad += 1;
        println!("FAIL end.caret: got {}, want 3", b.caret());
    }
    tick();
    let mut b = Bar::new();
    b.clear();
    b.insert("a");
    eq_bool("left.at-start", b.left(), true, &mut bad);
    eq_bool("left.at-start.again", b.left(), false, &mut bad);
    eq_bool("right.from-start", b.right(), true, &mut bad);
    eq_bool("right.at-end", b.right(), false, &mut bad);
    b.clear();
    eq_bool("del.empty", b.del(), false, &mut bad);

    /* ---- 退格删多少字节：地址栏和搜索框共用的那一条规则 ---------------- */

    /* 一个字符就是 UTF-8 的一个完整序列：ASCII 1 字节、中文 3 字节、
     * emoji 4 字节，删掉之后剩下的那段必须还能当成 UTF-8 读出来。 */
    eq_usize("drop.ascii", drop_last(b"/ab", 3), 1, &mut bad);
    eq_usize("drop.one", drop_last(b"/abc", 1), 1, &mut bad);
    eq_usize("drop.empty", drop_last(b"", 0), 0, &mut bad);
    eq_usize("drop.cjk.first", drop_last(b"/\xe4\xb8\xad", 4), 3, &mut bad);
    eq_usize("drop.cjk.second", drop_last(b"/\xe4", 2), 1, &mut bad);
    eq_usize("drop.emoji", drop_last(b"/a\xf0\x9f\x98\x80", 6), 4, &mut bad);
    eq_usize("drop.past-end", drop_last(b"abc", 9), 0, &mut bad);
    {
        /* 搜索框的真实路径："/中文" 退格两次回到 "/"，中间每一步都是合法
         * UTF-8。以前按字节退一次就得到 "/中" 的半个字节——`from_utf8`
         * 失败，框看着是空的，列表却拿着这半个字符去匹配。 */
        let mut f = "/中文".as_bytes().to_vec();
        let steps = ["/中文", "/中", "/"];
        for (i, want) in steps.iter().enumerate().skip(1) {
            let d = drop_last(&f, f.len());
            f.truncate(f.len() - d);
            tick();
            match core::str::from_utf8(&f) {
                Ok(s) if s == *want => {}
                other => {
                    bad += 1;
                    println!("FAIL drop.search.{}: got {:?}, want {:?}",
                             i, other, want);
                }
            }
        }
    }

    /* ---- 复制粘贴的自动编号名 -------------------------------------------- */

    fn num(name: &str, src: &str, n: u32, cap: usize, want: Option<&str>, bad: &mut u32) {
        tick();
        let mut out = [0u8; 96];
        let got = numbered(src, n, &mut out[..cap])
            .map(|m| core::str::from_utf8(&out[..m]).unwrap().to_string());
        let want = want.map(|w| w.to_string());
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {:?}, want {:?}", name, got, want);
        }
    }

    num("num.ascii", "anim.gif", 2, 64, Some("anim (2).gif"), &mut bad);
    num("num.hundred", "a.txt", 100, 64, Some("a (100).txt"), &mut bad);
    num("num.empty-name", "", 2, 16, Some(" (2)"), &mut bad);
    num("num.zero", "a", 0, 64, None, &mut bad);
    num("num.too-small", "a.txt", 2, 4, None, &mut bad);
    num("num.exact", "ab", 2, 7, Some("ab (2)"), &mut bad);
    {
        /* 长中文名：前缀只在字符边界上截断，不能留下半个字符。 */
        let src = "中".repeat(30);
        let mut want = String::new();
        want.push_str(&src[..60]); /* 20 个字符 = 60 字节，正好是边界 */
        want.push_str(" (2)");
        num("num.cjk", &src, 2, 64, Some(&want), &mut bad);
    }
    {
        /* 63 字节处落在字符中间：必须退到前一个边界（'a' + 19 个中文字）。 */
        let src = String::from("a") + &"中".repeat(30);
        let mut want = String::new();
        want.push_str(&src[..58]);
        want.push_str(" (2)");
        num("num.cjk-mid", &src, 2, 64, Some(&want), &mut bad);
    }
    {
        /* 名字长到要截短时，后缀必须留下：以前整名截到 64 字节，`a…a.txt`
         * 的副本变成一串没有后缀的 a，双击就打不开了。 */
        let src = format!("{}.txt", "a".repeat(60)); /* 64 字节 */
        let mut want = String::new();
        want.push_str(&"a".repeat(56));
        want.push_str(" (2).txt");
        num("num.ext-keep", &src, 2, 64, Some(&want), &mut bad);
    }
    {
        /* 后缀自己就装不下：退回整名截断，不能只剩「 (2).txt」。 */
        let src = String::from("中中中.txt");
        num("num.ext-tight", &src, 2, 10, Some("中中 (2)"), &mut bad);
    }
    num("num.dotfile", ".bashrc", 2, 64, Some(".bashrc (2)"), &mut bad);
    num("num.dot-tail", "name.", 2, 64, Some("name. (2)"), &mut bad);

    /* ---- 目标是否落在源目录里面（禁止把文件夹放进它自己） --------------- */

    fn ins(name: &str, parent: &str, child: &str, want: bool, bad: &mut u32) {
        tick();
        let got = inside(parent, child);
        if got != want {
            *bad += 1;
            println!("FAIL {}: inside({:?}, {:?}) = {}, want {}",
                     name, parent, child, got, want);
        }
    }

    ins("in.direct", "/Temp/A", "/Temp/A/B", true, &mut bad);
    ins("in.deep", "/Temp/A", "/Temp/A/B/C", true, &mut bad);
    ins("in.trailing-parent", "/Temp/A/", "/Temp/A/B", true, &mut bad);
    ins("in.trailing-child", "/Temp/A", "/Temp/A/B/", true, &mut bad);
    ins("in.root", "/", "/Temp", true, &mut bad);
    ins("in.cjk", "/Temp/中文", "/Temp/中文/子", true, &mut bad);
    ins("in.not-self", "/Temp/A", "/Temp/A", false, &mut bad);
    ins("in.not-self-slash", "/Temp/A", "/Temp/A/", false, &mut bad);
    ins("in.sibling-prefix", "/Temp/A", "/Temp/AB", false, &mut bad);
    ins("in.parent", "/Temp/A/B", "/Temp/A", false, &mut bad);
    ins("in.root-self", "/", "/", false, &mut bad);
    ins("in.empty-parent", "", "/Temp", false, &mut bad);
    ins("in.empty-child", "/Temp/A", "", false, &mut bad);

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
    /* `.` / `..` 在解析这一层就折掉，不交给文件系统：后端只有恰好在目录里
     * 存了 `..` 记录才认它（NovusFS / ext4 / NTFS 存，FAT 和 exFAT 的根没
     * 有），否则同一句 `/disk0/..` 在系统盘能上去、在 U 盘报「没有这个目录」。 */
    res("dot.segment", "/disk0", ".", Some("/disk0"), &mut bad);
    res("dot.trailing", "/disk0", "/disk0/sub/.", Some("/disk0/sub"), &mut bad);
    res("dot.inner", "/a", "./b/./c", Some("/a/b/c"), &mut bad);
    res("dot.hidden", "/", ".hidden", Some("/.hidden"), &mut bad);
    res("dot.hidden.rel", "/a", ".hidden/x", Some("/a/.hidden/x"), &mut bad);
    res("dotdot", "/disk0", "..", Some("/"), &mut bad);
    res("dotdot.deep", "/a/b/c", "..", Some("/a/b"), &mut bad);
    res("dotdot.up2", "/a/b/c", "../..", Some("/a"), &mut bad);
    res("dotdot.sibling", "/a/b", "../c", Some("/a/c"), &mut bad);
    res("dotdot.root", "/", "..", Some("/"), &mut bad);
    res("dotdot.past-root", "/a", "../../../x", Some("/x"), &mut bad);
    res("dotdot.mixed", "/a/b", "b2/../c/../d", Some("/a/b/d"), &mut bad);
    res("dotdot.slashes", "/a", "//..//x//", Some("/x"), &mut bad);
    res("dotdot.chinese", "/中文/目录", "..", Some("/中文"), &mut bad);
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

    /* 面包屑：根 + 每段前缀长度，重复斜杠/尾斜杠折叠。 */
    let mut cr = [0usize; MAX_CRUMBS];
    let n = crumbs("/Users/alice/Docs", &mut cr);
    eq_usize("crumbs.n", n, 4, &mut bad);
    eq_usize("crumbs.root", cr[0], 1, &mut bad);
    eq_usize("crumbs.users", cr[1], 6, &mut bad);
    eq_usize("crumbs.alice", cr[2], 12, &mut bad);
    eq_usize("crumbs.docs", cr[3], 17, &mut bad);
    eq_str("crumb.root", crumb_label("/Users/alice/Docs", 1), "/", &mut bad);
    eq_str("crumb.users", crumb_label("/Users/alice/Docs", 6), "Users", &mut bad);
    eq_str("crumb.docs", crumb_label("/Users/alice/Docs", 17), "Docs", &mut bad);
    let n = crumbs("/disk0//中文/", &mut cr);
    eq_usize("crumbs.dup.n", n, 3, &mut bad);
    eq_usize("crumbs.dup.cjk", cr[2], 14, &mut bad);
    eq_str("crumb.cjk", crumb_label("/disk0//中文/", 14), "中文", &mut bad);
    eq_usize("crumbs.empty", crumbs("relative/path", &mut cr), 0, &mut bad);
    eq_usize("crumbs.root-only", crumbs("/", &mut cr), 1, &mut bad);

    let checks = unsafe { CHECKS };
    println!("pathbar-selftest: {} checks, {} failures", checks, bad);
    if bad != 0 {
        std::process::exit(1);
    }
}

