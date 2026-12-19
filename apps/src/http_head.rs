//! HTTP/1.x 响应头的分帧与字段读取（浏览器用）。
//!
//! 以前这三件事散在浏览器里，各自写了一遍 `find(raw, b"\r\n\r\n")`：
//! 状态行/正文偏移、`Location:`/`Refresh:`/`Content-Encoding:` 的取值、以及
//! `Set-Cookie` 的扫描。同一个"头在哪里结束"的判定重复三次，意味着任何一次
//! 取值的错都得在三个地方各修一次——历史上 `Location:` 的那个冒号判定就正是
//! 这么错了一遍，而它一条宿主机用例都没有，只有真访问一个会 302 的站点才看得
//! 见。
//!
//! 这里收成一份，同时补上一个真实的协议缺口：只认 `CRLFCRLF` 结尾的实现把
//! 只发 LF 的响应整条判成"响应不是 HTTP"，页面直接变成一条错误。RFC 9112
//! §2.2 明确允许收方把单个 LF 当作行结束符、并忽略它前面的 CR，主流浏览器
//! 都这么收；一些 CGI、嵌入式小服务器、以及手写 `header()` 的脚本确实发
//! `\n` 而不是 `\r\n`。所以分帧接受两种行结束，字段取值一律先裁掉行尾的 CR。
//!
//! 纯字节逻辑，宿主机用例 scripts/browser-head-selftest.rs 编译的就是这份。

fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() {
        c + 32
    } else {
        c
    }
}

fn starts_ci(hay: &[u8], needle: &[u8]) -> bool {
    hay.len() >= needle.len()
        && hay[..needle.len()]
            .iter()
            .zip(needle.iter())
            .all(|(a, b)| lower(*a) == lower(*b))
}

fn contains_ci(hay: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() || hay.len() < needle.len() {
        return false;
    }
    let mut i = 0usize;
    while i + needle.len() <= hay.len() {
        if starts_ci(&hay[i..], needle) {
            return true;
        }
        i += 1;
    }
    false
}

fn trim_cr(l: &[u8]) -> &[u8] {
    if l.last() == Some(&b'\r') {
        &l[..l.len() - 1]
    } else {
        l
    }
}

fn trim_blanks(s: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut b = s.len();

    while a < b && (s[a] == b' ' || s[a] == b'\t') {
        a += 1;
    }
    while b > a && (s[b - 1] == b' ' || s[b - 1] == b'\t' || s[b - 1] == b'\r') {
        b -= 1;
    }
    &s[a..b]
}

/// Where the head ends and the body starts: `(head_end, body_at)`.
///
/// A blank line terminates the head. It is recognised both as `CRLF CRLF`
/// (what every server sends) and as bare `LF LF` (RFC 9112 §2.2 lets a
/// recipient accept a single LF as a line terminator; some CGI and embedded
/// servers do send that). The old check was a plain search for `\r\n\r\n`,
/// so one such server turned into "响应不是 HTTP" with an empty page.
///
/// `head_end` excludes the terminator and its trailing CR, so callers can
/// split it on `\n` and read lines without stripping anything else.
pub fn head_end(raw: &[u8]) -> Option<(usize, usize)> {
    let mut i = 0usize;

    while i < raw.len() {
        if raw[i] != b'\n' {
            i += 1;
            continue;
        }
        if i + 1 < raw.len() && raw[i + 1] == b'\n' {
            let end = if i > 0 && raw[i - 1] == b'\r' { i - 1 } else { i };
            return Some((end, i + 2));
        }
        if i + 2 < raw.len() && raw[i + 1] == b'\r' && raw[i + 2] == b'\n' {
            let end = if i > 0 && raw[i - 1] == b'\r' { i - 1 } else { i };
            return Some((end, i + 3));
        }
        i += 1;
    }
    None
}

