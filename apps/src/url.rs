//! URL splitting and resolution for the browser.
//!
//! These functions used to live inside `bin/browser.rs`, where the only way to
//! exercise them was to boot the desktop and click. `scripts/browser-url-selftest.rs`
//! compiles this file on its own and drives it with the wire shapes that broke
//! before: a query-only page, a fragment-only link, a scheme-relative redirect,
//! dot segments and a relative link on a page whose path is empty.
//!
//! Nothing here touches the window manager, the network or the allocator, so
//! the file is also small enough to keep the resolution rules in one place.

use crate::html_entity;

/// Longest address the address bar and the history entries hold, NUL included.
pub const URL_MAX: usize = 200;
pub const PORT_HTTPS: u16 = 443;
pub const PORT_HTTP: u16 = 80;

pub fn strip_prefix_ci<'a>(s: &'a str, p: &[u8]) -> Option<&'a str> {
    let b = s.as_bytes();

    if b.len() >= p.len() && b[..p.len()].eq_ignore_ascii_case(p) {
        Some(&s[p.len()..])
    } else {
        None
    }
}

/// The scheme decides both the default port and whether a certificate is
/// expected, so it is matched before anything else looks at the address.
pub fn strip_scheme(url: &str) -> Option<(&str, bool, u16)> {
    if let Some(rest) = strip_prefix_ci(url, b"https://") {
        return Some((rest, true, PORT_HTTPS));
    }
    if let Some(rest) = strip_prefix_ci(url, b"http://") {
        return Some((rest, false, PORT_HTTP));
    }
    None
}

/// Verdicts from `ensure_scheme()`. Two of them are refusals the address bar
/// reports instead of sending: a scheme this browser cannot fetch, and an
/// address whose rewrite would not fit the shared buffer.
pub const SCHEME_AS_IS: u8 = 0; /* already http(s):// or about: */
pub const SCHEME_ADDED: u8 = 1; /* the scheme was filled in */
pub const SCHEME_UNKNOWN: u8 = 2; /* another scheme, not fetchable here */
pub const SCHEME_NOROOM: u8 = 3; /* the rewrite does not fit URL_MAX */

fn starts_ci(b: &[u8], p: &[u8]) -> bool {
    b.len() >= p.len() && b[..p.len()].eq_ignore_ascii_case(p)
}

fn is_scheme_byte(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'+' || c == b'-' || c == b'.'
}

/// Insert `p` at `at`, moving the rest of the address right. `at` is 0 for the
/// scheme prefix and the end of the scheme for the missing slashes.
fn shift_in(buf: &mut [u8; URL_MAX], n: usize, at: usize, p: &[u8]) -> (usize, u8) {
    let dst = at + p.len();

    if dst + (n - at) + 1 > URL_MAX {
        return (n, SCHEME_NOROOM);
    }
    buf.copy_within(at..n, dst);
    buf[at..dst].copy_from_slice(p);
    (n + p.len(), SCHEME_ADDED)
}

/// Rewrite address-bar input in place into something `split_url()` accepts.
///
/// The address bar usually does not receive a URL. "example.com/x" and
/// "10.0.2.2:8000/" both need "http://" in front before anything else can look
/// at them; "//host/path" needs "http:" in front; and "http:host",
/// "http:/host" name the very scheme this browser fetches, with the slashes
/// left out. All three used to be refused: the first two with "type an http://
/// address" (before this function existed), the last two with "unsupported
/// scheme - only http and https", for an address that already was http.
///
/// The test for "is this a scheme" is RFC 3986 3.1: ALPHA *( ALPHA / DIGIT /
/// "+" / "-" / "." ) then ':'. That grammar also reads "localhost:8000" as a
/// scheme, so a colon whose tail is all digits, at most five of them, and ends
/// the authority (end of string, '/', '?' or '#') is a port: the address is
/// still a bare host and gets "http://".
///
/// A scheme this browser cannot fetch (ftp:, file:, mailto:, data:, ...) is
/// reported, never quietly turned into http: - swapping the transport changes
/// what the user asked for.
/* ---- 反斜杠是分隔符（WHATWG 的 special scheme 规则） --------------------
 *
 * `http:` 和 `https:` 在 WHATWG URL 里属于 special scheme：这类地址里的反斜杠
 * 是**路径分隔符**，不是数据。Windows 上写出来的页面、从资源管理器复制出来的
 * 路径都用反斜杠（`http://host\index.html`、`href="..\x.html"`），旧实现把
 * 第一个 '/' 之前的一切都当成 authority，于是
 *   - `http://host\index.html` 让解析器去问一台叫 `host\index.html` 的机器
 *     （NXDOMAIN，界面报「无法连接」，而同一个地址在别的浏览器里是好的）；
 *   - `href="\x.html"` 被拼成 `http://host/dir/\x.html`，请求行里再被转成
 *     `%5C`，服务器上没有这个路径，点链接得到 404。
 *
 * 规则只在第一个 '?' 或 '#' 之前生效：查询串里的裸反斜杠是数据，不改。
 */
fn slashes_in_place(buf: &mut [u8; URL_MAX], n: usize) -> usize {
    let mut i = 0usize;
    while i < n {
        match buf[i] {
            b'?' | b'#' => break,
            b'\\' => buf[i] = b'/',
            _ => {}
        }
        i += 1;
    }
    n
}

pub fn ensure_scheme(buf: &mut [u8; URL_MAX], n: usize) -> (usize, u8) {
    let (n, kind) = ensure_scheme_inner(buf, n);
    /* Only http(s) addresses carry the rule, and only a scheme this browser
     * can fetch has a path at all; `about:` and an unknown scheme stay byte
     * for byte as typed. */
    if kind == SCHEME_ADDED || kind == SCHEME_AS_IS {
        let http = starts_ci(&buf[..n], b"http:") || starts_ci(&buf[..n], b"https:");
        if http {
            slashes_in_place(buf, n);
        }
    }
    (n, kind)
}

