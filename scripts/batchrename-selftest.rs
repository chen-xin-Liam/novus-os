//! Host-side unit test for apps/src/batchrename.rs (the exact engine the
//! batch-rename app compiles into its binary).
//!
//! build: rustc --edition 2021 -O scripts/batchrename-selftest.rs -o /tmp/batchrename-selftest

#[path = "../apps/src/batchrename.rs"]
mod br;

use br::{
    compile_regex, find_replace_name, parse_u32, regex_apply_name, regex_rename_name,
    resolve_conflicts, sequence_name, split_ext, validate_name, validate_sequence_template,
    NAME_MAX, PLAN_ERROR, PLAN_RENAME, PLAN_SKIP, PLAN_UNCHANGED,
};

fn seq(orig: &str, tmpl: &str, idx: u32, start: u32, step: u32, digits: u32, keep: bool) -> Result<String, &'static str> {
    let mut out = [0u8; 80];
    let n = sequence_name(orig, tmpl, idx, start, step, digits, keep, &mut out)?;
    Ok(String::from_utf8(out[..n].to_vec()).unwrap())
}

fn frep(orig: &str, find: &str, repl: &str, case: bool, keep: bool) -> Result<String, &'static str> {
    let mut out = [0u8; 80];
    let n = find_replace_name(orig, find, repl, case, keep, &mut out)?;
    Ok(String::from_utf8(out[..n].to_vec()).unwrap())
}

fn rx(orig: &str, pat: &str, repl: &str, icase: bool, keep: bool) -> Result<String, &'static str> {
    let mut out = [0u8; 80];
    let n = regex_rename_name(orig, pat, repl, icase, keep, &mut out)?;
    Ok(String::from_utf8(out[..n].to_vec()).unwrap())
}

fn resolve(orig: &[&str], cands: &[Option<&str>], selected: &[bool]) -> (Vec<u8>, Vec<String>, Vec<&'static str>) {
    let n = orig.len();
    let mut new_names = [[0u8; NAME_MAX]; 128];
    let mut new_lens = [0u8; 128];
    let mut kinds = [PLAN_SKIP; 128];
    let mut notes = [""; 128];
    for i in 0..n {
        if !selected[i] {
            kinds[i] = PLAN_SKIP;
            continue;
        }
        match cands[i] {
            None => {
                kinds[i] = PLAN_ERROR;
                notes[i] = "规则错误";
            }
            Some(c) if c == orig[i] => {
                kinds[i] = PLAN_UNCHANGED;
            }
            Some(c) => {
                kinds[i] = PLAN_RENAME;
                new_names[i][..c.len()].copy_from_slice(c.as_bytes());
                new_lens[i] = c.len() as u8;
            }
        }
    }
    resolve_conflicts(orig, &mut new_names, &mut new_lens, &mut kinds, &mut notes);
    let out = (0..n).map(|i| String::from_utf8(new_names[i][..new_lens[i] as usize].to_vec()).unwrap()).collect();
    (kinds[..n].to_vec(), out, notes[..n].to_vec())
}

