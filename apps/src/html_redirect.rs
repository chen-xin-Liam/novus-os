//! `<meta http-equiv="refresh">` 与 `Refresh:` 头的解析。
//!
//! PHP 里 `header('Refresh: 0; url=…')` 和 Discuz/phpBB 那套「正在跳转…」页都
//! 走这条通道：响应本身是 200，跳转目标只写在正文的 meta 或响应头里。浏览器
//! 以前完全不看它，于是登录成功页、安装器、短链全都停在「正在跳转…」不动，
//! 用户只能自己把地址补全。这里只做纯字节解析，跳转由浏览器执行。
//!
//! 只认「立即跳转」（延迟 0）：没有定时器线程，延迟几秒的页面按规范也不该
//! 立刻跳；解析结果把延迟一并交回，让调用方自己决定。
//!
//! 纯字节逻辑，宿主机用例 scripts/browser-refresh-selftest.rs 编译的就是这份。

use crate::html_entity;

fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() {
        c + 32
    } else {
        c
    }
}

fn ci_eq(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| lower(*x) == lower(*y))
}

fn find_ci(hay: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if needle.is_empty() || from >= hay.len() {
        return None;
    }
    let mut i = from;
    while i + needle.len() <= hay.len() {
        if ci_eq(&hay[i..i + needle.len()], needle) {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn find_byte(hay: &[u8], b: u8, from: usize) -> Option<usize> {
    let mut i = from;
    while i < hay.len() {
        if hay[i] == b {
            return Some(i);
        }
        i += 1;
    }
    None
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

/// 解析 `Refresh` 值：`"0; url=/next"`、`"0;URL='/next'"`、`"3"`。
/// 返回 (延迟秒数, 目标)。没有 `url=` 时目标为空切片（延迟型刷新）。
pub fn parse_refresh(v: &[u8]) -> Option<(u32, &[u8])> {
    let v = trim(v);
    let mut i = 0usize;
    while i < v.len() && v[i].is_ascii_digit() {
        i += 1;
    }
    if i == 0 {
        return None; /* 没有延迟数字：这不是 Refresh 值 */
    }
    let mut delay: u32 = 0;
    for &b in &v[..i] {
        delay = delay.saturating_mul(10).saturating_add((b - b'0') as u32);
        if delay > 86_400 {
            delay = 86_400; /* 一天的钳制：再大的数只用来判断"不是 0" */
        }
    }
    /* 小数秒（"0.5; url=…"）：规范允许，按"非零延迟"处理即可，跳过小数位。 */
    let mut j = i;
    if j + 1 < v.len() && v[j] == b'.' && v[j + 1].is_ascii_digit() {
        j += 1;
        while j < v.len() && v[j].is_ascii_digit() {
            j += 1;
        }
        if delay == 0 {
            delay = 1;
        }
    }
    i = j;

    while i < v.len() && (is_ws(v[i]) || v[i] == b';') {
        i += 1;
    }
    if i >= v.len() {
        return Some((delay, b""));
    }
    let rest = &v[i..];
    if rest.len() >= 3 && ci_eq(&rest[..3], b"url") {
        i += 3;
        while i < v.len() && is_ws(v[i]) {
            i += 1;
        }
        if i >= v.len() || v[i] != b'=' {
            return None; /* "url" 后面不是 '='：不是能用的值 */
        }
        i += 1;
    } else if rest[0] == b'=' {
        i += 1;
    } else {
        return None;
    }
    while i < v.len() && is_ws(v[i]) {
        i += 1;
    }
    if i >= v.len() {
        return None; /* "url=" 后面什么都没有 */
    }
    let q = v[i];
    if q == b'"' || q == b'\'' {
        let body = &v[i + 1..];
        let mut k = 0usize;
        while k < body.len() && body[k] != q {
            k += 1;
        }
        if k == 0 {
            return None;
        }
        Some((delay, &body[..k]))
    } else {
        let u = trim(&v[i..]);
        if u.is_empty() {
            return None;
        }
        Some((delay, u))
    }
}

/// 从标签的属性串里取某个属性的值（去引号、去两侧空白）。属性名大小写不敏感。
fn attr<'a>(tag: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let mut i = 0usize;
    while i < tag.len() {
        while i < tag.len() && (is_ws(tag[i]) || tag[i] == b'/') {
            i += 1;
        }
        let key = i;
        while i < tag.len() && !is_ws(tag[i]) && tag[i] != b'=' && tag[i] != b'>' && tag[i] != b'/' {
            i += 1;
        }
        let key_end = i;
        while i < tag.len() && is_ws(tag[i]) {
            i += 1;
        }
        if i >= tag.len() || tag[i] != b'=' {
            /* 无值属性（如 `nowrap`）：继续找下一个 */
            if key_end == key {
                i += 1;
            }
            continue;
        }
        i += 1;
        while i < tag.len() && is_ws(tag[i]) {
            i += 1;
        }
        if i >= tag.len() {
            return None;
        }
        let val: &[u8];
        if tag[i] == b'"' || tag[i] == b'\'' {
            let q = tag[i];
            i += 1;
            let vs = i;
            while i < tag.len() && tag[i] != q {
                i += 1;
            }
            val = &tag[vs..i];
            if i < tag.len() {
                i += 1;
            }
        } else {
            let vs = i;
            while i < tag.len() && !is_ws(tag[i]) && tag[i] != b'>' {
                i += 1;
            }
            val = &tag[vs..i];
        }
        if key_end > key && ci_eq(&tag[key..key_end], name) {
            return Some(val);
        }
    }
    None
}

/// 在正文里找第一个 `<meta http-equiv="refresh" content="0; url=…">`，把目标
/// 解码后写进 `out`，返回字节数。
///
/// 延迟不是 0 的 meta（"3; url=…"）不返回——那要真的等 3 秒，本浏览器没有
/// 定时器，立刻跳反而把用户没读完的页顶掉。
///
/// 属性值里的字符引用必须在这里解掉。属性值里的 `&` 按 HTML 只能写成
/// `&amp;`（`&#38;` 也行），所以带查询串的跳转页几乎一定是
/// `content="0; url=/p.php?id=3&amp;lang=zh"`。以前整段原样当地址用，
/// 请求行里带走的是 `id=3&amp;lang=zh`：服务器看到一个名叫 `amp;lang` 的参数，
/// 真正的 `lang` 丢了，跳转"成功"了但目标页内容不对（分页、语言、单点登录
/// 的 state 都靠这类参数）。`<a href>` 走的是 url::href_attr，早就解引用；
/// 只有 meta 这一路忘了，同一个页面里两条通道对同一串字节给出两种地址。
pub fn meta_target(html: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut from = 0usize;
    loop {
        let p = find_ci(html, b"<meta", from)?;
        let start = p + 5;
        /* 没有 '>' 说明文档在标签中间被截断（连接断在半个标签里）：半个标签
         * 里的 url= 不可信，宁可不跳也不要把用户送去拼错一半的地址。 */
        let end = match find_byte(html, b'>', start) {
            Some(e) => e,
            None => return None,
        };
        let tag = &html[start..end];
        if let (Some(eq), Some(content)) = (attr(tag, b"http-equiv"), attr(tag, b"content")) {
            if ci_eq(trim(eq), b"refresh") {
                if let Some((0, url)) = parse_refresh(content) {
                    if !url.is_empty() {
                        return decode_refs(url, out);
                    }
                }
            }
        }
        if end >= html.len() {
            return None;
        }
        from = end + 1;
    }
}

/// 属性值里的 `&amp;` / `&#38;` / `&#x26;`：解成字节写进 `out`。
///
/// 换行与制表符按属性值的规矩丢掉（和 html_tag 的 href 那条路一致）：地址
/// 中间的一个折行是排版，不是地址的一部分。`out` 装不下时返回 `None`——
/// 截断的地址会指向另一个资源，不如当作没有跳转目标。
fn decode_refs(value: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut n = 0usize;
    let mut i = 0usize;

    while i < value.len() {
        let b = value[i];
        if b == b'\t' || b == b'\r' || b == b'\n' {
            i += 1;
            continue;
        }
        if b == b'&' {
            if let Some((c, used)) = entity_at(&value[i..]) {
                let mut enc = [0u8; 4];
                let bytes = c.encode_utf8(&mut enc).as_bytes();
                if n + bytes.len() > out.len() {
                    return None;
                }
                out[n..n + bytes.len()].copy_from_slice(bytes);
                n += bytes.len();
                i += used;
                continue;
            }
        }
        if n + 1 > out.len() {
            return None;
        }
        out[n] = b;
        n += 1;
        i += 1;
    }
    Some(n)
}

/// `&…;` 在属性值里的那一小段。名字超过 10 字节的引用不存在（见
/// html_entity::decode 的上限），扫描窗口只开 12 字节。
fn entity_at(src: &[u8]) -> Option<(char, usize)> {
    if src.first() != Some(&b'&') {
        return None;
    }
    let semi = src.iter().take(12).position(|c| *c == b';')?;
    if semi < 2 {
        return None;
    }
    html_entity::decode(&src[1..semi]).map(|c| (c, semi + 1))
}
