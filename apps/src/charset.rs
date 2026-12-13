//! GB2312/GBK 正文解码。
//!
//! 中文 PHP 站至今大量按 GB2312/GBK 输出（Discuz、phpBB、老 CMS，以及
//! `header('Content-Type: text/html; charset=gb2312')` 这种最普通的写法）。
//! 这些页面的正文是 0x81..0xFE 的字节对，在浏览器里每一段都不是合法 UTF-8：
//! 排版按宽度量出来是 0，绘制时 `from_utf8` 又整段丢掉，于是整页只剩空白，
//! 连中文 `<title>` 都取不到、标题栏退化成主机名。
//!
//! 这里做两件事：
//!   * `declared()` 判断这份正文是不是 GB 系编码：先看响应头的 charset，
//!     头里没有再看正文开头几个 `<meta>` 标签（`<meta charset=gbk>` 和
//!     `<meta http-equiv=Content-Type content="…charset=gb2312">` 两种写法）；
//!   * `to_utf8()` 按 GB2312 码表把字节流转成 UTF-8。
//!
//! 码表是 `gbk_table.rs`（tools/gbk_table.py 生成），与
//! `tools/fontgen/fallback.py` 挑字形的来源一致：GB2312 一级 + 二级汉字与
//! 全角符号。GBK 扩展区（0x81..0xA0 行、0x40..0x7E 尾字节）不在表内——那要
//! 多 46 KB，而在普通网页上它只影响个别生僻字，这里统一答 '?'，不静默丢字。
//!
//! 纯字节逻辑，宿主机用例 scripts/browser-charset-selftest.rs 编译的就是这份。

/* The table is included by path so the host test can compile this file on its
 * own, without the rest of the no_std runtime: `cargo` builds the module under
 * the crate root, the test builds it as its own crate root. */
#[path = "gbk_table.rs"]
mod gbk_table;

use self::gbk_table::{FIRST_ROW, LAST_ROW, TABLE};

const COLS: usize = 94;

fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() {
        c + 32
    } else {
        c
    }
}

fn is_ws(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\r' || b == b'\n'
}

fn trim(s: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut b = s.len();
    while a < b && is_ws(s[a]) {
        a += 1;
    }
    while b > a && is_ws(s[b - 1]) {
        b -= 1;
    }
    &s[a..b]
}

fn ends_with_ci(s: &[u8], tail: &[u8]) -> bool {
    s.len() >= tail.len()
        && s[s.len() - tail.len()..]
            .iter()
            .zip(tail.iter())
            .all(|(a, b)| lower(*a) == lower(*b))
}

/// "gb2312" / "gbk" / "gb18030" / "x-gbk" / "csgb2312" / "cp936"：都按 GB2312
/// 码表读。GB18030 的超集部分解不出来（见文件头），但常见汉字一致。
pub fn is_gb_name(value: &[u8]) -> bool {
    let v = trim(value);
    let v = if v.len() >= 2 && (v[0] == b'"' || v[0] == b'\'') {
        trim(&v[1..v.len() - 1])
    } else {
        v
    };

    ends_with_ci(v, b"gb2312")
        || ends_with_ci(v, b"gbk")
        || ends_with_ci(v, b"gb18030")
        || ends_with_ci(v, b"cp936")
}

/// The value of the first `charset=` in `seg`, quoted or bare.
///
/// A bare value stops at `;`, `,`, whitespace, a quote or `>` - the characters
/// that separate it from the rest of a Content-Type value or a `<meta>` tag.
fn charset_value(seg: &[u8]) -> Option<&[u8]> {
    let mut i = 0usize;
    while i + 7 <= seg.len() {
        let hit = seg[i..i + 7]
            .iter()
            .zip(b"charset".iter())
            .all(|(a, b)| lower(*a) == *b);
        if !hit {
            i += 1;
            continue;
        }
        /* "charset" is only a parameter when an '=' follows it. Without one
         * ("charsets" in prose) the word is not a declaration at all. */
        let mut j = i + 7;
        while j < seg.len() && is_ws(seg[j]) {
            j += 1;
        }
        if j >= seg.len() || seg[j] != b'=' {
            i += 7;
            continue;
        }
        j += 1;
        while j < seg.len() && is_ws(seg[j]) {
            j += 1;
        }
        let quote = if j < seg.len() && (seg[j] == b'"' || seg[j] == b'\'') {
            let q = seg[j];
            j += 1;
            Some(q)
        } else {
            None
        };
        let value_start = j;
        while j < seg.len() {
            let c = seg[j];
            if let Some(q) = quote {
                if c == q {
                    break;
                }
            } else if is_ws(c) || c == b';' || c == b',' || c == b'>' || c == b'"' {
                break;
            }
            j += 1;
        }
        if j > value_start {
            return Some(&seg[value_start..j]);
        }
        i += 7;
    }
    None
}