fn ensure_scheme_inner(buf: &mut [u8; URL_MAX], n: usize) -> (usize, u8) {
    let b = &buf[..n];

    if n == 0 {
        return (n, SCHEME_AS_IS);
    }
    if starts_ci(b, b"about:") {
        return (n, SCHEME_AS_IS);
    }
    /* Scheme-relative: "//host/path" (or "\\host\path", backslashes being
     * separators for a special scheme) names "the authority of whatever this is
     * resolved against". A typed address is resolved against nothing, and this
     * browser's default transport is the plain one, so "http:" is the right
     * base. Prefixing the whole string with "http://" instead produced
     * "http:////host/path": its authority is empty, split_url() returned None,
     * and the user was told the address could not be parsed. */
    if n >= 2 && (b[0] == b'/' || b[0] == b'\\') &&
        (b[1] == b'/' || b[1] == b'\\') {
        return shift_in(buf, n, 0, b"http:");
    }
    if b[0].is_ascii_alphabetic() {
        let mut i = 1;
        while i < n && is_scheme_byte(b[i]) {
            i += 1;
        }
        if i < n && b[i] == b':' {
            let mut j = i + 1;
            while j < n && b[j].is_ascii_digit() {
                j += 1;
            }
            let ndigits = j - (i + 1);
            let port_like = ndigits > 0
                && ndigits <= 5
                && (j == n || b[j] == b'/' || b[j] == b'\\' ||
                    b[j] == b'?' || b[j] == b'#');
            if !port_like {
                let scheme = &b[..i];
                let fetchable = scheme.eq_ignore_ascii_case(b"http")
                    || scheme.eq_ignore_ascii_case(b"https");
                if fetchable {
                    /* The hierarchical form needs exactly two slashes. Fewer
                     * are added, more are collapsed: "http:////host/x" is the
                     * same request as "http://host/x" and nobody types the
                     * extra ones on purpose. A canonical "http://" is left
                     * alone, which is what the address bar passes through
                     * after every load. */
                    let mut s = i + 1;
                    while s < n && (b[s] == b'/' || b[s] == b'\\') {
                        s += 1;
                    }
                    let dst = i + 3;
                    if dst == s {
                        return (n, SCHEME_AS_IS);
                    }
                    if dst + (n - s) + 1 > URL_MAX {
                        return (n, SCHEME_NOROOM);
                    }
                    buf.copy_within(s..n, dst);
                    buf[i + 1] = b'/';
                    buf[i + 2] = b'/';
                    return (dst + (n - s), SCHEME_ADDED);
                }
                /* RFC 3986 3.1 says a scheme is ALPHA *( ALPHA / DIGIT / "+" /
                 * "-" / "." ), so "example.com:" parses as scheme
                 * "example.com" with an empty rest - and the address bar then
                 * answered "不支持的协议" to someone who merely typed a host
                 * name and hit ':' on the way to a port, or pasted
                 * "example.com:" from a context where the port was blank. No
                 * registered scheme carries a dot (http, https, ftp, mailto,
                 * about, file, data, javascript), while every dotted word in
                 * this position is a host name, so a dotted candidate is a
                 * host with an (empty) port and takes the http: prefix like
                 * any other bare address. split_url() accepts the empty port
                 * (RFC 3986 3.2.3 makes the port *DIGIT, i.e. possibly
                 * empty), so "example.com:" resolves to the same document as
                 * "example.com". */
                if scheme.contains(&b'.') {
                    /* 结尾的冒号一并去掉：`example.com:` 和 `example.com`
                     * 是同一个地址（空端口取默认值），留在栏里只会让用户
                     * 以为自己打错了端口。 */
                    let m = if buf[n - 1] == b':' { n - 1 } else { n };
                    return shift_in(buf, m, 0, b"http://");
                }
                return (n, SCHEME_UNKNOWN);
            }
        }
    }
    shift_in(buf, n, 0, b"http://")
}

/// The documents `about:` can name. The browser refuses ABOUT_PAGE_NONE:
/// a name with no document behind it used to be rendered
/// as the welcome page and labelled `about:novus`, so a typo loaded a page and
/// looked exactly like a page that exists.
pub const ABOUT_PAGE_HOME: u8 = 0;
pub const ABOUT_PAGE_KEYS: u8 = 1;
pub const ABOUT_PAGE_BLANK: u8 = 2;
pub const ABOUT_PAGE_NONE: u8 = 3;
pub const ABOUT_PAGE_HELP: u8 = 4;
pub const ABOUT_PAGE_FEEDBACK: u8 = 5;
pub const ABOUT_PAGE_STOP: u8 = 6;

/// Classify the text after `about:`.
///
/// Case-insensitive, because RFC 3986 makes scheme names case-insensitive and
/// people type `About:Blank`. `about:` with nothing after it and `about:home`
/// name the same welcome document as `about:novus` - that is what the start
/// page is, and refusing them would break the aliases the interface links to.
pub fn about_page(rest: &str) -> u8 {
    if rest.is_empty()
        || rest.eq_ignore_ascii_case("novus")
        || rest.eq_ignore_ascii_case("home")
    {
        ABOUT_PAGE_HOME
    } else if rest.eq_ignore_ascii_case("keys") {
        ABOUT_PAGE_KEYS
    } else if rest.eq_ignore_ascii_case("blank") {
        ABOUT_PAGE_BLANK
    } else if rest.eq_ignore_ascii_case("help") || strip_prefix_ci(rest, b"help?").is_some() {
        ABOUT_PAGE_HELP
    } else if rest.eq_ignore_ascii_case("feedback") {
        ABOUT_PAGE_FEEDBACK
    } else if rest.eq_ignore_ascii_case("stop") {
        ABOUT_PAGE_STOP
    } else {
        ABOUT_PAGE_NONE
    }
}

/// The default search engine: everything typed into the bar that is not an
/// address ends up here, percent-encoded as its `q` parameter.
///
/// This is the one place the engine is named. A search URL, not a bare word, is
/// what the bar and the history keep, so Back/Forward and F5 land on the same
/// result page - and a page that fails to load still shows *what* was asked for
/// instead of the two-word phrase the user typed.
pub const SEARCH_BASE: &[u8] = b"https://www.bing.com/search?q=";

const PCT_HEX: &[u8; 16] = b"0123456789ABCDEF";

/// RFC 3986 2.3: the characters a query may carry unescaped. Everything else in
/// a typed phrase (space, `&`, `=`, `#`, `%`, and every non-ASCII byte of a
/// Chinese query) is percent-encoded, so the phrase cannot end the request line
/// early or introduce a second parameter.
fn is_query_unreserved(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'-' | b'.' | b'_' | b'~')
}

/// Build the search URL for `q` into `out`. `None` when the encoded phrase does
/// not fit `URL_MAX`: the caller reports "address too long" instead of sending
/// a truncated query, which would search for something the user did not type.
pub fn search_url(q: &[u8], out: &mut [u8; URL_MAX]) -> Option<usize> {
    let mut o = SEARCH_BASE.len();

    if o + 1 > URL_MAX {
        return None;
    }
    out[..o].copy_from_slice(SEARCH_BASE);
    for &b in q {
        if is_query_unreserved(b) {
            if o + 1 >= URL_MAX {
                return None;
            }
            out[o] = b;
            o += 1;
        } else {
            if o + 3 >= URL_MAX {
                return None;
            }
            out[o] = b'%';
            out[o + 1] = PCT_HEX[(b >> 4) as usize];
            out[o + 2] = PCT_HEX[(b & 0x0f) as usize];
            o += 3;
        }
    }
    Some(o)
}