/// The head of the response that actually carries the answer, skipping the
/// `1xx` interim responses that may sit in front of it.
///
/// `103 Early Hints` is what made this necessary: a CDN or a modern reverse
/// proxy answers `103 Early Hints` (with `Link: rel=preload` headers) and then
/// the real `200` in the same byte stream. Every caller that read the *first*
/// head then saw `103` as the response, took the real status line and headers
/// as its body, and rendered them as the page. `100 Continue` (a server that
/// answers before the body arrives) and `102 Processing` have the same shape.
/// `101 Switching Protocols` is *not* interim - it hands the connection to
/// another protocol and is final for HTTP - so it is returned as-is.
///
/// Returns `(head_start, head_end, body_at)` with absolute offsets into `raw`,
/// so a caller can read the final response's headers and body without knowing
/// how many interim blocks came before. `None` when the stream is not HTTP at
/// all, or when it ends inside an interim response (nothing to show yet).
pub fn response_head(raw: &[u8]) -> Option<(usize, usize, usize)> {
    let mut at = 0usize;
    loop {
        let rest = &raw[at..];
        let (head_end, body_at) = head_end(rest)?;
        if !starts_ci(rest, b"HTTP/") {
            return None;
        }
        let code = status_code(&rest[..head_end])?;
        if (100..200).contains(&code) && code != 101 {
            at += body_at;
            if at >= raw.len() {
                return None; /* only interim responses so far */
            }
            continue;
        }
        return Some((at, at + head_end, at + body_at));
    }
}

/// The three-digit status code of a head, or `None` when the status line is
/// not three digits (a banner, a body-only fragment, a proxy error page).
fn status_code(head: &[u8]) -> Option<i32> {
    let mut i = 0usize;
    while i < head.len() && head[i] != b' ' && head[i] != b'\t' && head[i] != b'\r' {
        i += 1;
    }
    while i < head.len() && (head[i] == b' ' || head[i] == b'\t') {
        i += 1;
    }
    let digits_at = i;
    let mut code = 0i32;
    while i < head.len() && head[i].is_ascii_digit() {
        code = code * 10 + (head[i] - b'0') as i32;
        i += 1;
    }
    if i - digits_at != 3 || !(100..=999).contains(&code) {
        return None;
    }
    Some(code)
}

/// Status line plus the framing the browser needs: `(code, body_at, chunked)`.
///
/// A head that does not start with `HTTP/` is not a response at all (`None`),
/// and so is one whose status field is not three digits: a proxy that answers
/// with a banner, or a body-only fragment, must not be rendered as a page with
/// weird bytes under a "Done" status.
///
/// `1xx` interim responses in front of the real one are skipped (see
/// `response_head`); `body_at` and `chunked` belong to the final response.
pub fn split(raw: &[u8]) -> Option<(i32, usize, bool)> {
    let (head_start, head_end_at, body_at) = response_head(raw)?;
    let head = &raw[head_start..head_end_at];
    let code = status_code(head)?;
    let chunked = head.split(|c| *c == b'\n').any(|l| {
        let l = trim_cr(l);
        starts_ci(l, b"transfer-encoding:") && contains_ci(l, b"chunked")
    });
    Some((code, body_at, chunked))
}

/// The value of the first header called `name`, trimmed like a client is
/// expected to (RFC 9110 §5.5: optional whitespace around the value).
///
/// `name` carries its colon (`"location:"`), so the match is the whole prefix.
/// Comparing `line[name.len()]` against ':' instead - the first version - looked
/// one byte past the field name, found the space before the value, and read
/// every `Location` as absent.
pub fn value<'a>(raw: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let (head_start, head_end_at, _) = response_head(raw)?;
    let head = &raw[head_start..head_end_at];
    let mut lines = head.split(|c| *c == b'\n');

    let _ = lines.next(); /* status line */
    for line in lines {
        let line = trim_cr(line);
        if starts_ci(line, name) {
            return Some(trim_blanks(&line[name.len()..]));
        }
    }
    None
}

/// A response whose whole content is "the bytes you want are over there":
/// `(code, Location)` for the followable redirect statuses, `None` otherwise.
///
/// The document loader already followed redirects, but the stylesheet/script
/// loader stopped at the first non-200 and parsed the redirect stub as CSS -
/// sites that serve their assets through a CDN or an http->https front end
/// rendered unstyled, with nothing in the status bar to say so. The decision
/// "is this a redirect?" belongs here so both loaders and the host test read
/// it the same way.
///
/// `301`, `302`, `303`, `307` and `308` are the codes a client may follow
/// without inventing semantics. `300` offers a choice in its body instead of a
/// single target, `304` carries no body and no target (it is a cache
/// revalidation answer), `305` is deprecated and `306` is unused: following any
/// of them would fetch something the server did not name. A redirect without a
/// usable `Location` is not followable either - the caller stops rather than
/// requesting the same address again.
pub fn redirect(raw: &[u8]) -> Option<(i32, &[u8])> {
    let (code, _, _) = split(raw)?;

    if !matches!(code, 301 | 302 | 303 | 307 | 308) {
        return None;
    }
    let loc = value(raw, b"location:")?;
    if loc.is_empty() {
        return None;
    }
    Some((code, loc))
}
