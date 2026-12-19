//! 断行机会：哪两个相邻字符之间可以断开。
//!
//! 浏览器的 `wrap()` 是「贪心按词折行」：词之间靠空格断开。中文没有空格，
//! 一整段正文就是一个「词」，于是放不下时整段被挪到下一行——列表记号
//! `a.` / `9.` 独占一行、正文从第二行才开始，一行右边空出一大片。真浏览器
//! 对 CJK 是逐字可断的（BREAK-OPPORTUNITY 在每两个汉字之间），对拉丁词只在
//! 空格、连字符、斜杠处断。
//!
//! 这里只回答「这两个字符之间能不能断」，外加一个在「放不下的词」里找最大
//! 合法断点的 `cut_fill()`；宽度测量由调用方以闭包传入（浏览器传
//! `measured()`，宿主机用例传一张假字宽表），所以这是纯字节逻辑，用例
//! `scripts/browser-break-selftest.rs` 编译的就是这份。
//!
//! 两条排版规则：避头点（`。，、）」` 不能出现在行首）与避尾点（`（「《`
//! 不能留在行尾）。真浏览器的避头尾规则是一整张表，这里只收紧到中日文常用
//! 的那几个——再宽就需要 UAX #14 的完整表，而字体里能画的也就这些。

/// UTF-8 序列长度；非法首字节返回 0。
pub fn seq_len(b: u8) -> usize {
    if b < 0x80 {
        1
    } else if b & 0xE0 == 0xC0 {
        2
    } else if b & 0xF0 == 0xE0 {
        3
    } else if b & 0xF8 == 0xF0 {
        4
    } else {
        0
    }
}

/// 解码 `src[i]` 处的一个字符，返回 (码位, 字节数)。坏字节返回 U+FFFD、1。
pub fn decode(src: &[u8], i: usize) -> (u32, usize) {
    if i >= src.len() {
        return (0, 0);
    }
    let b0 = src[i];

    if b0 < 0x80 {
        return (b0 as u32, 1);
    }
    let n = seq_len(b0);
    if n == 0 || i + n > src.len() {
        return (0xFFFD, 1);
    }
    let mut c = (b0 as u32) & (0xFF >> n);
    let mut k = 1;

    while k < n {
        let b = src[i + k];

        if b & 0xC0 != 0x80 {
            return (0xFFFD, 1);
        }
        c = (c << 6) | (b as u32 & 0x3F);
        k += 1;
    }
    (c, n)
}

/// `q` 前面那个字符的码位（`q` 必须是字符边界；否则按字节退到起点）。
pub fn char_before(src: &[u8], q: usize) -> u32 {
    let mut b = q;
    let mut guard = 0;

    while b > 0 && guard < 4 {
        b -= 1;
        if src[b] & 0xC0 != 0x80 {
            return decode(src, b).0;
        }
        guard += 1;
    }
    0
}

/// 宽字符：汉字、假名、谚文、全角标点。这些字之间的行内空隙就是断点。
pub fn is_wide(c: u32) -> bool {
    matches!(c,
        0x1100..=0x115F
        | 0x2E80..=0x303E
        | 0x3041..=0x33FF
        | 0x3400..=0x4DBF
        | 0x4E00..=0x9FFF
        | 0xA000..=0xA4CF
        | 0xAC00..=0xD7A3
        | 0xF900..=0xFAFF
        | 0xFE30..=0xFE4F
        | 0xFF00..=0xFF60
        | 0xFFE0..=0xFFE6
        | 0x20000..=0x2FFFD
        | 0x30000..=0x3FFFD
    )
}

/// 不能出现在行首的字符（避头点）。
pub fn no_break_before(c: u32) -> bool {
    matches!(c,
        0x3002 /* 。 */ | 0xFF0C /* ， */ | 0x3001 /* 、 */ | 0xFF1B /* ； */
        | 0xFF1A /* ： */ | 0xFF01 /* ！ */ | 0xFF1F /* ？ */
        | 0xFF09 /* ） */ | 0x3011 /* 】 */ | 0x300B /* 》 */ | 0x300D /* 」 */
        | 0x300F /* 』 */ | 0x3009 /* 〉 */ | 0x3015 /* 〕 */ | 0xFF5D /* ｝ */
        | 0xFF3D /* ］ */ | 0x201D /* ” */ | 0x2019 /* ’ */ | 0x2026 /* … */
        | 0x2014 /* — */ | 0xFF5E /* ～ */ | 0x00B7 /* · */ | 0x2103 /* ℃ */
        | 0x2E /* . */ | 0x2C /* , */ | 0x3A /* : */ | 0x3B /* ; */
        | 0x21 /* ! */ | 0x3F /* ? */ | 0x29 /* ) */ | 0x5D /* ] */
        | 0x7D /* } */ | 0x25 /* % */
    )
}

/// 不能留在行尾的字符（避尾点）。
pub fn no_break_after(c: u32) -> bool {
    matches!(c,
        0xFF08 /* （ */ | 0x3010 /* 【 */ | 0x300A /* 《 */ | 0x300C /* 「 */
        | 0x300E /* 『 */ | 0x3008 /* 〈 */ | 0x3014 /* 〔 */ | 0xFF5B /* ｛ */
        | 0xFF3B /* ［ */ | 0x201C /* “ */ | 0x2018 /* ‘ */
        | 0x28 /* ( */ | 0x5B /* [ */ | 0x7B /* { */
    )
}

/// 拉丁词内部的字符（字母、数字）：它们之间没有断点，整词一起走。
fn latin_word(c: u32) -> bool {
    (0x30..=0x39).contains(&c) || (0x41..=0x5A).contains(&c) || (0x61..=0x7A).contains(&c)
}

/// 这两个字符之间能否断行。
pub fn break_ok(prev: u32, next: u32) -> bool {
    if no_break_before(next) || no_break_after(prev) {
        return false;
    }
    /* 连字符、斜杠后面是断点：`foo-bar` 与 URL 的 `/path`。 */
    if prev == b'-' as u32 || prev == b'/' as u32 {
        return true;
    }
    /* 拉丁词内部不断。 */
    if latin_word(prev) && latin_word(next) {
        return false;
    }
    /* 汉字、假名、全角标点：逐字可断。 */
    if is_wide(prev) || is_wide(next) {
        return true;
    }
    false
}

/// 在「放不下的词」`[from, to)` 里找一个断点：返回最大的 `q > from`，使
/// `measure(src[start..q]) <= limit` 且 `q` 两侧可以断行。
///
/// `q == from` 不算：那等于「这个词整个挪到下一行」，本行还是空的。
/// 找不到合法断点（例如一整个拉丁单词）返回 None，调用方照旧把整词挪到
/// 下一行；`from <= start` 或 `from >= to` 也算无解。
pub fn cut_fill<F>(src: &[u8], start: usize, from: usize, to: usize, limit: i16, measure: F) -> Option<usize>
where
    F: Fn(&[u8]) -> i16,
{
    if from <= start || from >= to || to > src.len() {
        return None;
    }
    let mut best: Option<usize> = None;
    let mut prev = char_before(src, from);
    let mut q = from;

    while q < to {
        let (c, n) = decode(src, q);

        if n == 0 {
            break;
        }
        if measure(&src[start..q]) > limit {
            /* 宽度单调不减：后面只会更宽。 */
            break;
        }
        if break_ok(prev, c) && q > from {
            best = Some(q);
        }
        prev = c;
        q += n;
    }
    best
}
