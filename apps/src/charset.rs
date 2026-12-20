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
        /* `accept-charset`, `data-charset`, `xcharset` are other names: the
         * word only declares an encoding when it stands alone. `<form
         * accept-charset="gbk">` on a UTF-8 page is about form submission, and
         * taking it as a page declaration turned every such page into mojibake. */
        if i > 0 {
            let p = seg[i - 1];
            if p.is_ascii_alphanumeric() || p == b'-' || p == b'_' {
                i += 7;
                continue;
            }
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

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| lower(*x) == lower(*y))
}

/// First position of `needle` in `hay` at or after `from`, ASCII case-insensitive.
fn find_ci(hay: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if needle.is_empty() || hay.len() < needle.len() {
        return None;
    }
    let last = hay.len() - needle.len();
    let mut i = from;
    while i <= last {
        if eq_ci(&hay[i..i + needle.len()], needle) {
            return Some(i);
        }
        i += 1;
    }
    None
}

/// Element name of `tag` (which starts at `<` and ends before `>`), and whether
/// it is an end tag.
fn tag_name(tag: &[u8]) -> (&[u8], bool) {
    let mut j = 1usize;
    let mut close = false;
    if j < tag.len() && tag[j] == b'/' {
        close = true;
        j += 1;
    }
    let s = j;
    while j < tag.len() && (tag[j].is_ascii_alphanumeric() || tag[j] == b'-' || tag[j] == b':') {
        j += 1;
    }
    (&tag[s..j], close)
}