fn main() {
    let mut checks = 0usize;
    let mut fails = 0usize;

    macro_rules! ok {
        ($cond:expr, $name:expr) => {{
            checks += 1;
            if !$cond {
                fails += 1;
                println!("FAIL {}", $name);
            }
        }};
    }
    macro_rules! eq {
        ($a:expr, $b:expr, $name:expr) => {{
            checks += 1;
            let a = $a;
            let b = $b;
            if a != b {
                fails += 1;
                println!("FAIL {}: {:?} != {:?}", $name, a, b);
            }
        }};
    }
    macro_rules! err {
        ($a:expr, $name:expr) => {{
            checks += 1;
            if $a.is_ok() {
                fails += 1;
                println!("FAIL {}: expected Err, got Ok", $name);
            }
        }};
    }

    /* ---- name validation / split_ext / parse_u32 ---- */
    ok!(validate_name("a.txt").is_ok(), "name.ok");
    ok!(validate_name("中文 文件.txt").is_ok(), "name.utf8");
    ok!(validate_name(".txt").is_ok(), "name.dotfile");
    err!(validate_name(""), "name.empty");
    err!(validate_name("."), "name.dot");
    err!(validate_name(".."), "name.dotdot");
    err!(validate_name("a/b"), "name.slash");
    err!(validate_name("a\0b"), "name.nul");
    let long = "a".repeat(57);
    err!(validate_name(&long), "name.too.long");
    ok!(validate_name(&"a".repeat(56)).is_ok(), "name.max");

    eq!(split_ext("a.txt"), ("a", ".txt"), "ext.simple");
    eq!(split_ext("archive.tar.gz"), ("archive.tar", ".gz"), "ext.multi");
    eq!(split_ext("README"), ("README", ""), "ext.none");
    eq!(split_ext(".bashrc"), (".bashrc", ""), "ext.dotfile");
    eq!(split_ext("a."), ("a", "."), "ext.trailing.dot");
    eq!(split_ext("照片.旧.JPG"), ("照片.旧", ".JPG"), "ext.utf8");

    eq!(parse_u32("0"), Some(0), "num.zero");
    eq!(parse_u32("42"), Some(42), "num.42");
    eq!(parse_u32("999999999"), Some(999_999_999), "num.max9");
    eq!(parse_u32(""), None, "num.empty");
    eq!(parse_u32("-1"), None, "num.neg");
    eq!(parse_u32("12a"), None, "num.alpha");
    eq!(parse_u32("4294967296"), None, "num.long");

    /* ---- sequence mode ---- */
    ok!(validate_sequence_template("{name}_{n}").is_ok(), "seq.tmpl.ok");
    err!(validate_sequence_template("plain"), "seq.tmpl.no.n");
    err!(validate_sequence_template("{foo}_{n}"), "seq.tmpl.unknown");
    err!(validate_sequence_template("{name}_{n"), "seq.tmpl.unclosed");
    ok!(validate_sequence_template("{{x}}_{n}").is_ok(), "seq.tmpl.braces");

    eq!(seq("photo.jpg", "{name}_{n}", 0, 1, 1, 3, true), Ok("photo_001.jpg".into()), "seq.basic");
    eq!(seq("photo.jpg", "{name}_{n}", 9, 1, 1, 3, true), Ok("photo_010.jpg".into()), "seq.index9");
    eq!(seq("旅行.png", "{name}_{n}", 0, 1, 1, 3, true), Ok("旅行_001.png".into()), "seq.utf8");
    eq!(seq("photo.jpg", "{n}{ext}", 0, 1, 1, 3, true), Ok("001.jpg".into()), "seq.ext.token.no.double");
    eq!(seq("photo.jpg", "{n}{ext}", 0, 1, 1, 3, false), Ok("001.jpg".into()), "seq.ext.token.explicit");
    eq!(seq("photo.jpg", "{n}", 0, 0, 5, 2, false), Ok("00".into()), "seq.start0");
    eq!(seq("photo.jpg", "{n}", 3, 0, 5, 2, false), Ok("15".into()), "seq.step5");
    eq!(seq("photo.jpg", "{n}", 0, 1234, 1, 1, false), Ok("1234".into()), "seq.grows");
    eq!(seq("photo.jpg", "{name}_{n}", 0, 1, 1, 3, false), Ok("photo_001".into()), "seq.no.keep.ext");
    eq!(seq("photo.jpg", "{{x}}_{n}", 0, 1, 1, 2, false), Ok("{x}_01".into()), "seq.literal.braces");
    eq!(seq("photo.jpg", "{name}", 0, 1, 1, 2, false), Err("序列模板必须包含 {n}"), "seq.missing.n");
    eq!(seq("photo.jpg", "{n}", 0, 1, 0, 2, false), Err("步长必须大于 0"), "seq.step.zero");
    eq!(seq("photo.jpg", "{n}", 0, 1, 1, 0, false), Err("位数应为 1-9"), "seq.digits.zero");
    eq!(seq("photo.jpg", "{n}", 0, 1, 1, 10, false), Err("位数应为 1-9"), "seq.digits.ten");
    let long_stem = format!("{}.txt", "a".repeat(55));
    eq!(seq(&long_stem, "{name}_{n}", 0, 1, 1, 3, true), Err("目标文件名过长"), "seq.too.long");
    eq!(seq("a.txt", "{n}", u32::MAX, u32::MAX, 2, 1, false), Err("序号超出范围"), "seq.overflow");

    /* ---- find / replace mode ---- */
    eq!(frep("IMG_001.JPG", "IMG", "PIC", true, true), Ok("PIC_001.JPG".into()), "fr.basic");
    eq!(frep("a-b-a.txt", "a", "x", true, true), Ok("x-b-x.txt".into()), "fr.all");
    eq!(frep("Photo.JPG", "photo", "pic", false, true), Ok("pic.JPG".into()), "fr.ci");
    eq!(frep("Photo.JPG", "photo", "pic", true, true), Ok("Photo.JPG".into()), "fr.cs.unchanged");
    eq!(frep("remove_me.txt", "_me", "", true, true), Ok("remove.txt".into()), "fr.delete");
    eq!(frep("a.txt", "txt", "md", true, false), Ok("a.md".into()), "fr.fullname");
    eq!(frep("照片_旧.jpg", "旧", "新", false, true), Ok("照片_新.jpg".into()), "fr.utf8");
    eq!(frep("a.txt", "", "x", true, true), Err("查找内容不能为空"), "fr.empty.find");
    eq!(frep("a.txt", "a", "x/y", true, true), Err("替换文本含非法字符"), "fr.bad.repl");
    eq!(frep("README", "README", "", true, true), Err("目标文件名为空"), "fr.result.empty");
    eq!(frep("a.txt", "aaa", "b", true, true), Ok("a.txt".into()), "fr.no.match");
    eq!(frep("aaaa.txt", "aa", "b", true, true), Ok("bb.txt".into()), "fr.non.overlap");

    /* ---- regex compile / errors ---- */
    err!(compile_regex("", false), "rx.empty");
    err!(compile_regex("(", false), "rx.unclosed.group");
    err!(compile_regex("a)", false), "rx.unmatched.group");
    err!(compile_regex("[abc", false), "rx.unclosed.class");
    err!(compile_regex("*a", false), "rx.missing.atom");
    err!(compile_regex("a**", false), "rx.double.quant");
    err!(compile_regex("a{65}", false), "rx.quant.big");
    err!(compile_regex("a{3,2}", false), "rx.quant.order");
    err!(compile_regex("a{2", false), "rx.quant.close");
    err!(compile_regex("a{}", false), "rx.quant.empty");
    err!(compile_regex("(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)", false), "rx.too.many.groups");
    err!(compile_regex("a\\1", false), "rx.backref");
    err!(compile_regex("[z-a]", false), "rx.bad.range");
    err!(compile_regex("a\\", false), "rx.trailing.backslash");
    err!(compile_regex("(?=a)", false), "rx.lookahead.unsupported");
    ok!(compile_regex("(?:ab)+", false).is_ok(), "rx.noncapture.ok");
    ok!(compile_regex("a{0,64}", false).is_ok(), "rx.quant.max.ok");

    /* ---- regex rename cases ---- */
    eq!(rx("IMG_001.jpg", "^IMG_(\\d+)$", "photo_$1", false, true), Ok("photo_001.jpg".into()), "rx.capture");
    eq!(rx("IMG_001.JPG", "IMG_(\\d+)\\.JPG", "pic_$1.png", false, false), Ok("pic_001.png".into()), "rx.fullname");
    eq!(rx("foo-bar.txt", "(.+)-(.+)", "$2_$1", false, true), Ok("bar_foo.txt".into()), "rx.swap");
    eq!(rx("baac.txt", "a+", "[$0]", false, true), Ok("b[aa]c.txt".into()), "rx.whole.capture");
    eq!(rx("baac.txt", "a+", "<$&>", false, true), Ok("b<aa>c.txt".into()), "rx.amp");
    eq!(rx("b.txt", "(a)?b", "X$1", false, true), Ok("X.txt".into()), "rx.optional.unset");
    eq!(rx("a.b.txt", "\\.", "_", false, true), Ok("a_b.txt".into()), "rx.escape.dot");
    eq!(rx("x.txt", "x", "$$", false, true), Ok("$.txt".into()), "rx.dollar.literal");
    eq!(rx("dogs.txt", "(cat|dog)s?", "pet", false, true), Ok("pet.txt".into()), "rx.alt.dog");
    eq!(rx("cat.txt", "(cat|dog)s?", "pet", false, true), Ok("pet.txt".into()), "rx.alt.cat");
    eq!(rx("abcXYZ.txt", "[a-c]+", "X", false, true), Ok("XXYZ.txt".into()), "rx.class.range");
    eq!(rx("a1b2.txt", "[^0-9]+", "_", false, true), Ok("_1_2.txt".into()), "rx.class.neg");
    eq!(rx("IMG_12.png", "img_(\\d+)", "p_$1", true, true), Ok("p_12.png".into()), "rx.icase");
    eq!(rx("IMG_12.png", "img_(\\d+)", "p_$1", false, true), Ok("IMG_12.png".into()), "rx.case.sensitive");
    eq!(rx("aaa.txt", "^a", "X", false, true), Ok("Xaa.txt".into()), "rx.bol");
    eq!(rx("baa.txt", "a$", "X", false, true), Ok("baX.txt".into()), "rx.eol");
    eq!(rx("aaaa.txt", "a{2,3}", "X", false, true), Ok("Xa.txt".into()), "rx.brace.greedy");
    eq!(rx("aaaa.txt", "a{2,3}?", "X", false, true), Ok("XX.txt".into()), "rx.brace.lazy");
    eq!(rx("aaaa.txt", "a{2}", "X", false, true), Ok("XX.txt".into()), "rx.brace.exact");
    eq!(rx("aaaa.txt", "a{1,}", "X", false, true), Ok("X.txt".into()), "rx.brace.open");
    eq!(rx("b.txt", "^a{0}b$", "X", false, true), Ok("X.txt".into()), "rx.brace.zero");
    eq!(rx("ababab.txt", "(ab)+", "X", false, true), Ok("X.txt".into()), "rx.group.repeat");
    eq!(rx("中文.txt", ".", "_", false, true), Ok("__.txt".into()), "rx.dot.utf8");
    eq!(rx("中中a.txt", "中+", "X", false, true), Ok("Xa.txt".into()), "rx.utf8.quant");
    eq!(rx("a1b22c.txt", "\\d+", "#", false, true), Ok("a#b#c.txt".into()), "rx.digit.class");
    eq!(rx("hello world.txt", "\\w+", "W", false, true), Ok("W W.txt".into()), "rx.word.class");
    eq!(rx("a b.txt", "\\s", "_", false, true), Ok("a_b.txt".into()), "rx.space.class");
    eq!(rx("a_b.txt", "[\\W]", "-", false, true), Ok("a_b.txt".into()), "rx.neg.word.ascii.keep");
    eq!(rx("a b.txt", "[\\W]", "-", false, true), Ok("a-b.txt".into()), "rx.neg.word.ascii");
    eq!(rx("a.txt", "^", "pre_", false, true), Ok("pre_a.txt".into()), "rx.empty.bol");
    eq!(rx("b.txt", "a*", "X", false, true), Ok("XbX.txt".into()), "rx.empty.matches");
    eq!(rx("a.txt", "a", "$x", false, true), Ok("$x.txt".into()), "rx.unknown.dollar");
    eq!(rx("foo_bar.txt", "(\\w+)", "$0_$1", false, true), Ok("foo_bar_foo_bar.txt".into()), "rx.whole.and.group");
    eq!(rx("foo.txt", "(o)", "x$2", false, true), Err("替换引用了不存在的捕获组"), "rx.unknown.group");
    eq!(rx("foo.txt", "(o)", "($1)", false, true), Ok("f(o)(o).txt".into()), "rx.repl.parens");
    eq!(rx("a.txt", "a", "x/y", false, true), Err("替换文本含非法字符"), "rx.bad.repl");
    eq!(rx("README", "README", "", false, true), Err("目标文件名为空"), "rx.result.empty");
    eq!(rx("a.txt", "a", "", false, true), Ok(".txt".into()), "rx.result.hidden");

    let re = compile_regex("(\\d+)-(\\w+)", false).unwrap();
    let mut out = [0u8; 80];
    let n = regex_apply_name(&re, "12-ab.txt", "$2:$1", true, &mut out).unwrap();
    eq!(String::from_utf8(out[..n].to_vec()).unwrap(), "ab:12.txt".to_string(), "rx.apply.compiled");
    eq!(re.find("xx12-ab", 0).unwrap().map(|m| (m.start, m.end)), Some((2, 7)), "rx.find");
    eq!(re.find("xx12-ab", 7).unwrap().map(|m| (m.start, m.end)), None, "rx.find.end");

    /* ---- batch conflict resolution ---- */
    {
        let orig = ["a.txt", "b.txt", "c.txt"];
        let r = resolve(&orig, &[Some("x.txt"), Some("x.txt"), Some("y.txt")], &[true, true, true]);
        eq!(r.0[0], PLAN_ERROR, "conflict.dup.first");
        eq!(r.0[1], PLAN_ERROR, "conflict.dup.second");
        eq!(r.0[2], PLAN_RENAME, "conflict.dup.clean");
        eq!(r.2[0], "批量内有重名目标", "conflict.dup.note");
    }
    {
        let orig = ["a.txt", "b.txt"];
        let r = resolve(&orig, &[Some("X.TXT"), Some("x.TXT")], &[true, true]);
        eq!(r.0[0], PLAN_ERROR, "conflict.ci.dup.first");
        eq!(r.0[1], PLAN_ERROR, "conflict.ci.dup.second");
        eq!(r.2[0], "批量内有重名目标", "conflict.ci.dup.note");
    }
    {
        let orig = ["a.txt", "b.txt", "c.txt"];
        let r = resolve(&orig, &[Some("c.txt"), Some("d.txt"), Some("c2.txt")], &[true, true, false]);
        eq!(r.0[0], PLAN_ERROR, "conflict.exists.unselected");
        eq!(r.2[0], "目标已存在", "conflict.exists.note");
        eq!(r.0[1], PLAN_RENAME, "conflict.exists.other");
        eq!(r.0[2], PLAN_SKIP, "conflict.unselected.skip");
    }
    {
        /* 交换与轮换：目标名是另一行的旧名，允许批量内完成。 */
        let orig = ["a.txt", "b.txt"];
        let r = resolve(&orig, &[Some("b.txt"), Some("a.txt")], &[true, true]);
        eq!(r.0[0], PLAN_RENAME, "conflict.swap.first");
        eq!(r.0[1], PLAN_RENAME, "conflict.swap.second");
        let orig = ["a", "b", "c"];
        let r = resolve(&orig, &[Some("b"), Some("c"), Some("a")], &[true, true, true]);
        eq!(r.0, vec![PLAN_RENAME, PLAN_RENAME, PLAN_RENAME], "conflict.rotate");
    }
    {
        /* 仅改大小写：不与自己原来的名字冲突。 */
        let orig = ["foo.txt"];
        let r = resolve(&orig, &[Some("FOO.txt")], &[true]);
        eq!(r.0[0], PLAN_RENAME, "conflict.case.only");
        /* 但保留原名的另一项会挡住它。 */
        let orig = ["foo.txt", "FOO.txt"];
        let r = resolve(&orig, &[Some("FOO.txt"), None], &[true, true]);
        eq!(r.0[0], PLAN_ERROR, "conflict.case.exists");
        eq!(r.2[0], "目标已存在", "conflict.case.exists.note");
    }
    {
        let orig = ["a.txt", "b.txt"];
        let r = resolve(&orig, &[None, Some("x.txt")], &[true, true]);
        eq!(r.0[0], PLAN_ERROR, "conflict.error.kept");
        eq!(r.0[1], PLAN_RENAME, "conflict.error.other");
        let r = resolve(&orig, &[Some("a.txt"), Some("z.txt")], &[true, true]);
        eq!(r.0[0], PLAN_UNCHANGED, "conflict.unchanged.kept");
        eq!(r.0[1], PLAN_RENAME, "conflict.unchanged.other");
    }

    println!("{} checks, {} failures", checks, fails);
    if fails > 0 {
        std::process::exit(1);
    }
}
