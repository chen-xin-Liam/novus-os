//! 宿主机用例：断行机会 `apps/src/html_break.rs`（浏览器 `wrap()` 折行用
//! 的同一份代码）。
//!
//! 回归目标是一个具体现象：列表项正文是一整段没有空格的中文时，`wrap()`
//! 把「一整段」当成一个放不下的词整段挪到下一行，`a.` / `9.` 独占一行、
//! 正文从第二行才开始，右边空出一大片。汉字之间本来就可以断，`cut_fill()`
//! 就是去找那个断点。
//!
//! 宽度用假字宽表（ASCII 8px、宽字符 16px），不依赖字体表。
//! 编译方式见 scripts/browser-break-selftest.sh。

#[path = "../apps/src/html_break.rs"]
mod html_break;

use html_break::*;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn ok(&mut self, name: &str, cond: bool, got: &str) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("FAIL {}: got {}", name, got);
        }
    }
}

/// 假字宽表：每个码位 8px（ASCII）或 16px（宽字符）。
fn w(s: &[u8]) -> i16 {
    let mut i = 0;
    let mut total = 0i16;

    while i < s.len() {
        let (c, n) = decode(s, i);
        total += if c < 0x80 { 8 } else { 16 };
        i += if n == 0 { 1 } else { n };
    }
    total
}

fn cp(c: char) -> u32 {
    c as u32
}