/// Does this response say it is GB2312/GBK?
///
/// The `Content-Type` header wins when it names a charset at all: a server that
/// says `charset=utf-8` and then sends GBK bytes is a server bug, and guessing
/// past the declaration would mis-read every UTF-8 page that merely *mentions*
/// a charset in its body. Only when the header is silent is the body's own
/// `<meta>` consulted.
///
/// Inside the body only a real `<meta …>` start tag counts, and the scan skips
/// comments and the raw text of `<script>`/`<style>`/`<textarea>`/`<title>`.
/// Anything looser reads attributes and source text as declarations: a UTF-8
/// page carrying `<form accept-charset="gbk">`, `<div data-charset=gbk>`,
/// `<!-- … charset=gbk -->` or a `"<meta charset=gbk>"` string in a script was
/// decoded as GBK, which turns the whole page into mojibake.
pub fn declared(head: &[u8], body: &[u8]) -> bool {
    if let Some(v) = charset_value(head) {
        return is_gb_name(v);
    }

    let end = body.len().min(4096);
    let body = &body[..end];
    let mut i = 0usize;
    while i < end {
        if body[i] != b'<' {
            i += 1;
            continue;
        }
        /* Comment: prose until `-->`, even if it is shaped like a tag. */
        if body[i..].starts_with(b"<!--") {
            match find_ci(body, b"-->", i + 4) {
                Some(p) => {
                    i = p + 3;
                    continue;
                }
                None => break,
            }
        }
        let Some(len) = body[i..].iter().position(|c| *c == b'>') else {
            break;
        };
        let tag = &body[i..i + len];
        let (name, close) = tag_name(tag);
        /* Raw text elements: their content is text, not markup. */
        if !close
            && (eq_ci(name, b"script")
                || eq_ci(name, b"style")
                || eq_ci(name, b"textarea")
                || eq_ci(name, b"title"))
        {
            let closing = [
                b'<', b'/', name[0] | 0x20, name[1] | 0x20, name[2] | 0x20, name[3] | 0x20,
            ];
            match find_ci(body, &closing, i + len + 1) {
                Some(p) => {
                    i = p + closing.len();
                    continue;
                }
                None => break,
            }
        }
        if !close && eq_ci(name, b"meta") {
            if let Some(v) = charset_value(tag) {
                return is_gb_name(v);
            }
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

/* ------------------------------------------------------------------ */
/* Byte order marks                                                    */
/* ------------------------------------------------------------------ */

/// No byte order mark at the front of the body.
pub const BOM_NONE: u8 = 0;
/// `EF BB BF` — UTF-8. The bytes are a zero-width no-break space once decoded,
/// so leaving them in front of the page puts one invisible character (one cell
/// of the font) before the first line of text.
pub const BOM_UTF8: u8 = 1;
/// `FF FE` — UTF-16 little endian.
pub const BOM_UTF16LE: u8 = 2;
/// `FE FF` — UTF-16 big endian.
pub const BOM_UTF16BE: u8 = 3;

/// Which byte order mark `b` starts with.
///
/// This matters because every Windows editor that saves "Unicode" writes one,
/// and the pages a Novus machine is shown most often are files copied from a
/// Windows disk: a UTF-16 page has no 0x00-free bytes to speak of, so the UTF-8
/// renderer turns the whole document into a wall of mojibake, and a UTF-8 BOM is
/// decoded as U+FEFF — a character with no glyph, which still takes a cell and
/// pushes the first line of the page one character to the right.
pub fn bom(b: &[u8]) -> u8 {
    if b.len() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF {
        return BOM_UTF8;
    }
    if b.len() >= 2 && b[0] == 0xFF && b[1] == 0xFE {
        return BOM_UTF16LE;
    }
    if b.len() >= 2 && b[0] == 0xFE && b[1] == 0xFF {
        return BOM_UTF16BE;
    }
    BOM_NONE
}

/// How many bytes `bom()` consumed at the front of `src`.
pub fn bom_len(kind: u8) -> usize {
    match kind {
        BOM_UTF8 => 3,
        BOM_UTF16LE | BOM_UTF16BE => 2,
        _ => 0,
    }
}

/// Transcode UTF-16 (either endianness) to UTF-8 in `out`, returning the bytes
/// written. `src` must already be past the BOM.
///
/// Surrogate pairs are combined. A lone surrogate (a body cut in half, or a
/// broken encoder) becomes U+FFFD — the replacement character, which is what the
/// renderer already prints for an unrepresentable byte: a missing character has
/// to look missing rather than silently shorten the line. An odd trailing byte
/// is dropped, because half a unit is not a character. Output never ends inside
/// a UTF-8 sequence: a character that does not fit is not written at all.
pub fn utf16_to_utf8(src: &[u8], big_endian: bool, out: &mut [u8]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;

    while i + 1 < src.len() {
        let unit = if big_endian {
            ((src[i] as u16) << 8) | src[i + 1] as u16
        } else {
            ((src[i + 1] as u16) << 8) | src[i] as u16
        };
        i += 2;
        let cp: u32;
        if (0xD800..=0xDBFF).contains(&unit) {
            if i + 1 < src.len() {
                let lo = if big_endian {
                    ((src[i] as u16) << 8) | src[i + 1] as u16
                } else {
                    ((src[i + 1] as u16) << 8) | src[i] as u16
                };
                if (0xDC00..=0xDFFF).contains(&lo) {
                    cp = 0x10000u32
                        + (((unit as u32) - 0xD800u32) << 10)
                        + ((lo as u32) - 0xDC00u32);
                    i += 2;
                } else {
                    cp = 0xFFFDu32;
                }
            } else {
                cp = 0xFFFDu32;
            }
        } else if (0xDC00..=0xDFFF).contains(&unit) {
            cp = 0xFFFDu32; /* a low surrogate with no high one before it */
        } else {
            cp = unit as u32;
        }
        let Some(ch) = char::from_u32(cp) else {
            /* Not reachable for the code points above; keep the rule anyway. */
            if n + 3 > out.len() {
                break;
            }
            push_byte(out, &mut n, b'?');
            continue;
        };
        let mut enc = [0u8; 4];
        let bytes = ch.encode_utf8(&mut enc).as_bytes();
        if n + bytes.len() > out.len() {
            break;
        }
        for b in bytes {
            push_byte(out, &mut n, *b);
        }
    }
    n
}