/// Does this response say it is GB2312/GBK?
///
/// The `Content-Type` header wins when it names a charset at all: a server that
/// says `charset=utf-8` and then sends GBK bytes is a server bug, and guessing
/// past the declaration would mis-read every UTF-8 page that merely *mentions*
/// a charset in its body. Only when the header is silent is the body's own
/// `<meta>` consulted, and only inside a tag: scanning the whole prefix would
/// pick up "charset" in the visible prose.
pub fn declared(head: &[u8], body: &[u8]) -> bool {
    if let Some(v) = charset_value(head) {
        return is_gb_name(v);
    }

    let end = body.len().min(4096);
    let mut i = 0usize;
    while i < end {
        if body[i] != b'<' {
            i += 1;
            continue;
        }
        let Some(len) = body[i..end].iter().position(|c| *c == b'>') else {
            break;
        };
        if let Some(v) = charset_value(&body[i..i + len]) {
            return is_gb_name(v);
        }
        i += len + 1;
    }
    false
}

fn push_byte(out: &mut [u8], n: &mut usize, b: u8) {
    if *n < out.len() {
        out[*n] = b;
        *n += 1;
    }
}

fn push_char(out: &mut [u8], n: &mut usize, cp: u32) {
    let Some(ch) = char::from_u32(cp) else {
        push_byte(out, n, b'?');
        return;
    };
    let mut enc = [0u8; 4];
    for b in ch.encode_utf8(&mut enc).as_bytes() {
        push_byte(out, n, *b);
    }
}

/// One GB2312 point, or 0 when the code space has no character there.
fn lookup(hi: u8, lo: u8) -> u32 {
    if hi < FIRST_ROW || hi > LAST_ROW || lo < 0xA1 {
        return 0;
    }
    let idx = (hi - FIRST_ROW) as usize * COLS + (lo - 0xA1) as usize;
    if idx >= TABLE.len() {
        return 0;
    }
    TABLE[idx] as u32
}

/// Transcode GB2312/GBK bytes to UTF-8 in `out`, returning the bytes written.
///
/// ASCII passes through untouched. A byte pair GB2312 does not define (a GBK
/// extension character, or a broken pair on the wire) becomes '?' rather than
/// disappearing: a missing character should look missing, not silently shorten
/// the sentence. A lead byte with no trail byte - the body was cut, or the
/// server sent half a character - is dropped.
pub fn to_utf8(src: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;

    while i < src.len() {
        /* A character is at most three bytes here (the table is BMP), so this
         * is what keeps a short output buffer from ending on half a character:
         * a cut sequence would be invalid UTF-8 and vanish in the painter. */
        if n + 3 > out.len() {
            break;
        }
        let hi = src[i];
        if hi < 0x80 {
            push_byte(out, &mut n, hi);
            i += 1;
            continue;
        }
        if hi == 0x80 {
            /* CP936's single-byte Euro. */
            push_char(out, &mut n, 0x20AC);
            i += 1;
            continue;
        }
        if hi > 0xFE {
            /* Not a lead byte in any GB encoding. */
            push_byte(out, &mut n, b'?');
            i += 1;
            continue;
        }
        if i + 1 >= src.len() {
            break;
        }
        let lo = src[i + 1];
        if !(0x40..=0xFE).contains(&lo) || lo == 0x7F {
            /* Not a two-byte character: drop the lead byte, keep reading. */
            push_byte(out, &mut n, b'?');
            i += 1;
            continue;
        }
        let cp = lookup(hi, lo);
        if cp == 0 {
            push_byte(out, &mut n, b'?');
        } else {
            push_char(out, &mut n, cp);
        }
        i += 2;
    }
    n
}