/// Does address-bar input name a resource to fetch, or a phrase to search for?
///
/// Before this existed every string got "http://" in front, so typing `bing` or
/// `怎样修电脑` asked DNS for a host called `bing` and the browser answered
/// "cannot parse that address" - the bar accepted text and then blamed the user
/// for the one thing it could not do with it.
///
/// The split follows what the address grammar can actually hold:
///
///   - empty: not decided here; load() says "type an address";
///   - any ASCII space or control byte: a phrase (an address never has one);
///   - a leading `/`, `#`, `?`, or a `//` / `\\` authority: an address
///     (ensure_scheme() fills in the transport);
///   - `h:8080` / `[::1]`, and `user@host`: an address;
///   - `localhost`, a dotted quad, or a host whose last label is a plausible
///     TLD (2..=24 ASCII letters, or a punycode `xn--` label): an address;
///   - anything else - a bare word, a phrase, `3.14`: a query.
///
/// A single-label intranet name (`nas`) is therefore a query, which is also
/// what Chrome does before it falls back to the intranet search.
pub fn looks_like_address(s: &[u8]) -> bool {
    if s.is_empty() {
        return true;
    }
    if s.iter().any(|&c| c <= 0x20 || c == 0x7f) {
        return false;
    }
    if matches!(s[0], b'/' | b'#' | b'?') {
        return true;
    }
    /* `\\host\x` and `//host/x` are scheme-relative addresses. WHATWG
     * special schemes treat '\' as '/', so a leading '\' must count as a
     * separator here too - otherwise the address bar turns `\\host\x` into
     * a search phrase and ensure_scheme()'s backslash handling never runs. */
    if s.len() >= 2
        && matches!(s[0], b'/' | b'\\')
        && matches!(s[1], b'/' | b'\\')
    {
        return true;
    }
    /* The authority ends at the first path/query/fragment delimiter. '\' is
     * one of them for http/https: typing `bing.com\search` or
     * `10.0.2.2\index` used to leave the backslash inside the authority, so
     * the last label was not a plausible TLD and the address was sent to the
     * search engine instead of being fetched. */
    let end = s
        .iter()
        .position(|&c| matches!(c, b'/' | b'?' | b'#' | b'\\'))
        .unwrap_or(s.len());
    let auth = &s[..end];

    if auth.contains(&b':') || auth.contains(&b'@') {
        return true;
    }
    let mut host = auth;

    while host.len() > 1 && host[host.len() - 1] == b'.' {
        host = &host[..host.len() - 1];
    }
    if host.eq_ignore_ascii_case(b"localhost") {
        return true;
    }
    /* Dotted quad: four 1..=3 digit labels, each <= 255. Checked before the
     * TLD rule because its last label is a number, which that rule rejects -
     * and "10.0.2.2" is the one address every QEMU test types. */
    let mut quad = true;
    let mut labels = 0;

    for lab in host.split(|&c| c == b'.') {
        labels += 1;
        if lab.is_empty() || lab.len() > 3 || !lab.iter().all(|c| c.is_ascii_digit()) {
            quad = false;
            break;
        }
        let v: u32 = lab.iter().fold(0, |a, &c| a * 10 + (c - b'0') as u32);
        if v > 255 {
            quad = false;
            break;
        }
    }
    if quad && labels == 4 {
        return true;
    }
    let mut last: &[u8] = b"";
    let mut nlab = 0usize;
    let mut empty = false;

    for lab in host.split(|&c| c == b'.') {
        nlab += 1;
        if lab.is_empty() {
            empty = true;
        }
        last = lab;
    }
    if empty || nlab < 2 {
        return false;
    }
    /* A host written in its own script - "例子.中国", "ünicode.de" - is a
     * domain, not a phrase. Its labels are not ASCII, so the TLD rule below
     * could never accept one and the whole address went to the search engine:
     * the browser could fetch an IDN (ascii_host()/ascii_url() punycode it for
     * the wire) but the bar would never let one reach them, so a Chinese
     * domain typed as it is written searched the web for it instead. The gate
     * here is the encoder itself: a host that cannot become ASCII stays a
     * search phrase, so this cannot invent an address that the request path
     * then refuses. */
    if host.iter().any(|&c| c >= 0x80) {
        let mut enc = [0u8; 256];
        return core::str::from_utf8(host)
            .ok()
            .and_then(|h| ascii_host(h, &mut enc))
            .is_some();
    }
    if last.len() >= 4 && last[..4].eq_ignore_ascii_case(b"xn--") {
        return last.len() > 4
            && last[4..]
                .iter()
                .all(|c| c.is_ascii_alphanumeric() || *c == b'-');
    }
    last.len() >= 2 && last.len() <= 24 && last.iter().all(|c| c.is_ascii_alphabetic())
}

/// The scheme a string names, if any, per RFC 3986 3.1: ALPHA followed by
/// ALPHA / DIGIT / "+" / "-" / "." and then ":". Used to tell "a scheme this
/// browser cannot fetch" (mailto:, javascript:, ftp:, tel:, data:) apart from
/// "a relative path that happens to contain a colon".
///
/// An all-digit tail that looks like a port is not treated as a scheme:
/// "example.com:8080/x" is a host and a port, which the relative branch
/// already handles, and a scheme name is not allowed to look like that.
pub fn scheme_of(s: &str) -> Option<&str> {
    let b = s.as_bytes();
    if b.is_empty() || !b[0].is_ascii_alphabetic() {
        return None;
    }
    let mut i = 1usize;
    while i < b.len() {
        let c = b[i];
        if c == b':' {
            let mut d = i + 1;
            while d < b.len() && b[d].is_ascii_digit() {
                d += 1;
            }
            let digits = d - (i + 1);
            let ends =
                d == b.len() || matches!(b[d], b'/' | b'?' | b'#' | b'\\');
            if digits > 0 && digits <= 5 && ends {
                return None; /* "host:8080" or "host:8080\x": an address, not a scheme */
            }
            return Some(&s[..i]);
        }
        if c.is_ascii_alphanumeric() || c == b'+' || c == b'-' || c == b'.' {
            i += 1;
            continue;
        }
        return None;
    }
    None
}

/// The port after a ':' - one to five digits, 1..=65535. An empty field,
/// "80x", "00000" and "65536" are not ports; the address that carried one is
/// refused instead of being read as a host with a port-shaped suffix.
fn parse_port(p: &str) -> Option<u16> {
    if p.is_empty() || p.len() > 5 {
        return None;
    }
    let mut v: u16 = 0;
    for b in p.as_bytes() {
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u16)?;
    }
    if v == 0 {
        return None; /* port 0 is not a connectable port */
    }
    Some(v)
}

/// RFC 3986 3.2 的 authority 里没有空格，也没有控制字符。
///
/// 主机名会被原样抄进请求的 `Host:` 头（browser.rs 的 fetch()），所以一个带
/// CR/LF 的地址不只是"解析失败"，而是把用户粘贴的内容变成了额外的请求头 ——
/// 从一个换行折叠的地址（邮件、聊天记录、中文网页里选择复制）里就能带出一条
/// `Host: h\r\nX-Injected: 1`。空格同理：DNS 收到的是带空格的主机名，回一个
/// 查不到，用户看到的是"该网站不存在"，而真正的问题在地址里那个看不见的字符。
/// 主机名两端早就被 trim_url_space() 裁过，这里管的是夹在中间的那些。
fn authority_clean(a: &str) -> bool {
    !a.bytes().any(|c| c <= 0x20 || c == 0x7f)
}