fn main() {
    let mut r = Runner::new();

    /* ---- 1. decode / seq_len ---- */
    let cn = "中文".as_bytes();
    let (c0, n0) = decode(cn, 0);
    r.ok("decode 中 = U+4E2D", c0 == 0x4E2D, &format!("{:X}", c0));
    r.ok("decode 中 = 3 bytes", n0 == 3, &format!("{}", n0));
    let (c1, _) = decode(cn, 3);
    r.ok("decode 文 = U+6587", c1 == 0x6587, &format!("{:X}", c1));
    r.ok("decode 坏首字节 = U+FFFD", decode(&[0xFF, 0x41], 0).0 == 0xFFFD, "replacement");
    r.ok("decode 截断序列 = U+FFFD", decode(&[0xE4, 0xB8], 0).0 == 0xFFFD, "replacement");
    r.ok("decode 末尾 = (0,0)", decode(cn, 6) == (0, 0), "end");
    r.ok("seq_len ascii", seq_len(b'A') == 1, "1");
    r.ok("seq_len 3 字节", seq_len(0xE4) == 3, "3");

    /* ---- 2. break_ok：汉字逐字可断，拉丁词内部不断 ---- */
    r.ok("中|文 可断", break_ok(cp('中'), cp('文')), "");
    r.ok("中|。 不可断（避头点）", !break_ok(cp('中'), cp('。')), "");
    r.ok("中|， 不可断", !break_ok(cp('中'), cp('，')), "");
    r.ok("。|中 可断", break_ok(cp('。'), cp('中')), "");
    r.ok("「|中 不可断（避尾点）", !break_ok(cp('「'), cp('中')), "");
    r.ok("（|中 不可断", !break_ok(cp('（'), cp('中')), "");
    r.ok("中|（ 可断", break_ok(cp('中'), cp('（')), "");
    r.ok("a|b 不断", !break_ok(cp('a'), cp('b')), "");
    r.ok("1|2 不断", !break_ok(cp('1'), cp('2')), "");
    r.ok("a|中 可断", break_ok(cp('a'), cp('中')), "");
    r.ok("中|a 可断", break_ok(cp('中'), cp('a')), "");
    r.ok("-|b 可断", break_ok(cp('-'), cp('b')), "");
    r.ok("/|p 可断", break_ok(cp('/'), cp('p')), "");
    r.ok("a|. 不可断", !break_ok(cp('a'), cp('.')), "");
    r.ok("A|B 不断", !break_ok(cp('A'), cp('B')), "");
    r.ok("中| 可断", break_ok(cp('中'), 0x20), "");
    r.ok("is_wide 中", is_wide(cp('中')), "");
    r.ok("is_wide か", is_wide(cp('か')), "");
    r.ok("is_wide A 否", !is_wide(cp('A')), "");

    /* ---- 3. cut_fill：把「a. 」后面的整段中文填满本行 ---- */
    /* 这一行就是真实现场：记号 `a. ` 只占 24px，后面 16 个汉字 256px。
     * 行宽 200px 时旧实现只留下记号（24px），新实现要填到接近 200px。 */
    let line = "a. 这是一整段没有空格的中文正文内容".as_bytes();
    let to = line.len();
    let cut = cut_fill(line, 0, 3, to, 200, w);

    r.ok("整段中文有断点", cut.is_some(), "None");
    if let Some(k) = cut {
        r.ok("断点在记号之后", k > 3, &format!("{}", k));
        r.ok("断点不越界", w(&line[0..k]) <= 200, &format!("{}", w(&line[0..k])));
        r.ok(
            "把本行填满（剩余不足一个字）",
            w(&line[0..k]) > 200 - 16,
            &format!("{}", w(&line[0..k])),
        );
        r.ok("断点落在字符边界", seq_len(line[k]) != 0, &format!("{}", k));
        /* 断点前必须是宽字符，不能是空格或记号后的半角句点 */
        r.ok("断点前是汉字", char_before(line, k) >= 0x4E00, &format!("{:X}", char_before(line, k)));
        /* 后面还能继续排：剩下的正文从断点开始 */
        r.ok("剩余正文非空", k < to, &format!("{}", k));
    }

    /* 行宽只够一个字：也必须前进一个字符，不能返回 None 让调用方死循环。 */
    let tiny = cut_fill(line, 0, 3, to, 40, w);
    r.ok("窄行仍给出断点", tiny == Some(6), &format!("{:?}", tiny));

    /* 连一个汉字都放不下（行宽 30：记号 24 + 汉字 16 > 30）时，不许返回
     * 「只到 from」的断点——那正是旧行为：记号独占一行。 */
    r.ok(
        "放不下一个字时返回 None",
        cut_fill(line, 0, 3, to, 30, w).is_none(),
        &format!("{:?}", cut_fill(line, 0, 3, to, 30, w)),
    );

    /* 避头点：断点前一格若是「。」，断点必须往前挪，不能把「。」顶到行首。 */
    let period = "12 中文。后面还有字".as_bytes();
    if let Some(k) = cut_fill(period, 0, 3, period.len(), 72, w) {
        let next = decode(period, k).0;
        r.ok("行首不是「。」", next != cp('。'), &format!("{:X}", next));
        r.ok("断点没退到记号里", k > 3, &format!("{}", k));
    } else {
        r.ok("句号行有断点", false, "None");
    }

    /* 拉丁单词内部没有断点：整词挪到下一行（旧行为保持）。 */
    let latin = "a. internationalization".as_bytes();
    r.ok(
        "拉丁词内部不断",
        cut_fill(latin, 0, 3, latin.len(), 100, w).is_none(),
        "should be None",
    );

    /* 连字符、斜杠是断点，长 URL 能被填满而不是整串掉下去。 */
    let url = "x https://example.com/path/to/file".as_bytes();
    let uc = cut_fill(url, 0, 2, url.len(), 96, w);
    r.ok("URL 有断点", uc.is_some(), "None");
    if let Some(k) = uc {
        r.ok("URL 断点在 / 或 - 之后", matches!(char_before(url, k), 0x2F | 0x2D), &format!("{:X}", char_before(url, k)));
        r.ok("URL 断点不超宽", w(&url[0..k]) <= 96, &format!("{}", w(&url[0..k])));
    }

    /* 参数边界：from 在 start 之前、from 越过 to、to 越界都返回 None。 */
    r.ok("from <= start 返回 None", cut_fill(line, 3, 3, to, 200, w).is_none(), "Some");
    r.ok("from >= to 返回 None", cut_fill(line, 0, to, to, 200, w).is_none(), "Some");
    r.ok("to 越界返回 None", cut_fill(line, 0, 3, to + 5, 200, w).is_none(), "Some");

    /* ---- 4. 用假字宽表模拟 wrap 的填行，确认记号不再独占一行 ---- */
    /* 旧逻辑：词放不下就 break，本行只剩 `a.`；新逻辑：cut_fill 填到 200px。 */
    let mut filled = 3usize;
    if let Some(k) = cut_fill(line, 0, 3, to, 200, w) {
        filled = k;
    }
    r.ok("首行不再只有记号", filled > 3 + 3 * 6, &format!("{} bytes", filled));
    r.ok("首行宽度接近行宽", w(&line[0..filled]) >= 168, &format!("{} px", w(&line[0..filled])));

    println!("html-break: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