/// Split "http://host[:port]/path" into (host, path, port, tls). The host is
/// whatever goes into the Host header and the resolver: a name as typed, or
/// the bracketed form "[::1]" of an IPv6 literal.
pub fn split_url(url: &str) -> Option<(&str, &str, u16, bool)> {
    let (rest, tls, dport) = strip_scheme(url)?;
    /* The authority ends at the first '/', '?' or '#' (RFC 3986 3.2). Splitting
     * on '/' alone left the query inside the host name: "http://host?q=1" asked
     * DNS for a machine called "host?q=1", and a port that followed the host
     * ("http://h:80?q=1") only failed the digit check, so a perfectly legal
     * address never left the machine. */
    let end = rest
        .find(|c| c == '/' || c == '?' || c == '#' || c == '\\')
        .unwrap_or(rest.len());
    let auth = &rest[..end];
    let path = if end < rest.len() { &rest[end..] } else { "/" };
    /* A fragment is client-side state, not part of the request target: a
     * typed "http://host/page#sec" used to put "#sec" on the request line,
     * which is a path no server has. It also must not be allowed to empty
     * the path out from under us. */
    let path = strip_frag(path);
    let path = if path.is_empty() { "/" } else { path };

    if auth.is_empty() {
        return None;
    }
    /* RFC 3986 3.2.1: userinfo 在最后一个 '@' 之前, 不属于主机名. 之前
     * "user:pw@host" 被 rfind(':') 切成 host="user"、port="pw@host", 端口校验
     * 失败, 一个合法地址被整个拒掉. 本实现不发 Authorization 头, 所以这里只把
     * userinfo 丢掉, 而不是把它当凭证偷偷发出去。 */
    let auth = match auth.rfind('@') {
        Some(at) => {
            let a = &auth[at + 1..];
            if a.is_empty() {
                return None;
            }
            a
        }
        None => auth,
    };
    /* userinfo 已经丢掉，剩下的整段都是要进 `Host:` 头的主机名（+ 端口）。 */
    if !authority_clean(auth) {
        return None;
    }
    /* RFC 3986 3.2.2: an IPv6 literal is bracketed, and the brackets belong to
     * the host - the Host header and the resolver both take "[::1]", never
     * "::1". The colons inside are address syntax, not a port separator, so
     * the plain rfind(':') below read "http://[::1]/" as host "[" with port
     * ":1]", failed the digit check, and refused a perfectly legal address;
     * an unterminated "http://[::1" was worse - it was accepted as host "[:"
     * on port 1. The first ']' ends the literal, and only a ":digits" tail
     * after it can be a port. */
    let (host, port) = if let Some(rest) = auth.strip_prefix('[') {
        let close = match rest.find(']') {
            Some(i) => i,
            None => return None, /* "http://[::1": the literal never closes */
        };
        let inner = &rest[..close];
        let after = &rest[close + 1..];
        /* "[]" and "[abc]" are not literals: one needs a ':' in it and may
         * only carry address-alphabet bytes. (A scope id, "[fe80::1%eth0]",
         * is refused with it: this stack addresses IPv4 only.) */
        if !inner.contains(':')
            || !inner
                .bytes()
                .all(|c| c.is_ascii_hexdigit() || c == b':' || c == b'.')
        {
            return None;
        }
        let host = &auth[..close + 2];
        let port = if after.is_empty() {
            dport
        } else {
            match after.strip_prefix(':') {
                Some(p) => match parse_port(p) {
                    Some(v) => v,
                    /* "[::1]:" — empty port means the default one. */
                    None if p.is_empty() => dport,
                    None => return None,
                },
                None => return None, /* "[::1]x": not an address at all */
            }
        };
        (host, port)
    } else {
        match auth.rfind(':') {
            Some(c) => {
                let h = &auth[..c];
                let p = &auth[c + 1..];
                if h.is_empty() {
                    return None;
                }
                /* 空端口被接受以后，多出来的冒号不能再被当成主机名的一部分：
                 * "http://h:8080:/x" 的 rfind(':') 左边还剩 "h:8080"，那是一个
                 * 谁都不认识的主机名。IPv6 字面量走的是上面带方括号的分支，
                 * 所以这里剩一个 ':' 只可能是地址写坏了。 */
                if h.contains(':') {
                    return None;
                }
                match parse_port(p) {
                    Some(v) => (h, v),
                    /* RFC 3986 3.2.3: port = *DIGIT, so an empty port is
                     * legal and names the scheme's default. "http://h:/x"
                     * was refused as unparseable - a legal address that
                     * every other browser loads - because only "all digits"
                     * was accepted. Anything else after the colon is still
                     * not a port ("h:abc", "h:99999"). */
                    None if p.is_empty() => (h, dport),
                    None => return None,
                }
            }
            None => (auth, dport),
        }
    };
    Some((host, path, port, tls))
}

/* ---- IDN: a host name typed in its own script ---------------------------
 *
 * DNS and the Host header carry ASCII only. A name typed the way it is written
 * ("中文.example") therefore has to become its punycode form (RFC 3492) before
 * the request is built; without that the resolver is asked for a machine whose
 * name is a UTF-8 byte string, the answer is NXDOMAIN, and the bar blames the
 * user for an address that is perfectly ordinary everywhere else.
 *
 * The mapping is the plain one on purpose: labels split on '.', ASCII letters
 * fold to lower case, ASCII-only labels pass through after a character check
 * (LDH: letters, digits, hyphen, and no hyphen at either end), and any label
 * carrying a non-ASCII code point is encoded behind "xn--". Unicode case
 * folding and NFC normalisation are not done - a name that needs them gets the
 * punycode of exactly what was typed, which resolves whenever the typed form
 * is the registered one, and fails visibly instead of quietly pointing at a
 * different host. */

const PUNY_BASE: u64 = 36;
const PUNY_TMIN: u64 = 1;
const PUNY_TMAX: u64 = 26;
const PUNY_SKEW: u64 = 38;
const PUNY_DAMP: u64 = 700;
const PUNY_INITIAL_BIAS: u64 = 72;
const PUNY_INITIAL_N: u64 = 0x80;
const HOST_LABEL_MAX: usize = 63;
const HOST_NAME_MAX: usize = 253;

fn puny_digit(d: u64) -> u8 {
    if d < 26 {
        b'a' + d as u8
    } else {
        b'0' + (d - 26) as u8
    }
}

/* RFC 3492 6.1: the bias adaptation after one code point was written. */
fn puny_adapt(mut delta: u64, numpoints: u64, first: bool) -> u64 {
    delta = if first { delta / PUNY_DAMP } else { delta / 2 };
    delta += delta / numpoints;
    let mut k = 0u64;
    while delta > ((PUNY_BASE - PUNY_TMIN) * PUNY_TMAX) / 2 {
        delta /= PUNY_BASE - PUNY_TMIN;
        k += PUNY_BASE;
    }
    k + ((PUNY_BASE - PUNY_TMIN + 1) * delta) / (delta + PUNY_SKEW)
}

/// RFC 3492 6.3 encoding of one label, without the "xn--" prefix.
fn punycode(label: &str, out: &mut [u8]) -> Option<usize> {
    let mut cps = [0u32; 64];
    let mut ncp = 0usize;
    for ch in label.chars() {
        if ncp >= cps.len() {
            return None;
        }
        cps[ncp] = ch as u32;
        ncp += 1;
    }
    if ncp == 0 {
        return None;
    }
    let mut o = 0usize;
    let mut basic = 0usize;
    for i in 0..ncp {
        let c = cps[i];
        if c < 0x80 {
            let b = c as u8;
            let l = if b.is_ascii_uppercase() { b + 32 } else { b };
            if !(l.is_ascii_lowercase() || l.is_ascii_digit() || l == b'-') {
                return None;
            }
            if o >= out.len() {
                return None;
            }
            out[o] = l;
            o += 1;
            basic += 1;
        }
    }
    if basic > 0 {
        if o >= out.len() {
            return None;
        }
        out[o] = b'-';
        o += 1;
    }
    let mut n = PUNY_INITIAL_N;
    let mut delta = 0u64;
    let mut bias = PUNY_INITIAL_BIAS;
    let mut h = basic;
    while h < ncp {
        let mut m = u64::MAX;
        for i in 0..ncp {
            let c = cps[i] as u64;
            if c >= n && c < m {
                m = c;
            }
        }
        if m == u64::MAX {
            return None;
        }
        delta += (m - n) * (h as u64 + 1);
        n = m;
        for i in 0..ncp {
            let c = cps[i] as u64;
            if c < n {
                delta += 1;
            } else if c == n {
                let mut q = delta;
                let mut k = PUNY_BASE;
                loop {
                    let t = if k <= bias + PUNY_TMIN {
                        PUNY_TMIN
                    } else if k >= bias + PUNY_TMAX {
                        PUNY_TMAX
                    } else {
                        k - bias
                    };
                    if q < t {
                        break;
                    }
                    if o >= out.len() {
                        return None;
                    }
                    out[o] = puny_digit(t + (q - t) % (PUNY_BASE - t));
                    o += 1;
                    q = (q - t) / (PUNY_BASE - t);
                    k += PUNY_BASE;
                }
                if o >= out.len() {
                    return None;
                }
                out[o] = puny_digit(q);
                o += 1;
                bias = puny_adapt(delta, h as u64 + 1, h == basic);
                delta = 0;
                h += 1;
            }
        }
        delta += 1;
        n += 1;
    }
    Some(o)
}

/// One label in wire form: ASCII labels are lower-cased and checked, anything
/// else becomes "xn--" plus its punycode. None when the label cannot be a host
/// label at all (bad character, empty, hyphen at an end, longer than 63 bytes).
fn ascii_label(label: &str, out: &mut [u8]) -> Option<usize> {
    if label.is_empty() || label.starts_with('-') || label.ends_with('-') {
        return None;
    }
    let nonascii = label.chars().any(|ch| (ch as u32) >= 0x80);
    if !nonascii {
        let mut n = 0usize;
        for b in label.bytes() {
            let l = if b.is_ascii_uppercase() { b + 32 } else { b };
            if !(l.is_ascii_lowercase() || l.is_ascii_digit() || l == b'-') {
                return None;
            }
            if n >= out.len() {
                return None;
            }
            out[n] = l;
            n += 1;
        }
        if n > HOST_LABEL_MAX || out[0] == b'-' || out[n - 1] == b'-' {
            return None;
        }
        return Some(n);
    }
    let mut enc = [0u8; 64];
    let m = punycode(label, &mut enc)?;
    if m + 4 > HOST_LABEL_MAX || m + 4 > out.len() {
        return None;
    }
    out[..4].copy_from_slice(b"xn--");
    out[4..4 + m].copy_from_slice(&enc[..m]);
    Some(m + 4)
}

/// Map a host name to the ASCII form DNS and the Host header carry. Labels are
/// split on the ASCII dot and on the three full-width dots a Chinese keyboard
/// produces (U+3002, U+FF0E, U+FF61); a single trailing dot is kept, because it
/// names the root rather than an empty label.
pub fn ascii_host(host: &str, out: &mut [u8]) -> Option<usize> {
    let mut n = 0usize;
    let mut label_start = 0usize;
    let mut have_label = false;
    let mut pos = 0usize;

    while pos <= host.len() {
        let mut sep_len = 0usize;
        if pos < host.len() {
            let ch = host[pos..].chars().next()?;
            if ch == '.' || ch == '\u{3002}' || ch == '\u{ff0e}' || ch == '\u{ff61}' {
                sep_len = ch.len_utf8();
            }
        }
        if sep_len != 0 || pos == host.len() {
            let lab = &host[label_start..pos];
            if lab.is_empty() {
                if pos == host.len() && have_label {
                    if n >= out.len() {
                        return None;
                    }
                    out[n] = b'.';
                    n += 1;
                    break;
                }
                return None;
            }
            let mut lb = [0u8; 68];
            let ln = ascii_label(lab, &mut lb)?;
            if n + ln > out.len() {
                return None;
            }
            out[n..n + ln].copy_from_slice(&lb[..ln]);
            n += ln;
            have_label = true;
            if pos == host.len() {
                break;
            }
            if pos + sep_len == host.len() {
                if n >= out.len() {
                    return None;
                }
                out[n] = b'.';
                n += 1;
                break;
            }
            if n >= out.len() {
                return None;
            }
            out[n] = b'.';
            n += 1;
            label_start = pos + sep_len;
            pos = label_start;
            continue;
        }
        pos += host[pos..].chars().next()?.len_utf8();
    }
    if !have_label || n > HOST_NAME_MAX {
        return None;
    }
    Some(n)
}

/// Rewrite the host of an absolute URL to its ASCII form, in place: userinfo and
/// port stay, an IPv6 literal is left alone (it is ASCII by construction), and
/// a URL without "//" is returned untouched. None when the host cannot be
/// written as ASCII or the result no longer fits URL_MAX.
pub fn ascii_url(buf: &mut [u8; URL_MAX], n: usize) -> Option<usize> {
    let n = if n > URL_MAX { URL_MAX } else { n };
    let mut sep = 0usize;
    let mut found = false;

    while sep + 3 <= n {
        if buf[sep] == b':' && buf[sep + 1] == b'/' && buf[sep + 2] == b'/' {
            found = true;
            break;
        }
        sep += 1;
    }
    if !found {
        return Some(n);
    }
    let a = sep + 3;
    let mut e = a;
    while e < n && buf[e] != b'/' && buf[e] != b'?' && buf[e] != b'#' {
        e += 1;
    }
    if a >= e {
        return Some(n);
    }
    let mut hs = a;
    for i in a..e {
        if buf[i] == b'@' {
            hs = i + 1;
        }
    }
    if hs >= e {
        return None;
    }
    if buf[hs] == b'[' {
        return Some(n); /* IPv6 literal */
    }
    let mut he = e;
    for i in (hs..e).rev() {
        if buf[i] == b':' {
            let mut port = e > i + 1;
            for j in i + 1..e {
                if !buf[j].is_ascii_digit() {
                    port = false;
                    break;
                }
            }
            if port {
                he = i;
            }
            break;
        }
    }
    let host = core::str::from_utf8(&buf[hs..he]).ok()?;
    let mut hb = [0u8; 260];
    let hn = ascii_host(host, &mut hb)?;
    if he - hs == hn && buf[hs..he] == hb[..hn] {
        return Some(n);
    }
    if hs + hn + (n - he) > URL_MAX {
        return None;
    }
    let mut out = [0u8; URL_MAX];
    out[..hs].copy_from_slice(&buf[..hs]);
    out[hs..hs + hn].copy_from_slice(&hb[..hn]);
    out[hs + hn..hs + hn + (n - he)].copy_from_slice(&buf[he..n]);
    let len = hs + hn + (n - he);
    buf[..len].copy_from_slice(&out[..len]);
    Some(len)
}

/* `..` and `.` only count as segments when they end at a '/' or at the end of
 * the path (RFC 3986 5.2.4), so "/a/..b" and "a..b" are ordinary names. The
 * helpers below work on bytes inside `buf` because the path is folded in
 * place, in front of the query that is still to be moved. */

/* `plen` is the path's real length. Bounding the compare by `plen` and not by
 * `buf.len()` matters: the address bar and the resolver reuse one
 * `[u8; URL_MAX]`, so bytes past the current URL are leftovers from a longer
 * previous address. Reading them made "/a/." (which must fold to "/a/") look
 * like "/./" whenever a stale '/' sat right after the dot, which dropped the
 * trailing slash - and a page at "/a/" that loses its slash sends every
 * relative link one directory up. */
fn at_is(buf: &[u8], base: usize, plen: usize, at: usize, p: &[u8]) -> bool {
    at + p.len() <= plen && &buf[base + at..base + at + p.len()] == p
}

/* Drop the last segment written at `o` (and the '/' in front of it). */
fn pop_seg(buf: &[u8], base: usize, mut o: usize) -> usize {
    while o > 0 && buf[base + o - 1] != b'/' {
        o -= 1;
    }
    if o > 0 {
        o -= 1;
    }
    o
}

fn remove_dots(buf: &mut [u8; URL_MAX], base: usize, plen: usize) -> usize {
    let mut i = 0usize; /* read offset inside the path */
    let mut o = 0usize; /* write offset inside the path */

    while i < plen {
        let rest = plen - i;

        if at_is(buf, base, plen, i, b"../") {
            i += 3;
        } else if at_is(buf, base, plen, i, b"./") {
            i += 2;
        } else if at_is(buf, base, plen, i, b"/./") {
            i += 2; /* input becomes "/..." */
        } else if rest == 2 && buf[base + i] == b'/' && buf[base + i + 1] == b'.' {
            i = plen;
            buf[base + o] = b'/';
            o += 1;
        } else if at_is(buf, base, plen, i, b"/../") {
            i += 3; /* input becomes "/..." */
            o = pop_seg(buf, base, o);
        } else if rest == 3 && at_is(buf, base, plen, i, b"/..") {
            i = plen;
            o = pop_seg(buf, base, o);
            buf[base + o] = b'/';
            o += 1;
        } else if rest == 1 && buf[base + i] == b'.' {
            i = plen;
        } else if rest == 2 && buf[base + i] == b'.' && buf[base + i + 1] == b'.' {
            i = plen;
        } else {
            /* Move the first path segment, leading '/' included. Writing at
             * o <= start keeps every read ahead of the bytes already written. */
            let start = i;

            if buf[base + i] == b'/' {
                i += 1;
            }
            while i < plen && buf[base + i] != b'/' {
                i += 1;
            }
            let mut k = start;
            while k < i {
                buf[base + o] = buf[base + k];
                o += 1;
                k += 1;
            }
        }
    }
    o
}

/* Normalise the path of an absolute URL in place: everything between the
 * authority and the '?'/"#" is rewritten, the query and fragment keep their
 * bytes. A URL without a path ("http://host") has no segments to fold. */
pub fn norm_url(buf: &mut [u8; URL_MAX], n: usize) -> usize {
    let mut sep = 0usize;
    let mut found = false;

    while sep + 3 <= n {
        if buf[sep] == b':' && buf[sep + 1] == b'/' && buf[sep + 2] == b'/' {
            found = true;
            break;
        }
        sep += 1;
    }
    if !found {
        return n;
    }
    let mut a = sep + 3;
    /* The authority ends at the first '/', like split_url() reads it. */
    while a < n && buf[a] != b'/' && buf[a] != b'?' && buf[a] != b'#' {
        a += 1;
    }
    if a >= n || buf[a] != b'/' {
        return n;
    }
    let mut e = a;

    while e < n && buf[e] != b'?' && buf[e] != b'#' {
        e += 1;
    }
    let plen = e - a;
    let newp = remove_dots(buf, a, plen);
    if newp != plen {
        buf.copy_within(e..n, a + newp);
    }
    a + newp + (n - e)
}

/* ASCII whitespace around an address typed or pasted into the bar is not part
 * of it. The trimming lives here, next to the rest of the address rules, so
 * the host-side test can drive it with the exact bytes a paste carries.
 *
 * This started as two loops inside browser.rs that removed ' ' and '\t' at the
 * front and ' ', '\t' and '\r' at the end. A URL copied out of a terminal, a
 * mail or a Windows clipboard arrives as "http://host/page\r\n": the '\r' went
 * away, the '\n' stayed, and it ended up inside the request target (or the host
 * name when the copy had the newline in front), so a correct address failed
 * the lookup. All of ASCII whitespace is trimmed now, on both sides.
 *
 * ASCII is not the whole story for a paste written in Chinese: a link copied
 * out of WeChat, Word or a Chinese web page is routinely padded with U+3000
 * IDEOGRAPHIC SPACE (the full-width space the IME produces), and some editors
 * add U+00A0 NO-BREAK SPACE, U+200B ZERO WIDTH SPACE or a leading U+FEFF BOM.
 * None of those contains an ASCII space byte, so the old trim left them in
 * place: "　http://example.com" reached ensure_scheme() as scheme "　http" and
 * was answered with "不支持的协议" by a browser that supports http fine, while
 * a trailing one turned the host into a name DNS never resolves. The sequences
 * below are matched whole and only at the two ends - a space inside an address
 * is the user's business and stays byte for byte. */
const TRIM_SEQS: [&[u8]; 10] = [
    b"\x20",         /* U+0020 SPACE */
    b"\x09",         /* U+0009 TAB */
    b"\x0a",         /* U+000A LF */
    b"\x0d",         /* U+000D CR */
    b"\x0b",         /* U+000B VT */
    b"\x0c",         /* U+000C FF */
    b"\xc2\xa0",     /* U+00A0 NO-BREAK SPACE */
    b"\xe3\x80\x80", /* U+3000 IDEOGRAPHIC SPACE */
    b"\xe2\x80\x8b", /* U+200B ZERO WIDTH SPACE */
    b"\xef\xbb\xbf", /* U+FEFF ZERO WIDTH NO-BREAK SPACE (BOM) */
];

/// Consume one trimmable sequence at `*start` (which must stay below `end`).
/// The sequence has to be complete inside `[start, end)`, so a truncated
/// multi-byte tail (`0xE3 0x80`) is left alone instead of being cut in half.
fn trim_lead(b: &[u8], start: &mut usize, end: usize) -> bool {
    for s in TRIM_SEQS {
        let stop = *start + s.len();
        if stop <= end && &b[*start..stop] == s {
            *start = stop;
            return true;
        }
    }
    false
}

/// The mirror of `trim_lead` for the end of the address.
fn trim_tail(b: &[u8], start: usize, end: &mut usize) -> bool {
    for s in TRIM_SEQS {
        if *end >= start + s.len() && &b[*end - s.len()..*end] == s {
            *end -= s.len();
            return true;
        }
    }
    false
}

pub fn trim_url_space(buf: &mut [u8; URL_MAX], n: usize) -> usize {
    let mut n = if n > URL_MAX { URL_MAX } else { n };
    let mut start = 0usize;

    while start < n && trim_lead(buf, &mut start, n) {}
    while n > start && trim_tail(buf, start, &mut n) {}
    if start > 0 {
        buf.copy_within(start..n, 0);
        n -= start;
    }
    n
}

/* The five ASCII whitespace bytes plus the two C ones: a paste can carry any of
 * them, and none of them belongs in an address. */
fn is_url_space(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\r' || b == b'\n' || b == 0x0b || b == 0x0c
}

/// The address an `href` / `src` attribute value names.
///
/// An attribute is not a URL: HTML lets it carry character references, and it
/// lets a wrapped line put a tab or a newline in the middle of the value. Both
/// used to be copied verbatim into the link table, so `<a href="?p=2&amp;q=x">`
/// asked the server for `?p=2&amp;q=x` (the second parameter arrived as
/// "amp;q") and `<a href="/a\n/b">` put a raw newline on the request line,
/// which ends it early. The HTML rules followed here are the ones a plain page
/// depends on: decode the references, drop tabs and newlines anywhere, trim the
/// space at both ends.
///
/// A value that does not fit is refused rather than cut: a truncated address is
/// a request for a page nobody named (see `concat_url`).
///
/// An empty value (`<a href="">`, `<a href=>`, or a value that is only
/// whitespace) is a valid address: RFC 3986 5.4's empty reference means "this
/// document". It used to be refused here, so the anchor was dropped from the
/// link table and a click on it did nothing at all - the page looked like it
/// had a dead button. The length 0 written below is resolved against the page
/// by `resolve_raw()`, which already sends the empty reference to `cur`.
pub fn href_attr(raw: &[u8], out: &mut [u8; URL_MAX]) -> Option<usize> {
    let mut n = 0usize;
    let mut i = 0usize;

    while i < raw.len() && is_url_space(raw[i]) {
        i += 1;
    }
    while i < raw.len() {
        let mut enc = [0u8; 4];
        let piece: &[u8] = if raw[i] == b'&' {
            /* 字符引用走 html_entity::at()，和标签属性值、正文、meta refresh
             * 用的是同一个解码器：`&amp;` 之外的名字（`&eacute;` `&nbsp;`）、
             * 省略分号的数字引用（`&#169`）都要落成字符，属性值的那条
             * 「省略分号后紧跟字母数字或 `=` 就不解码」规则由它自己判断。
             * 以前这里只认 5 个预定义名字 + 带分号的数字引用，同一份页面上
             * `<a href="/s?q=caf&eacute;s">` 的 `&eacute;` 被原样送进请求行，
             * 服务器收到的是 `eacute;s`。 */
            match html_entity::at(&raw[i..], true) {
                Some((c, len)) => {
                    i += len;
                    c.encode_utf8(&mut enc).as_bytes()
                }
                None => {
                    i += 1;
                    &raw[i - 1..i]
                }
            }
        } else if raw[i] == b'\t' || raw[i] == b'\r' || raw[i] == b'\n' {
            i += 1;
            continue;
        } else {
            i += 1;
            &raw[i - 1..i]
        };
        if n + piece.len() >= URL_MAX {
            return None;
        }
        out[n..n + piece.len()].copy_from_slice(piece);
        n += piece.len();
    }
    while n > 0 && is_url_space(out[n - 1]) {
        n -= 1;
    }
    out[n] = 0;
    /* The separator rule applies to href values too: a Windows-authored site
     * writes `href="sub\x.html"` (and `href="\x.html"` for the site root), and
     * both used to travel as %5C paths no server has. */
    Some(slashes_in_place(out, n))
}

/* Append up to three strings into a URL buffer, refusing anything that would
 * be truncated: a cut URL is a request for a page nobody asked for. */
pub fn concat_url(a: &str, b: &str, c: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
    let n = a.len() + b.len() + c.len();

    if n == 0 || n >= URL_MAX {
        return None;
    }
    out[..a.len()].copy_from_slice(a.as_bytes());
    out[a.len()..a.len() + b.len()].copy_from_slice(b.as_bytes());
    out[a.len() + b.len()..n].copy_from_slice(c.as_bytes());
    out[n] = 0;
    Some(n)
}

/* Everything in a URL up to the fragment: what a server may actually be
 * asked for. */
pub fn strip_frag(s: &str) -> &str {
    match s.find('#') {
        Some(i) => &s[..i],
        None => s,
    }
}

/// Resolve `loc` (a Location header or an href) against the page at `cur`, then
/// fold "." and ".." out of the result: what goes on the request line and into
/// the history is the normalised address (see `remove_dots`).
pub fn resolve_url(cur: &str, loc: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
    let n = resolve_raw(cur, loc, out)?;

    Some(norm_url(out, n))
}

pub fn resolve_raw(cur: &str, loc: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
    let n = resolve_raw_inner(cur, loc, out)?;
    /* Backslashes in either operand are separators for http(s) (see
     * slashes_in_place). Doing it here rather than at each branch keeps the
     * "..\\" and "\\x.html" forms consistent, and a base address that came
     * from a page with backslashes stops producing "host\dir/page.html/x". */
    Some(slashes_in_place(out, n))
}

fn resolve_raw_inner(cur: &str, loc: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
    /* 反斜杠必须在**分支判断之前**统一：下面找 authority 的结尾、判断
     * `loc.starts_with('/')`、找页面的目录都只认 '/'。只在最后把结果改一遍
     * 是不够的 —— `http://host/dir/page.html` + `\x.html` 会先被当成相对
     * 链接拼成 `/dir/` + `\x.html`（结果 `/dir//x.html`），而从带反斜杠的
     * 基地址出发的链接会拼成 `http://host\dir\page.html/x.html`。两个操作数
     * 各抄一份改好再拼，分支看到的就都是规范形式。`\` 只出现在 ASCII 里，
     * 改写不会破坏 UTF-8。 */
    let mut curbuf = [0u8; URL_MAX];
    let mut locbuf = [0u8; URL_MAX];
    let cb = cur.as_bytes();
    let lb = loc.as_bytes();
    if cb.len() >= URL_MAX || lb.len() >= URL_MAX {
        return None;
    }
    curbuf[..cb.len()].copy_from_slice(cb);
    locbuf[..lb.len()].copy_from_slice(lb);
    let cn = slashes_in_place(&mut curbuf, cb.len());
    let ln = slashes_in_place(&mut locbuf, lb.len());
    let cur = core::str::from_utf8(&curbuf[..cn]).ok()?;
    let loc = core::str::from_utf8(&locbuf[..ln]).ok()?;
    /* A fragment never crosses the wire, and it must not take part in
     * resolution either: the relative branch used to read "#top" as a file
     * name and build "http://?top" - not even an address - so every in-page
     * anchor and every "?page=2" link was a dead link.
     *
     * It is still part of the address, though, and dropping it here is why an
     * in-page table of contents did nothing: "#part2" resolved to the same
     * document *without* the fragment, the browser re-downloaded the whole
     * page and painted it from the top, and a typed "page#sec" lost "sec" the
     * moment the bar was rewritten. Keep the fragment aside and paste it back
     * onto whatever the resolution produced (see `with_frag`). */
    let frag = loc.find('#').map(|i| &loc[i..]).unwrap_or("");
    let loc = strip_frag(loc);
    if loc.is_empty() {
        /* Pure "#fragment": the same document. The caller compares it with the
         * page on screen (`same_document`) and scrolls instead of re-fetching. */
        let n = concat_url(strip_frag(cur), "", "", out)?;
        return with_frag(out, n, frag);
    }
    if strip_scheme(loc).is_some() {
        let n = concat_url(loc, "", "", out)?;
        return with_frag(out, n, frag);
    }
    let sep = cur.find("://")?;
    let scheme = &cur[..sep];
    /* Any other scheme is something this browser cannot fetch. Before this
     * check such an href fell through to the relative branch: clicking
     * <a href="mailto:a@b"> asked DNS for the page's host and requested
     * "/dir/mailto:a@b" - a request no server answers - and the address bar
     * was rewritten to that imaginary address. `javascript:` links did the
     * same. Refusing here lets the caller say "unsupported scheme" instead of
     * pretending the user typed a bad address.
     *
     * The page's own scheme is not "another" scheme, though. RFC 3986 5.2.2
     * reads "http:g" as a reference to http, and every browser resolves it
     * against the base ("http://a/b/c/g" for a page at "http://a/b/c/d;p?q");
     * "http:/g" is the absolute-path form of the same request. Treating both
     * as unsupported refused an entirely ordinary link - href="http:page.html"
     * is what naive link generators emit - and said "this link's scheme is not
     * supported" about http. The part after the colon becomes a relative
     * reference below, so the slashes are not required to be there.
     * "http:" with nothing after it names the current document. */
    let loc = match scheme_of(loc) {
        Some(other) => {
            if !other.eq_ignore_ascii_case(scheme) {
                return None;
            }
            let rest = &loc[other.len() + 1..];
            if rest.is_empty() {
                let n = concat_url(strip_frag(cur), "", "", out)?;
                return with_frag(out, n, frag);
            }
            rest
        }
        None => loc,
    };
    let after = &cur[sep + 3..];
    /* RFC 3986 3.2: the authority ends at '/', '?' or '#'. Looking for '/'
     * alone kept the query (or the fragment) inside the base: on a page at
     * "http://host?q=1" a relative href was resolved to
     * "http://host?q=1/name", which split_url() then read as host "host" with
     * the request target "?q=1/name" - a request line no server accepts, so
     * every relative link on a query-only page was dead. */
    let auth_end = after
        .find(|c| c == '/' || c == '?' || c == '#')
        .unwrap_or(after.len());
    let base = &cur[..sep + 3 + auth_end];
    /* The page's own request target, with its query and fragment removed:
     * "?q" and "name" both resolve against this, not against the whole URL,
     * whose query may contain slashes of its own. */
    let page = strip_frag(&cur[sep + 3 + auth_end..]);
    let page = match page.find('?') {
        Some(i) => &page[..i],
        None => page,
    };

    if loc.starts_with("//") {
        /* Scheme-relative: "http:" + "//host/path" is the full URL. */
        let n = concat_url(scheme, ":", loc, out)?;
        return with_frag(out, n, frag);
    }
    if loc.starts_with('/') {
        let n = concat_url(base, loc, "", out)?;
        return with_frag(out, n, frag);
    }
    if loc.starts_with('?') {
        /* Query-only: keep the path, replace the query. */
        let n = concat_url(base, if page.is_empty() { "/" } else { page }, loc, out)?;
        return with_frag(out, n, frag);
    }
    /* Relative: everything up to and including the last '/' of the page path.
     * A bare "page.html" on "/a/b" becomes "/a/page.html"; on "/" it becomes
     * "/page.html" because the directory already ends with the slash. A page
     * with no path at all ("http://host") gets "/". */
    let dir = match page.rfind('/') {
        Some(i) => &page[..i + 1],
        None => "/",
    };
    let n = concat_url(base, dir, loc, out)?;
    with_frag(out, n, frag)
}

/* Put the reference's fragment back after the resolved address. A fragment
 * that does not fit the buffer is dropped rather than failing the whole
 * address: the page itself is still the thing the user asked for. */
fn with_frag(out: &mut [u8; URL_MAX], n: usize, frag: &str) -> Option<usize> {
    if frag.is_empty() {
        return Some(n);
    }
    let bytes = frag.as_bytes();
    if n + bytes.len() > URL_MAX {
        return Some(n);
    }
    out[n..n + bytes.len()].copy_from_slice(bytes);
    Some(n + bytes.len())
}

/// 地址里的片段：`#` 之后的部分，不含 `#`。没有片段返回 None。
pub fn fragment(s: &str) -> Option<&str> {
    s.find('#').map(|i| &s[i + 1..])
}

/// 两条地址指向同一份文档（片段不同不算不同文档）。
///
/// 页内 `#toc` 链接就是靠这个判断决定「滚动」还是「重新请求」：以前解析
/// 时把片段整个丢掉，`related.html#sec` 和 `related.html` 分不出来，
/// 每次点目录都重新下载整页并停在顶部。
pub fn same_document(a: &str, b: &str) -> bool {
    strip_frag(a) == strip_frag(b)
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

/// 片段与 `id` 是否指同一个锚点。
///
/// 链接里的片段按 URL 规则百分号编码（`#第%201%20节`），而页面上的 `id`
/// 是解码后的文本，所以先解码再比；完全相同的字节优先，其次才是 ASCII
/// 大小写不敏感——HTML 找锚点就是这个顺序（`#Part2` 也能落到 `id="part2"`）。
pub fn frag_matches(id: &str, frag: &str) -> bool {
    let want = id.as_bytes();

    if frag.as_bytes() == want {
        return true;
    }
    let raw = frag.as_bytes();
    let mut dec = [0u8; 96];
    let mut n = 0usize;
    let mut i = 0usize;

    while i < raw.len() && n < dec.len() {
        if raw[i] == b'%' && i + 2 < raw.len() {
            if let (Some(h), Some(l)) = (hex_val(raw[i + 1]), hex_val(raw[i + 2])) {
                dec[n] = (h << 4) | l;
                n += 1;
                i += 3;
                continue;
            }
        }
        dec[n] = raw[i];
        n += 1;
        i += 1;
    }
    if &dec[..n] == want {
        return true;
    }
    n == want.len() && dec[..n].eq_ignore_ascii_case(want)
}

/// The `href` of one tag, quoted or bare, as the address it names.
///
/// `tag` is the bytes between `<a` and the closing `>`, which is what the HTML
/// reader already has in hand. The value ends at the closing quote, or for a
/// bare value at the next whitespace: HTML does not end an unquoted attribute
/// value at `/<`, so `href=/a/b` is a path, not an empty value. Reading it as
/// empty made every relative link written without quotes disappear.
///
/// Returns the length written to `out` (see `href_attr` for what the value is
/// cleaned of), or None when the tag has no usable href.
pub fn find_href(tag: &[u8], out: &mut [u8; URL_MAX]) -> Option<usize> {
    let mut i = 0;

    while i + 4 <= tag.len() {
        if starts_ci(&tag[i..], b"href") && (i == 0 || tag[i - 1].is_ascii_whitespace()) {
            let mut j = i + 4;
            while j < tag.len() && tag[j].is_ascii_whitespace() {
                j += 1;
            }
            if j >= tag.len() || tag[j] != b'=' {
                i += 1;
                continue;
            }
            j += 1;
            while j < tag.len() && tag[j].is_ascii_whitespace() {
                j += 1;
            }
            let quote = if j < tag.len() && (tag[j] == b'"' || tag[j] == b'\'') {
                let q = tag[j];
                j += 1;
                Some(q)
            } else {
                None
            };
            let start = j;
            while j < tag.len() {
                if let Some(q) = quote {
                    if tag[j] == q {
                        break;
                    }
                } else if tag[j].is_ascii_whitespace() {
                    break;
                }
                j += 1;
            }
            return href_attr(&tag[start..j], out);
        }
        i += 1;
    }
    None
}
