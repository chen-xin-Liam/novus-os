//! Novus Web: a small document browser over SYS_HTTPS.
//!
//! SYS_HTTPS (26) is the kernel's only outbound transport: it resolves the
//! host, runs a TLS 1.3/1.2 client, writes a GET and copies the raw HTTP
//! response into the caller's buffer. Everything a browser needs above that -
//! status parsing, chunked framing, HTML to text, wrapping, scrolling - lives
//! here in the application, so a broken page can never reach kernel state.
//!
//! Wrapping uses `ui::width()`, the same advance table the painter uses: the
//! face has proportional widths, so a client that guesses 6 px per cell breaks
//! lines in the wrong place, just like the terminal prompt did.

#![no_main]
#![no_std]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const KEY_ENTER: u32 = wm::KEY_ENTER;
const KEY_BACK: u32 = wm::KEY_BACK;
const KEY_ESC: u32 = wm::KEY_ESC;
const KEY_UP: u32 = wm::KEY_UP;
const KEY_DOWN: u32 = wm::KEY_DOWN;
const KEY_HOME: u32 = wm::KEY_HOME;
const KEY_END: u32 = wm::KEY_END;
const KEY_F5: u32 = wm::KEY_F5;
const KEY_PGUP: u32 = wm::KEY_PGUP;
const KEY_PGDN: u32 = wm::KEY_PGDN;
const KEY_LEFT: u32 = wm::KEY_LEFT;
const KEY_RIGHT: u32 = wm::KEY_RIGHT;
const KEY_DELETE: u32 = wm::KEY_DELETE;

const DESIGN_W: i16 = 940;
const DESIGN_H: i16 = 620;

const SYS_HTTPS: u64 = 26;
const BODY_CAP: usize = 16384;
const TEXT_CAP: usize = 12000;
const MAX_LINES: usize = 700;
const URL_MAX: usize = 200;

/* Mirrors user_https_req_t in security/novu/novu_format.h: packed, 340 bytes,
 * the host and path NUL-terminated inside their arrays. `reserved` carries
 * NOVU_HTTP_FLAG_PLAIN for an http:// target. */
#[repr(C, packed)]
struct HttpsReq {
    host: [u8; 128],
    path: [u8; 192],
    port: u16,
    method: u8,
    reserved: u8,
    range_start: u64,
    range_len: u32,
    response_cap: u32,
}

/* NOVU_HTTP_FLAG_PLAIN: bare TCP, no TLS, no trust anchor. */
const HTTP_FLAG_PLAIN: u8 = 0x01;
const PORT_HTTPS: u16 = 443;
const PORT_HTTP: u16 = 80;

/* The app has one page open; keeping the buffers static keeps a 16 KB
 * response off the small user stack. */
static mut RAW: [u8; BODY_CAP] = [0; BODY_CAP];
static mut TEXT: [u8; TEXT_CAP] = [0; TEXT_CAP];
static mut LINES: [(u16, u16); MAX_LINES] = [(0, 0); MAX_LINES];

/* Visited addresses, oldest first. `hpos` is the entry on screen, so a new
 * navigation truncates whatever was ahead of it - the same rule every browser
 * uses, and the reason Back is not a plain stack of every URL ever typed. */
const HIST_MAX: usize = 16;
static mut HIST_URL: [[u8; URL_MAX]; HIST_MAX] = [[0; URL_MAX]; HIST_MAX];
static mut HIST_LEN: [u16; HIST_MAX] = [0; HIST_MAX];

/* Links found while stripping the page. A span is a byte range of the text
 * buffer; the painter turns it into an accent run plus an underline, and a
 * click inside it navigates. Only the spans of the page on screen exist, so
 * both tables are reset whenever a page is loaded. */
const LINK_MAX: usize = 12;
const SPAN_MAX: usize = 48;
static mut LINK_URL: [[u8; URL_MAX]; LINK_MAX] = [[0; URL_MAX]; LINK_MAX];
static mut LINK_LEN: [u16; LINK_MAX] = [0; LINK_MAX];
static mut SPANS: [(u16, u16, u8); SPAN_MAX] = [(0, 0, 0); SPAN_MAX];
static mut NLINK: u8 = 0;
static mut NSPAN: u8 = 0;

fn hist_url(i: usize) -> &'static mut [u8; URL_MAX] {
    unsafe { &mut *core::ptr::addr_of_mut!(HIST_URL).cast::<[u8; URL_MAX]>().add(i) }
}

fn hist_len(i: usize) -> u16 {
    unsafe { *core::ptr::addr_of!(HIST_LEN).cast::<u16>().add(i) }
}

fn hist_set_len(i: usize, n: u16) {
    unsafe { *core::ptr::addr_of_mut!(HIST_LEN).cast::<u16>().add(i) = n }
}

fn raw() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(RAW) as *mut u8, BODY_CAP) }
}

fn text() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(TEXT) as *mut u8, TEXT_CAP) }
}

fn lines() -> &'static mut [(u16, u16); MAX_LINES] {
    unsafe { &mut *core::ptr::addr_of_mut!(LINES) }
}

struct Page {
    url: [u8; URL_MAX],
    url_len: usize,
    /* Byte offset the next character goes to. Editing used to be append-only,
     * so one wrong letter near the front cost the whole tail of the address. */
    caret: usize,
    focused: bool,
    /* The whole address is selected: the next keystroke replaces it. */
    sel: bool,
    status: &'static str,
    detail: [u8; 64],
    detail_len: usize,
    nlines: usize,
    scroll: usize,
    ok: bool,
    hcount: usize,
    hpos: usize,
}

/* Record `p.url` as the entry being visited. Called only for a navigation the
 * user asked for (Enter, Go, a click on the page); Back and Forward replay an
 * existing entry and must not rewrite the list. */
fn remember(p: &mut Page) {
    if p.hcount > 0 && p.hpos + 1 < p.hcount {
        p.hcount = p.hpos + 1;
    }
    let mut slot = p.hcount.min(HIST_MAX - 1);

    if p.hcount >= HIST_MAX {
        /* Drop the oldest entry so the newest is always kept. */
        let mut i = 1;
        while i < HIST_MAX {
            let (src, dst) = (hist_url(i) as *mut [u8; URL_MAX], hist_url(i - 1));
            unsafe { core::ptr::copy_nonoverlapping(src, dst, 1) };
            hist_set_len(i - 1, hist_len(i));
            i += 1;
        }
        slot = HIST_MAX - 1;
        p.hcount = HIST_MAX;
    }
    let dst = hist_url(slot);
    dst[..p.url_len].copy_from_slice(&p.url[..p.url_len]);
    dst[p.url_len] = 0;
    hist_set_len(slot, p.url_len as u16);
    p.hpos = slot;
    if p.hcount <= slot {
        p.hcount = slot + 1;
    }
}

fn go_entry(w: &mut wm::Win, p: &mut Page, i: usize) {
    let n = hist_len(i) as usize;

    p.hpos = i;
    p.url_len = n;
    p.caret = n;
    p.url[..n].copy_from_slice(&hist_url(i)[..n]);
    p.url[n] = 0;
    load(w, p);
}

/* Esc throws the edit away: the field goes back to the address of the page
 * that is actually on screen, which is always the history entry being
 * visited. Without this the half-typed text stays in the bar and no longer
 * describes the page under it. */
fn restore_addr(p: &mut Page) {
    if p.hcount == 0 {
        return;
    }
    let n = hist_len(p.hpos) as usize;

    p.url_len = n;
    p.caret = n;
    p.url[..n].copy_from_slice(&hist_url(p.hpos)[..n]);
    p.url[n] = 0;
}

fn copy_str(dst: &mut [u8], s: &str) -> usize {
    let n = s.len().min(dst.len() - 1);

    dst[..n].copy_from_slice(&s.as_bytes()[..n]);
    dst[n] = 0;
    n
}

/* ---- transport --------------------------------------------------------- */

const HEX: &[u8; 16] = b"0123456789ABCDEF";

/* Bytes that cannot appear raw in a request target: controls and the space
 * (they end the line or the token), everything from 0x7F up (non-ASCII has to
 * be sent as UTF-8 percent-escapes), and the delimiters RFC 3986 2.2 reserves
 * for the URI grammar itself. '/' '?' '&' '=' ':' '@' '+' '$' ',' ';' '!' '*'
 * '(' ')' "'" are query/path syntax a server has to see, so they stay. */
fn needs_pct(b: u8) -> bool {
    b <= 0x20
        || b >= 0x7f
        || matches!(
            b,
            b'"' | b'<' | b'>' | b'\\' | b'^' | b'`' | b'{' | b'|' | b'}'
        )
}

fn fetch(host: &str, path: &str, port: u16, tls: bool, out: &mut [u8]) -> i64 {
    let mut req = HttpsReq {
        host: [0; 128],
        path: [0; 192],
        port,
        method: 0, /* NOVU_HTTP_GET */
        reserved: if tls { 0 } else { HTTP_FLAG_PLAIN },
        range_start: 0,
        range_len: 0,
        response_cap: out.len() as u32,
    };

    /* RFC 3986 3.3: the path may be empty and the query is the part that starts
     * with '?'. "http://host?q=1" therefore has an empty path and a query, and
     * split_url() hands it over as "?q=1". The request line needs an absolute
     * path, so the query is put behind the root: "GET /?q=1 HTTP/1.1". Without
     * the slash the line was "GET ?q=1 HTTP/1.1", which no server accepts. */
    let add_slash = !path.starts_with('/');
    let mut enc = [0u8; 192];
    let mut o = 0usize;

    if add_slash {
        enc[0] = b'/';
        o = 1;
    }
    /* RFC 3986 3.3: the request target is a URI path, not free text. A space in
     * it ends the request line early ("GET /a b.txt HTTP/1.1" tells the server
     * the version is "b.txt"), and any byte above 0x7E is not allowed in a URI
     * at all, so it has to travel percent-encoded. Typing "http://h/a b.txt" or
     * following <a href="中文.html"> therefore produced a request no server can
     * parse: the reply was a 400 with an empty page and a "Done" status, which
     * reads as a broken site rather than a broken address. Encode here, at the
     * boundary where the string stops being an address the user typed and
     * becomes bytes on the wire; a literal '%' is left alone so an address that
     * is already encoded is not encoded twice. */
    for &b in path.as_bytes() {
        if needs_pct(b) {
            if o + 3 >= enc.len() {
                return -2;
            }
            enc[o] = b'%';
            enc[o + 1] = HEX[(b >> 4) as usize];
            enc[o + 2] = HEX[(b & 0x0f) as usize];
            o += 3;
        } else {
            if o + 1 >= enc.len() {
                return -2;
            }
            enc[o] = b;
            o += 1;
        }
    }

    if host.len() >= 128 || o >= 192 {
        return -2;
    }
    req.host[..host.len()].copy_from_slice(host.as_bytes());
    req.path[..o].copy_from_slice(&enc[..o]);
    /* One line per request on the app side too: the kernel's own `[HTTP]`
     * lines only exist once the request reaches the service entry, so a
     * request that dies on the way there (a lookup that failed, an inbox with
     * no room) currently leaves the console completely silent and the browser
     * showing the same generic failure as a bad certificate. The scheme is in
     * the line because that is the half that differs between a request that
     * works and one that does not. */
    sys::write(if tls {
        b"[APP] http req tls\n"
    } else {
        b"[APP] http req plain\n"
    });
    let rc = sys::call(SYS_HTTPS, &req as *const HttpsReq as u64, out.as_mut_ptr() as u64,
                       out.len() as u64, 0);
    sys::write(if rc < 0 {
        b"[APP] http req refused\n"
    } else {
        b"[APP] http req ok\n"
    });
    rc
}

/* "http://host[:port]/path" or "https://host[:port]/path" -> (host, path,
 * port, tls). A bare host is refused: the scheme decides both the default port
 * and whether a certificate is expected, so guessing it would silently pick a
 * transport the user did not ask for. */
/* Case-insensitive strip of an ASCII prefix. RFC 3986 makes the scheme
 * case-insensitive, and strip_prefix() is byte-exact: "HTTP://host/x" was
 * refused at the door with "type an http:// address", and an href written in
 * capitals was read as a relative path and resolved against the page, so the
 * click asked for "http://host/HTTP://host/x" - a path no server has. The
 * length of an ASCII prefix is a byte offset that also lands on a char
 * boundary, so slicing the &str afterwards is safe. */
fn strip_prefix_ci<'a>(s: &'a str, p: &[u8]) -> Option<&'a str> {
    let b = s.as_bytes();

    if b.len() >= p.len() && b[..p.len()].eq_ignore_ascii_case(p) {
        Some(&s[p.len()..])
    } else {
        None
    }
}

/* The scheme decides both the default port and whether a certificate is
 * expected, so it is matched before anything else looks at the address. */
fn strip_scheme(url: &str) -> Option<(&str, bool, u16)> {
    if let Some(rest) = strip_prefix_ci(url, b"https://") {
        return Some((rest, true, PORT_HTTPS));
    }
    if let Some(rest) = strip_prefix_ci(url, b"http://") {
        return Some((rest, false, PORT_HTTP));
    }
    None
}

/* ---- 地址栏输入的 scheme 补全 -------------------------------------------
 *
 * 地址栏收到的常常不是一个 URL: "example.com/x"、"10.0.2.2:8000/" 都得先补上
 * "http://" 才能进 split_url。此前只有原样带 scheme 的地址能过闸门, 于是最常敲
 * 的两种输入都被 "请输入 http:// 或 https:// 地址" 挡下 - 一台机器明明就在
 * 网络里, 用户却得先知道本浏览器只认哪个前缀。
 *
 * 判断依据是 RFC 3986 3.1 的 scheme 文法: ALPHA *( ALPHA / DIGIT / "+" / "-" /
 * "." ) 后面紧跟 ':'. 这条文法会把 "localhost:8000" 也读成 scheme, 所以再加一条
 * 反向判断: 冒号之后到 (结尾|'/'|'?'|'#') 之间全是数字且不超过 5 位, 那是端口而
 * 不是 scheme, 仍然补 http://. 真正带了别的 scheme (ftp://, file://, mailto:)
 * 的输入不会被猜成 http, 而是明确报"不支持的协议" - 悄悄换传输比拒绝更坏。
 */
const SCHEME_AS_IS: u8 = 0;   /* 已经带 http(s):// 或 about:, 未改动 */
const SCHEME_ADDED: u8 = 1;   /* 补上了 http:// */
const SCHEME_UNKNOWN: u8 = 2; /* 是别的 scheme, 本浏览器不支持 */
const SCHEME_NOROOM: u8 = 3;  /* 补前缀会超出 URL_MAX */

fn ensure_scheme(buf: &mut [u8; URL_MAX], n: usize) -> (usize, u8) {
    let b = &buf[..n];

    if n == 0 || starts_ci(b, b"https://") || starts_ci(b, b"http://") || starts_ci(b, b"about:") {
        return (n, SCHEME_AS_IS);
    }
    let mut i = 0;
    if b[0].is_ascii_alphabetic() {
        i = 1;
        while i < n && (b[i].is_ascii_alphanumeric() || b[i] == b'+' || b[i] == b'-' || b[i] == b'.') {
            i += 1;
        }
        if i < n && b[i] == b':' {
            let mut j = i + 1;
            while j < n && b[j].is_ascii_digit() {
                j += 1;
            }
            let ndigits = j - (i + 1);
            /* "host:port" 与 "scheme:" 就靠冒号后面这一段区分。 */
            let port_like = ndigits > 0
                && ndigits <= 5
                && (j == n || b[j] == b'/' || b[j] == b'?' || b[j] == b'#');
            if !port_like {
                return (n, SCHEME_UNKNOWN);
            }
        }
    }
    const PREFIX: &[u8] = b"http://";
    if n + PREFIX.len() >= URL_MAX {
        return (n, SCHEME_NOROOM);
    }
    buf.copy_within(0..n, PREFIX.len());
    buf[..PREFIX.len()].copy_from_slice(PREFIX);
    (n + PREFIX.len(), SCHEME_ADDED)
}

fn split_url(url: &str) -> Option<(&str, &str, u16, bool)> {
    let (rest, tls, dport) = strip_scheme(url)?;
    /* The authority ends at the first '/', '?' or '#' (RFC 3986 3.2). Splitting
     * on '/' alone left the query inside the host name: "http://host?q=1" asked
     * DNS for a machine called "host?q=1", and a port that followed the host
     * ("http://h:80?q=1") only failed the digit check, so a perfectly legal
     * address never left the machine. */
    let end = rest.find(|c| c == '/' || c == '?' || c == '#').unwrap_or(rest.len());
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
    let (host, port) = match auth.rfind(':') {
        Some(c) => {
            let h = &auth[..c];
            let p = &auth[c + 1..];
            if h.is_empty() || p.is_empty() || p.len() > 5 {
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
            (h, v)
        }
        None => (auth, dport),
    };
    Some((host, path, port, tls))
}

/* A redirect chain is normal on the web (a bare name to a canonical path, an
 * http URL to its https twin), but it must end: a server that points the page
 * at itself would otherwise keep the browser inside one call forever. */
const MAX_REDIRECTS: usize = 4;

fn trim_blanks(s: &[u8]) -> &[u8] {
    let mut a = 0;
    let mut b = s.len();

    while a < b && (s[a] == b' ' || s[a] == b'\t') {
        a += 1;
    }
    while b > a && (s[b - 1] == b' ' || s[b - 1] == b'\t' || s[b - 1] == b'\r') {
        b -= 1;
    }
    &s[a..b]
}

/* One header value out of a response, matched case-insensitively on the field
 * name and trimmed like a client is expected to (RFC 7230 3.2.4). */
fn head_value<'a>(raw: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let end = find(raw, b"\r\n\r\n").unwrap_or(raw.len());
    let head = &raw[..end];
    let mut lines = head.split(|c| *c == b'\n');

    let _ = lines.next(); /* status line */
    for line in lines {
        let line = trim_cr(line);
        /* `name` already carries its colon ("location:"), so the match is the
         * whole prefix: comparing line[name.len()] against ':' instead - the
         * first version - looked one byte past the field name and found the
         * space before the value, so every Location header read as absent. */
        if starts_ci(line, name) {
            return Some(trim_blanks(&line[name.len()..]));
        }
    }
    None
}

/* ---- RFC 3986 5.2.4: dot-segment removal ---------------------------------
 *
 * A page at "http://h/a/b/" with <a href="../up.html"> resolves to
 * "/a/b/../up.html" if the segments are only concatenated, and a server that
 * does not normalise answers 404 for a link the author wrote correctly. The
 * unresolved form also wasted budget: fetch() refuses a path of 192 bytes or
 * more, so every "../" on a deep page ate into that limit for nothing.
 *
 * The algorithm is the one in the RFC, byte for byte: "../" and "./" are
 * dropped, "/./" becomes "/", "/../" pops the last output segment, and a
 * trailing "/." or "/.." leaves a directory slash behind. Empty segments
 * ("/a//b") are preserved because they are not dot segments. */

fn at_is(buf: &[u8], base: usize, at: usize, p: &[u8]) -> bool {
    base + at + p.len() <= buf.len() && &buf[base + at..base + at + p.len()] == p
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

        if at_is(buf, base, i, b"../") {
            i += 3;
        } else if at_is(buf, base, i, b"./") {
            i += 2;
        } else if at_is(buf, base, i, b"/./") {
            i += 2; /* input becomes "/..." */
        } else if rest == 2 && buf[base + i] == b'/' && buf[base + i + 1] == b'.' {
            i = plen;
            buf[base + o] = b'/';
            o += 1;
        } else if at_is(buf, base, i, b"/../") {
            i += 3; /* input becomes "/..." */
            o = pop_seg(buf, base, o);
        } else if rest == 3 && at_is(buf, base, i, b"/..") {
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
fn norm_url(buf: &mut [u8; URL_MAX], n: usize) -> usize {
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

/* Append up to three strings into a URL buffer, refusing anything that would
 * be truncated: a cut URL is a request for a page nobody asked for. */
fn concat_url(a: &str, b: &str, c: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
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
fn strip_frag(s: &str) -> &str {
    match s.find('#') {
        Some(i) => &s[..i],
        None => s,
    }
}

/* Resolve `loc` (a Location header or an href) against the page at `cur`, then
 * fold "." and ".." out of the result: what goes on the request line and into
 * the history is the normalised address (see remove_dots). */
fn resolve_url(cur: &str, loc: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
    let n = resolve_raw(cur, loc, out)?;

    Some(norm_url(out, n))
}

fn resolve_raw(cur: &str, loc: &str, out: &mut [u8; URL_MAX]) -> Option<usize> {
    /* A fragment never crosses the wire, and it must not take part in
     * resolution either: the relative branch used to read "#top" as a file
     * name and build "http://?top" - not even an address - so every in-page
     * anchor and every "?page=2" link was a dead link. */
    let loc = strip_frag(loc);
    if loc.is_empty() {
        /* Pure "#fragment": the same document. Re-request it rather than
         * jumping the scroll position, which this browser cannot do without
         * the anchor table. */
        return concat_url(strip_frag(cur), "", "", out);
    }
    if strip_scheme(loc).is_some() {
        return concat_url(loc, "", "", out);
    }
    let sep = cur.find("://")?;
    let scheme = &cur[..sep];
    let after = &cur[sep + 3..];
    let auth_end = after.find('/').unwrap_or(after.len());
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
        return concat_url(scheme, ":", loc, out);
    }
    if loc.starts_with('/') {
        return concat_url(base, loc, "", out);
    }
    if loc.starts_with('?') {
        /* Query-only: keep the path, replace the query. */
        return concat_url(base, if page.is_empty() { "/" } else { page }, loc, out);
    }
    /* Relative: everything up to and including the last '/' of the page path.
     * A bare "page.html" on "/a/b" becomes "/a/page.html"; on "/" it becomes
     * "/page.html" because the directory already ends with the slash. A page
     * with no path at all ("http://host") gets "/". */
    let dir = match page.rfind('/') {
        Some(i) => &page[..i + 1],
        None => "/",
    };
    concat_url(base, dir, loc, out)
}


fn find(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || hay.len() < needle.len() {
        return None;
    }
    let mut i = 0;

    while i + needle.len() <= hay.len() {
        if &hay[i..i + needle.len()] == needle {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() { c + 32 } else { c }
}

fn starts_ci(hay: &[u8], needle: &[u8]) -> bool {
    hay.len() >= needle.len()
        && hay.iter().zip(needle.iter()).all(|(a, b)| lower(*a) == lower(*b))
}

/* Status line plus a header scan: the body starts after the blank line, and
 * "transfer-encoding: chunked" has to be decoded before the body is markup. */
fn parse_head(raw: &[u8]) -> Option<(i32, usize, bool)> {
    let end = find(raw, b"\r\n\r\n")?;
    let head = &raw[..end];
    let mut code = 0i32;
    let mut i = 0;

    if !starts_ci(head, b"HTTP/") {
        return None;
    }
    while i < head.len() && head[i] != b' ' {
        i += 1;
    }
    while i < head.len() && head[i] == b' ' {
        i += 1;
    }
    while i < head.len() && head[i].is_ascii_digit() {
        code = code * 10 + (head[i] - b'0') as i32;
        i += 1;
    }
    let chunked = head
        .split(|c| *c == b'\n')
        .any(|l| starts_ci(trim_cr(l), b"transfer-encoding:") && contains_ci(l, b"chunked"));
    Some((code, end + 4, chunked))
}

fn trim_cr(l: &[u8]) -> &[u8] {
    if l.last() == Some(&b'\r') { &l[..l.len() - 1] } else { l }
}

fn contains_ci(hay: &[u8], needle: &[u8]) -> bool {
    let mut i = 0;

    while i + needle.len() <= hay.len() {
        if starts_ci(&hay[i..], needle) {
            return true;
        }
        i += 1;
    }
    false
}

fn hex_val(c: u8) -> Option<u32> {
    match c {
        b'0'..=b'9' => Some((c - b'0') as u32),
        b'a'..=b'f' => Some((c - b'a' + 10) as u32),
        b'A'..=b'F' => Some((c - b'A' + 10) as u32),
        _ => None,
    }
}

/* Chunked bodies are rewrapped in place: the read offset is always ahead of
 * the write offset, so the move is safe within one buffer. Returns the length
 * of the decoded body that starts at `start`. */
fn dechunk(buf: &mut [u8], start: usize, len: usize) -> usize {
    let mut r = start;
    let mut w = start;
    let end = start + len;

    while r < end {
        let mut size = 0usize;
        let mut digits = 0;

        while r < end {
            let c = buf[r];
            r += 1;
            if c == b'\r' || c == b'\n' {
                continue;
            }
            match hex_val(c) {
                Some(v) => {
                    size = size.wrapping_mul(16).wrapping_add(v as usize);
                    digits += 1;
                }
                None => break,
            }
        }
        if digits == 0 || size == 0 {
            break;
        }
        let take = size.min(end - r);
        for _ in 0..take {
            buf[w] = buf[r];
            w += 1;
            r += 1;
        }
        r += 2; /* the CRLF that closes every chunk */
    }
    w - start
}

/* ---- HTML to text ------------------------------------------------------ */

const BLOCK_TAGS: [&[u8]; 26] = [
    b"p", b"br", b"div", b"li", b"ul", b"ol", b"tr", b"table", b"section",
    b"article", b"header", b"footer", b"nav", b"h1", b"h2", b"h3", b"h4",
    b"h5", b"h6", b"blockquote", b"pre", b"hr", b"form", b"dd", b"dt",
    b"figure",
];

fn tag_is(name: &[u8], want: &[u8]) -> bool {
    name.len() == want.len() && starts_ci(name, want)
}

/* ---- links ------------------------------------------------------------- */

fn link_url(i: usize) -> &'static [u8] {
    let n = unsafe { *core::ptr::addr_of!(LINK_LEN).cast::<u16>().add(i) } as usize;

    unsafe {
        core::slice::from_raw_parts(core::ptr::addr_of!(LINK_URL).cast::<u8>().add(i * URL_MAX), n)
    }
}

fn span(i: usize) -> (u16, u16, u8) {
    unsafe { *core::ptr::addr_of!(SPANS).cast::<(u16, u16, u8)>().add(i) }
}

fn link_reset() {
    unsafe {
        *core::ptr::addr_of_mut!(NLINK) = 0;
        *core::ptr::addr_of_mut!(NSPAN) = 0;
    }
}

/* `href` inside a tag, quoted or bare. Returns the length copied. */
fn find_href(tag: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut i = 0;

    while i + 4 <= tag.len() {
        if starts_ci(&tag[i..], b"href")
            && (i == 0 || tag[i - 1].is_ascii_whitespace())
        {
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
                } else if tag[j].is_ascii_whitespace() || tag[j] == b'/' {
                    break;
                }
                j += 1;
            }
            let n = (j - start).min(out.len() - 1);
            out[..n].copy_from_slice(&tag[start..start + n]);
            out[n] = 0;
            return if n > 0 { Some(n) } else { None };
        }
        i += 1;
    }
    None
}

/* The link that owns text byte `off`, if any. A line can hold several links,
 * so every link question is asked per byte instead of per line: the old
 * row-only hit test sent a click on the second of two links to the first, and
 * a click on the plain words of a link line navigated too. */
fn span_at(off: usize) -> Option<u8> {
    let count = unsafe { *core::ptr::addr_of!(NSPAN) } as usize;

    for i in 0..count {
        let (a, b, li) = span(i);
        if (a as usize) <= off && off < (b as usize) {
            return Some(li);
        }
    }
    None
}

/* The link under a click at `x` inside line `(s, len)`. `x` walks the glyphs
 * the painter would draw, so the answer is the character the user actually
 * pointed at - and nothing at all for the space right of a short line. */
fn link_at(x: i32, s: u16, len: u16) -> Option<u8> {
    let t = text();
    let lo = s as usize;
    let hi = lo + len as usize;
    let mut cx = body_x() as i32;
    let mut i = lo;
    let mut hit = None;
    let mut at = 0usize;

    if x >= cx {
        while i < hi {
            let nx = utf8_next(t, i).min(hi);
            let c = core::str::from_utf8(&t[i..nx]).unwrap_or(" ");
            let w = ui::width(c).max(0) as i32;
            at = i - lo;
            if x < cx + w {
                hit = span_at(i);
                break;
            }
            cx += w;
            i = nx;
        }
    }
    trace_click(x, s, len, at as i32, cx, match hit { Some(v) => v as i32, None => -1 });
    hit
}

/* One diagnostic line per body click. A link that refuses to follow used to
 * leave nothing behind: the click arrived, the page stayed, and there was no
 * way to tell a miss from a bad href from a dead resolver. */
fn trace_click(x: i32, s: u16, len: u16, at: i32, cx: i32, li: i32) {
    let mut b = [0u8; 96];
    let mut n = 0;

    push_lit(&mut b, &mut n, b"[WEB] click x=");
    push_num(&mut b, &mut n, x);
    push_lit(&mut b, &mut n, b" line=");
    push_num(&mut b, &mut n, s as i32);
    push_lit(&mut b, &mut n, b"+");
    push_num(&mut b, &mut n, len as i32);
    push_lit(&mut b, &mut n, b" at=");
    push_num(&mut b, &mut n, at);
    push_lit(&mut b, &mut n, b" cx=");
    push_num(&mut b, &mut n, cx);
    push_lit(&mut b, &mut n, b" link=");
    push_num(&mut b, &mut n, li);
    push_lit(&mut b, &mut n, b"\n");
    sys::write(&b[..n]);
}

/* One line per wheel notch. Same reason as the click trace: "the wheel does
 * nothing" is otherwise indistinguishable from "the notch never arrived". */
fn trace_wheel(x: i32, y: i32, notches: i32, from: i32, to: i32) {
    let mut b = [0u8; 80];
    let mut n = 0;

    push_lit(&mut b, &mut n, b"[WEB] wheel x=");
    push_num(&mut b, &mut n, x);
    push_lit(&mut b, &mut n, b" y=");
    push_num(&mut b, &mut n, y);
    push_lit(&mut b, &mut n, b" n=");
    push_num(&mut b, &mut n, notches);
    push_lit(&mut b, &mut n, b" scroll=");
    push_num(&mut b, &mut n, from);
    push_lit(&mut b, &mut n, b"->");
    push_num(&mut b, &mut n, to);
    push_lit(&mut b, &mut n, b"\n");
    sys::write(&b[..n]);
}

fn push_lit(out: &mut [u8], n: &mut usize, s: &[u8]) {    for c in s {
        if *n < out.len() {
            out[*n] = *c;
            *n += 1;
        }
    }
}

fn push_num(out: &mut [u8], n: &mut usize, v: i32) {
    let mut d = [0u8; 11];
    let mut k = 0;
    let mut v = v;
    let neg = v < 0;

    if neg {
        v = -v;
    }
    if v == 0 {
        d[0] = b'0';
        k = 1;
    }
    while v > 0 {
        d[k] = b'0' + (v % 10) as u8;
        v /= 10;
        k += 1;
    }
    if neg {
        push_lit(out, n, b"-");
    }
    while k > 0 {
        k -= 1;
        let one = [d[k]];
        push_lit(out, n, &one);
    }
}

/* One body line, split where its links are. Only the linked runs take the
 * accent colour and the underline, so prose with two links on one line keeps
 * both of them visible and each owns its own words. */
fn paint_line(w: &mut wm::Win, t: &[u8], x: i16, y: i16, s: u16, len: u16) {
    let hi = s as usize + len as usize;
    let mut x = x;
    let mut i = s as usize;

    while i < hi {
        let li = span_at(i);
        let run = i;
        loop {
            i = utf8_next(t, i).min(hi);
            if i >= hi || span_at(i) != li {
                break;
            }
        }
        let piece = core::str::from_utf8(&t[run..i]).unwrap_or("");
        match li {
            Some(_) => {
                let x0 = x;
                x = paint(w, x, y, ui::accent(), piece);
                w.fill(x0, y + ui::px(13), (x - x0).max(0), 1, ui::accent());
            }
            None => x = paint(w, x, y, ui::text(), piece),
        }
    }
}

fn push_nl(out: &mut [u8], n: &mut usize) {
    if *n > 0 && out[*n - 1] != b'\n' && *n + 1 < out.len() {
        out[*n] = b'\n';
        *n += 1;
    }
}

fn push_byte(out: &mut [u8], n: &mut usize, c: u8) {
    if *n + 1 < out.len() {
        out[*n] = c;
        *n += 1;
    }
}

fn decode_entity(src: &[u8], i: &mut usize, out: &mut [u8], n: &mut usize) {
    /* Entities are short; a miss copies the '&' and lets the text through. */
    let rest = &src[*i..];
    let semi = rest.iter().take(12).position(|c| *c == b';');

    if let Some(s) = semi {
        let name = &rest[1..s];
        let ch: Option<char> = if let Some(num) = name.strip_prefix(b"#") {
            if let Some(hex) = num.strip_prefix(b"x").or_else(|| num.strip_prefix(b"X")) {
                core::str::from_utf8(hex).ok().and_then(|t| u32::from_str_radix(t, 16).ok())
                    .and_then(char::from_u32)
            } else {
                core::str::from_utf8(num).ok().and_then(|t| t.parse::<u32>().ok())
                    .and_then(char::from_u32)
            }
        } else if tag_is(name, b"amp") {
            Some('&')
        } else if tag_is(name, b"lt") {
            Some('<')
        } else if tag_is(name, b"gt") {
            Some('>')
        } else if tag_is(name, b"quot") {
            Some('"')
        } else if tag_is(name, b"apos") {
            Some('\'')
        } else if tag_is(name, b"nbsp") {
            Some(' ')
        } else if tag_is(name, b"mdash") {
            Some('-')
        } else if tag_is(name, b"ndash") {
            Some('-')
        } else if tag_is(name, b"hellip") {
            Some('.')
        } else {
            None
        };
        if let Some(c) = ch {
            let mut enc = [0u8; 4];
            for b in c.encode_utf8(&mut enc).as_bytes() {
                push_byte(out, n, *b);
            }
            *i += s + 1;
            return;
        }
    }
    push_byte(out, n, b'&');
    *i += 1;
}

/* A deliberately small reader: skip script/style bodies, drop every tag, keep
 * the text, turn block elements into line breaks and decode the entities a
 * plain page actually uses. */
fn strip_html(src: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0;
    let mut i = 0;
    /* The open <a> and the text offset it started at, so </a> can close the
     * span even when the anchor holds other tags. */
    let mut open_link: Option<(u8, u16)> = None;

    link_reset();

    while i < src.len() {
        match src[i] {
            b'<' => {
                let close = src[i..].iter().position(|c| *c == b'>');
                let Some(len) = close else { break };
                let mut name_start = i + 1;
                if name_start < i + len && (src[name_start] == b'/' || src[name_start] == b'!') {
                    name_start += 1;
                }
                let mut name_end = name_start;
                while name_end < i + len
                    && !src[name_end].is_ascii_whitespace() && src[name_end] != b'/'
                {
                    name_end += 1;
                }
                let name = &src[name_start..name_end];
                let is_close = i + 1 < src.len() && src[i + 1] == b'/';

                if tag_is(name, b"a") {
                    if is_close {
                        if let Some((li, start)) = open_link {
                            let nspan = unsafe { *core::ptr::addr_of!(NSPAN) } as usize;
                            if nspan < SPAN_MAX && n > start as usize {
                                unsafe {
                                    *core::ptr::addr_of_mut!(SPANS).cast::<(u16, u16, u8)>()
                                        .add(nspan) = (start, n as u16, li);
                                    *core::ptr::addr_of_mut!(NSPAN) = (nspan + 1) as u8;
                                }
                            }
                            open_link = None;
                        }
                    } else if open_link.is_none() {
                        let nl = unsafe { *core::ptr::addr_of!(NLINK) } as usize;
                        let mut buf = [0u8; URL_MAX];
                        if nl < LINK_MAX && find_href(&src[name_end..i + len], &mut buf).is_some() {
                            let hl = buf.iter().position(|c| *c == 0).unwrap_or(0);
                            unsafe {
                                let dst = core::ptr::addr_of_mut!(LINK_URL).cast::<u8>()
                                    .add(nl * URL_MAX);
                                core::ptr::copy_nonoverlapping(buf.as_ptr(), dst, hl);
                                *dst.add(hl) = 0;
                                *core::ptr::addr_of_mut!(LINK_LEN).cast::<u16>().add(nl) = hl as u16;
                                *core::ptr::addr_of_mut!(NLINK) = (nl + 1) as u8;
                            }
                            open_link = Some((nl as u8, n as u16));
                        }
                    }
                }

                if !is_close && (tag_is(name, b"script") || tag_is(name, b"style")) {
                    /* Skip to the matching close tag; a page without one ends
                     * the document rather than dumping code as text. */
                    let mut j = i + len + 1;
                    let mut found = false;
                    while j + 8 <= src.len() {
                        if src[j] == b'<'
                            && (starts_ci(&src[j..], b"</script") || starts_ci(&src[j..], b"</style"))
                        {
                            if let Some(k) = src[j..].iter().position(|c| *c == b'>') {
                                i = j + k + 1;
                                found = true;
                            }
                            break;
                        }
                        j += 1;
                    }
                    if !found {
                        i = src.len();
                    }
                    push_nl(out, &mut n);
                    continue;
                }
                for b in BLOCK_TAGS {
                    if tag_is(name, b) {
                        push_nl(out, &mut n);
                    }
                }
                if tag_is(name, b"td") || tag_is(name, b"th") {
                    push_byte(out, &mut n, b' ');
                }
                i += len + 1;
            }
            b'&' => decode_entity(src, &mut i, out, &mut n),
            b'\r' => i += 1,
            b'\n' | b'\t' | b' ' => {
                if n > 0 && out[n - 1] != b' ' && out[n - 1] != b'\n' {
                    push_byte(out, &mut n, b' ');
                }
                i += 1;
            }
            c if c < 0x20 => i += 1,
            c => {
                push_byte(out, &mut n, c);
                i += 1;
            }
        }
    }
    n
}

/* ---- layout ------------------------------------------------------------ */

fn measured(bytes: &[u8]) -> i16 {
    ui::width(core::str::from_utf8(bytes).unwrap_or(""))
}

/* Greedy word wrap against the painter's own measurement. A word that does not
 * fit on a fresh line is split at a character boundary, so a long URL or a
 * Chinese run without spaces still makes progress.
 *
 * The line length is decided by the *width* alone. It used to be capped at
 * LINE_BYTES (92) because a single WM text op carries at most NWM_TEXT_MAX
 * (96) bytes, and that cap, not the column, was cutting words in half: on the
 * example.com page "This is not a service" came out as "…not a s" / "ervice…"
 * with 160 px of the line unused. Long lines are now painted in several ops
 * (paint() below), so wrapping and drawing agree on the only limit that
 * matters - the available width. */
fn utf8_next(src: &[u8], i: usize) -> usize {
    (i + utf8_len(src[i])).min(src.len())
}

fn wrap(_w: &wm::Win, src: &[u8], width: i16) -> usize {
    let table = lines();
    let mut n = 0usize;
    let mut pos = 0usize;

    while pos < src.len() && n < MAX_LINES {
        while pos < src.len() && (src[pos] == b' ' || src[pos] == b'\n') {
            pos += 1;
        }
        if pos >= src.len() {
            break;
        }
        let start = pos;
        /* A hard line break ends the line; otherwise the column width does. */
        let mut ceiling = src.len();
        let mut nl = start;
        while nl < src.len() {
            if src[nl] == b'\n' {
                ceiling = nl;
                break;
            }
            nl += 1;
        }
        let mut end = start;
        let mut p = start;

        while p < ceiling {
            if src[p] == b' ' {
                p += 1;
                continue;
            }
            let ws = p;
            while p < ceiling && src[p] != b' ' && src[p] != b'\n' {
                p += 1;
            }
            if measured(&src[start..p]) <= width {
                end = p;
                continue;
            }
            if end == start {
                /* One word wider than the column: cut it. */
                let mut cut = ws;
                let mut q = ws;
                while q < p {
                    let next = utf8_next(src, q).min(p);
                    if measured(&src[start..next]) > width && q > start {
                        break;
                    }
                    cut = next;
                    q = next;
                }
                end = if cut > start { cut } else { utf8_next(src, start) };
            }
            break;
        }
        if end <= start {
            end = utf8_next(src, start);
        }
        /* A line must not end on an opening quote or bracket. Chinese has no
         * spaces to break at, so the greedy cut strands "“" or "（" at the
         * right edge and the next line starts with its closing half (the
         * about page opened its second line with "前往”"). Pull the break
         * back one character; if that empties the line the cut stands. */
        let open = tail_len_open(src, end);
        if open > 0 && end - open > start {
            end -= open;
        }
        while end < src.len() && src[end] == b' ' {
            end += 1;
        }
        let take = end - start;
        table[n] = (start as u16, take as u16);
        n += 1;
        pos = end;
    }
    n
}

fn utf8_len(c: u8) -> usize {
    if c < 0x80 { 1 } else if c & 0xE0 == 0xC0 { 2 } else if c & 0xF0 == 0xE0 { 3 } else { 4 }
}

/* Length of a UTF-8 sequence that must never sit at the end of a line:
 * “ U+201C, （ U+FF08, 《 U+300A, 「 U+300C. Returns 0 for anything else. */
fn tail_len_open(src: &[u8], end: usize) -> usize {
    const OPEN: [&[u8]; 4] = [
        b"\xe2\x80\x9c",
        b"\xef\xbc\x88",
        b"\xe3\x80\x8a",
        b"\xe3\x80\x8c",
    ];

    for o in OPEN {
        if end >= o.len() && &src[end - o.len()..end] == o {
            return o.len();
        }
    }
    0
}

/* The status line carries a byte count when the response was a document and
 * the reason when it was not; the field is 64 bytes and printed as-is. */
fn set_detail(p: &mut Page, s: &str) {
    p.detail_len = copy_str(&mut p.detail, s);
}

fn digits(mut v: u64, out: &mut [u8]) -> usize {
    let mut tmp = [0u8; 20];
    let mut n = 0;

    if v == 0 {
        out[0] = b'0';
        return 1;
    }
    while v > 0 && n < tmp.len() {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    for i in 0..n {
        out[i] = tmp[n - 1 - i];
    }
    n
}

/* Case-insensitive byte search; the HTML tag names this needs are ASCII. */
fn find_ci(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || hay.len() < needle.len() {
        return None;
    }
    for i in 0..=hay.len() - needle.len() {
        if hay[i..i + needle.len()].eq_ignore_ascii_case(needle) {
            return Some(i);
        }
    }
    None
}

/* The window title follows the page's <title>, the way a desktop browser names
 * its window; the WM cuts the text on a character boundary and to 24 bytes.
 * Tags inside the title are dropped and runs of whitespace collapse to one
 * space, so a pretty-printed title does not leave a gap. Missing title, or one
 * that is only whitespace, yields 0 and the caller keeps its own fallback. */
fn page_title(html: &[u8], out: &mut [u8]) -> usize {
    let Some(at) = find_ci(html, b"<title") else { return 0 };
    let mut i = at + 6;
    while i < html.len() && html[i] != b'>' {
        i += 1;
    }
    if i >= html.len() {
        return 0;
    }
    i += 1;
    let end = find_ci(&html[i..], b"</title").map(|e| i + e).unwrap_or(html.len());
    let mut n = 0;
    let mut in_tag = false;

    for &b in &html[i..end] {
        if b == b'<' {
            in_tag = true;
            continue;
        }
        if b == b'>' {
            in_tag = false;
            continue;
        }
        if in_tag {
            continue;
        }
        let b = if b == b'\n' || b == b'\r' || b == b'\t' { b' ' } else { b };
        if b == b' ' && (n == 0 || out[n - 1] == b' ') {
            continue;
        }
        if n + 1 >= out.len() {
            break;
        }
        out[n] = b;
        n += 1;
    }
    while n > 0 && out[n - 1] == b' ' {
        n -= 1;
    }
    /* The buffer is 32 bytes and a Chinese title is three bytes a character,
     * so the copy usually stops inside a sequence. Back off to the last
     * boundary: the caller only ever sees text it can display. */
    for k in (1..=n).rev() {
        if core::str::from_utf8(&out[..k]).is_ok() {
            return k;
        }
    }
    0
}

const ABOUT: &[u8] = b"<h1>Novus Web</h1>\
<p>\xe8\xbf\x99\xe6\x98\xaf Novus OS \xe7\x9a\x84\xe6\xb5\x8f\xe8\xa7\x88\xe5\x99\xa8\xe3\x80\x82\
\xe5\x9c\xb0\xe5\x9d\x80\xe6\xa0\x8f\xe9\x87\x8c\xe7\x9b\xb4\xe6\x8e\xa5\xe8\xbe\x93\xe5\x85\xa5\xe5\x9c\xb0\xe5\x9d\x80\xe5\x8d\xb3\xe5\x8f\xaf\xef\xbc\x8chttp:// \xe5\x8f\xaf\xe4\xbb\xa5\xe7\x9c\x81\xe7\x95\xa5\xef\xbc\x8c\
\xe6\x8c\x89\xe5\x9b\x9e\xe8\xbd\xa6\xe6\x88\x96\xe2\x80\x9c\xe5\x89\x8d\xe5\xbe\x80\xe2\x80\x9d\xe9\x94\xae\xe5\xbc\x80\xe5\xa7\x8b\xe5\x8a\xa0\xe8\xbd\xbd\xe3\x80\x82</p>\
<ul><li>SYS_HTTPS \xe8\xb4\x9f\xe8\xb4\xa3 DNS \xe3\x80\x81TLS\xef\xbc\x88https\xef\xbc\x89\xe6\x88\x96\xe6\x98\x8e\xe6\x96\x87 HTTP\xef\xbc\x88http\xef\xbc\x89\xe4\xb8\x8e\xe8\xaf\xb7\xe6\xb1\x82\xe5\x8f\x91\xe9\x80\x81\xef\xbc\x9b</li>\
<li>\xe6\x9c\xac\xe9\xa1\xb5\xe5\xb1\x95\xe5\xbc\x80\xe5\xb1\x82\xe5\x9c\xa8\xe5\xba\x94\xe7\x94\xa8\xe5\x86\x85\xef\xbc\x9a\xe7\x8a\xb6\xe6\x80\x81\xe8\xa1\x8c\xe3\x80\x81 chunked \xe8\xa7\xa3\xe7\xa0\x81\xe3\x80\x81 HTML \xe5\x88\xb0\xe6\x96\x87\xe6\x9c\xac\xe3\x80\x81\xe6\x8d\xa2\xe8\xa1\x8c\xe3\x80\x82</li>\
<li>\xe4\xb8\x8a\xe4\xb8\x8b\xe9\x94\xae\xe6\xbb\x9a\xe5\x8a\xa8\xe4\xb8\x80\xe8\xa1\x8c\xef\xbc\x8cPgUp / PgDn \xe6\x95\xb4\xe5\xb1\x8f\xe7\xbf\xbb\xe9\xa1\xb5\xef\xbc\x8cHome / End \xe5\x88\xb0\xe9\xa6\x96\xe5\xb0\xbe\xef\xbc\x8cF5 \xe9\x87\x8d\xe6\x96\xb0\xe8\xbd\xbd\xe5\x85\xa5\xe3\x80\x82</li>\
<li>\xe5\xb7\xa5\xe5\x85\xb7\xe6\xa0\x8f\xe7\x9a\x84 &lt; &gt; \xe6\x88\x96\xe5\xb7\xa6\xe5\x8f\xb3\xe9\x94\xae\xe5\x9b\x9e\xe9\x80\x80\xe4\xb8\x8e\xe5\x89\x8d\xe8\xbf\x9b\xe3\x80\x82</li></ul>\
<p>\xe5\xa6\x82\xe6\x9e\x9c\xe7\xbd\x91\xe7\xbb\x9c\xe6\x88\x96\xe8\xaf\x81\xe4\xb9\xa6\xe9\x93\xbe\xe4\xb8\x8d\xe5\x8f\xaf\xe7\x94\xa8\xef\xbc\x8c\
\xe9\xa1\xb5\xe9\x9d\xa2\xe4\xbc\x9a\xe5\x81\x9c\xe5\x9c\xa8\xe8\xbf\x99\xe9\x87\x8c\xe8\x80\x8c\xe4\xb8\x8d\xe4\xbc\x9a\xe7\xa9\xba\xe7\x99\xbd\xe3\x80\x82</p>\
<p><a href=\x22about:keys\x22>\xe6\x9f\xa5\xe7\x9c\x8b\xe5\x85\xa8\xe9\x83\xa8\xe5\xbf\xab\xe6\x8d\xb7\xe9\x94\xae</a></p>";

/* A second built-in page, reachable only by following the link above: it is
 * how a link gets exercised with no network at all. */
const ABOUT_KEYS: &[u8] = b"<h1>\xe5\xbf\xab\xe6\x8d\xb7\xe9\x94\xae</h1><p>\xe4\xb8\x8b\xe9\x9d\xa2\xe8\xbf\x99\xe4\xba\x9b\xe9\x94\xae\xe5\x9c\xa8\xe4\xbb\xbb\xe4\xbd\x95\xe9\xa1\xb5\xe9\x9d\xa2\xe9\x83\xbd\xe6\x9c\x89\xe6\x95\x88\xe3\x80\x82</p><ul><li>\xe5\x9b\x9e\xe8\xbd\xa6\xef\xbc\x9a\xe5\x89\x8d\xe5\xbe\x80\xe5\x9c\xb0\xe5\x9d\x80\xe6\xa0\x8f\xe9\x87\x8c\xe7\x9a\x84\xe5\x9c\xb0\xe5\x9d\x80</li><li>Esc\xef\xbc\x9a\xe5\x8f\x96\xe6\xb6\x88\xe5\x9c\xb0\xe5\x9d\x80\xe6\xa0\x8f\xe7\x9a\x84\xe7\xbc\x96\xe8\xbe\x91\xef\xbc\x8c\xe5\x9b\x9e\xe5\x88\xb0\xe9\xa1\xb5\xe9\x9d\xa2</li><li>\xe4\xb8\x8a\xe4\xb8\x8b\xe9\x94\xae\xef\xbc\x9a\xe6\xbb\x9a\xe5\x8a\xa8\xe4\xb8\x80\xe8\xa1\x8c</li><li>PgUp / PgDn\xef\xbc\x9a\xe6\x95\xb4\xe5\xb1\x8f\xe7\xbf\xbb\xe9\xa1\xb5</li><li>Home / End\xef\xbc\x9a\xe5\x88\xb0\xe9\xa6\x96\xe5\xb0\xbe</li><li>F5\xef\xbc\x9a\xe9\x87\x8d\xe6\x96\xb0\xe8\xbd\xbd\xe5\x85\xa5\xe5\xbd\x93\xe5\x89\x8d\xe9\xa1\xb5</li><li>\xe5\xb7\xa6\xe5\x8f\xb3\xe9\x94\xae\xef\xbc\x9a\xe5\x90\x8e\xe9\x80\x80 / \xe5\x89\x8d\xe8\xbf\x9b</li><li>\xe7\x82\xb9\xe5\x87\xbb\xe5\xb8\xa6\xe4\xb8\x8b\xe5\x88\x92\xe7\xba\xbf\xe7\x9a\x84\xe6\x96\x87\xe5\xad\x97\xef\xbc\x9a\xe8\xb7\x9f\xe9\x9a\x8f\xe9\x93\xbe\xe6\x8e\xa5</li></ul><p><a href=\x22about:novus\x22>\xe5\x9b\x9e\xe5\x88\xb0\xe5\x86\x85\xe7\xbd\xae\xe9\xa1\xb5\xe9\x9d\xa2</a></p>";

/* "http://host?q" is an ordinary URL: the query hangs off "/" and the server
 * has to see a request target. split_url() cuts the authority at '/' alone, so
 * the '?' was read as part of the host name ("8004?probe=1" is not a port) and
 * the address was refused before a socket was ever opened. Put the implied
 * path in first; a URL with no room for that one byte was already too long to
 * be a request. */
fn insert_root_path(buf: &mut [u8; URL_MAX], n: usize) -> usize {
    let b = &buf[..n];
    let start = if b.len() >= 8 && b[..8].eq_ignore_ascii_case(b"https://") {
        8
    } else if b.len() >= 7 && b[..7].eq_ignore_ascii_case(b"http://") {
        7
    } else {
        return n;
    };
    let mut q = start;

    while q < n && buf[q] != b'/' && buf[q] != b'?' {
        q += 1;
    }
    if q >= n || buf[q] != b'?' {
        return n; /* the authority is already followed by a path */
    }
    if n + 1 >= URL_MAX {
        return n;
    }
    buf.copy_within(q..n, q + 1);
    buf[q] = b'/';
    n + 1
}

fn load(w: &mut wm::Win, p: &mut Page) {
    /* The address is copied out of the page record first: the load then
     * mutates that record (status, detail, scroll) while the parsed host and
     * path borrow this stack copy. */
    let mut ubuf = [0u8; URL_MAX];
    let mut un = p.url_len.min(URL_MAX);

    ubuf[..un].copy_from_slice(&p.url[..un]);
    /* ASCII whitespace around a typed address is not part of it: every browser
     * trims it, because the most common way to get one is a copy-paste that
     * brought a trailing space or newline along. Here the space went into the
     * path ("/a b.txt " asked for a file whose name ends in spaces) and the newline
     * into the host name, so the page 404'd or the lookup failed for an address
     * that was right except for one invisible byte. The bar and the history
     * entry are rewritten to the trimmed form so a reload stays consistent. */
    while un > 0 && (ubuf[0] == b' ' || ubuf[0] == b'\t') {
        ubuf.copy_within(1..un, 0);
        un -= 1;
    }
    while un > 0 && (ubuf[un - 1] == b' ' || ubuf[un - 1] == b'\t' || ubuf[un - 1] == b'\r') {
        un -= 1;
    }
    if un != p.url_len {
        p.url_len = un;
        p.url[..un].copy_from_slice(&ubuf[..un]);
        p.url[un] = 0;
        if p.hcount > 0 {
            let dst = hist_url(p.hpos);
            dst[..un].copy_from_slice(&ubuf[..un]);
            dst[un] = 0;
            hist_set_len(p.hpos, un as u16);
        }
    }
    let (un2, sfix) = ensure_scheme(&mut ubuf, un);
    un = un2;
    if sfix == SCHEME_UNKNOWN {
        p.ok = false;
        p.status = ui::l("不支持的协议，只支持 http 与 https", "Unsupported scheme: only http and https");
        set_detail(p, "");
        p.nlines = 0;
        return;
    }
    if sfix == SCHEME_NOROOM {
        p.ok = false;
        p.status = ui::l("地址过长", "Address too long");
        set_detail(p, "");
        p.nlines = 0;
        return;
    }
    un = insert_root_path(&mut ubuf, un);
    /* A typed address can carry dot segments too ("http://h/a/../b"), and the
     * address bar must end up showing what was fetched. */
    un = norm_url(&mut ubuf, un);
    let url = core::str::from_utf8(&ubuf[..un]).unwrap_or("");

    p.scroll = 0;
    link_reset();
    if let Some(rest) = strip_prefix_ci(url, b"about:") {
        let page = if rest == "keys" { ABOUT_KEYS } else { ABOUT };
        p.ok = true;
        p.status = ui::l("内置页面", "Built-in page");
        set_detail(p, if rest == "keys" { "about:keys" } else { "about:novus" });
        w.set_title(ui::l("Novus 浏览器", "Novus Web"));
        let mut t = text();
        let tl = strip_html(page, &mut t);
        p.nlines = wrap(w, &t[..tl], body_w());
        return;
    }
    if strip_scheme(url).is_none() {
        p.ok = false;
        p.status = if un == 0 {
            ui::l("请输入地址", "Type an address")
        } else {
            ui::l("地址无法解析", "Cannot parse that address")
        };
        set_detail(p, "");
        p.nlines = 0;
        return;
    }
    /* IPv6 字面量: 这一层的网栈只有 IPv4 (kernel/trap.c 的 host 解析只认点分
     * 十进制), 而 "[::1]:8000" 进 split_url 会被 rfind(':') 当成坏端口, 用户看到
     * 的是"地址无法解析" - 像是自己写错了. 明确说清这一层不支持, 而不是让一个
     * 合法地址背锅。 */
    if let Some((rest, _, _)) = strip_scheme(url) {
        if rest.starts_with('[') {
            p.ok = false;
            p.status = ui::l("暂不支持 IPv6 地址", "IPv6 addresses are not supported yet");
            set_detail(p, "");
            p.nlines = 0;
            return;
        }
    }
    p.status = ui::l("正在加载…", "Loading…");
    let buf = raw();
    let mut hops = 0usize;
    /* Each of these is written once, on the iteration that ends the redirect
     * chain, so none of them needs `mut` - the compiler said so and warning
     * noise in this build is how a real one gets missed. */
    let code: i32;
    let body_at: usize;
    let chunked: bool;
    let mut got: usize;

    loop {
        let url = core::str::from_utf8(&ubuf[..un]).unwrap_or("");
        let Some((host, path, port, tls)) = split_url(url) else {
            p.ok = false;
            p.status = ui::l("地址无法解析", "Cannot parse that address");
            set_detail(p, "");
            p.nlines = 0;
            return;
        };

        if hops == 0 {
            set_detail(p, host);
            draw(w, p);
        }
        let rc = fetch(host, path, port, tls, buf);

        if rc < 0 {
            p.ok = false;
            p.status = match rc {
                -2 => ui::l("地址过长", "Address too long"),
                _ => ui::l("连接失败：网络或证书链不可用", "Connection failed: network or CA bundle"),
            };
            p.nlines = 0;
            return;
        }
        got = rc as usize;
        let Some((c, b, ch)) = parse_head(&buf[..got]) else {
            p.ok = false;
            p.status = ui::l("响应不是 HTTP", "Response is not HTTP");
            p.nlines = 0;
            return;
        };
        /* 301/302/303/307/308 carry no page: the body is at best a short
         * "moved here" stub, so rendering it left the window blank under a
         * "Done" status. Follow the Location instead, up to a bounded chain. */
        if c >= 300 && c < 400 && hops < MAX_REDIRECTS {
            let mut nbuf = [0u8; URL_MAX];
            let mut next: Option<usize> = None;

            if let Some(loc) = head_value(&buf[..got], b"location:") {
                if let Ok(l) = core::str::from_utf8(loc) {
                    next = resolve_url(url, l, &mut nbuf);
                }
            }
            if let Some(n) = next {
                ubuf[..n].copy_from_slice(&nbuf[..n]);
                un = n;
                hops += 1;
                p.status = ui::l("正在跟随重定向…", "Following a redirect…");
                set_detail(p, "");
                draw(w, p);
                continue;
            }
        }
        code = c;
        body_at = b;
        chunked = ch;
        break;
    }

    /* The bar names the page that is actually on screen, so a chain leaves the
     * final address behind. The history entry is rewritten instead of added:
     * Back goes to the page before the chain, not to its first hop. */
    if un != p.url_len || ubuf[..un] != p.url[..p.url_len] {
        p.url_len = un;
        p.url[..un].copy_from_slice(&ubuf[..un]);
        p.url[un] = 0;
        if p.hcount > 0 {
            let dst = hist_url(p.hpos);
            dst[..un].copy_from_slice(&ubuf[..un]);
            dst[un] = 0;
            hist_set_len(p.hpos, un as u16);
        }
    }
    let final_url = core::str::from_utf8(&ubuf[..un]).unwrap_or("");
    /* A redirect chain rewrote the address, so put the caret at its end: an
     * edit that starts right after a page loads must not insert in the middle
     * of the old URL. */
    p.caret = p.url_len;
    let host = split_url(final_url).map(|(h, _, _, _)| h).unwrap_or("");
    let body_len = if chunked {
        dechunk(buf, body_at, got - body_at)
    } else {
        got - body_at
    };
    /* The title bar names the page; a page without a usable title is named by
     * its host, which is what the address already shows. */
    let mut tb = [0u8; 32];
    let tn = page_title(&buf[body_at..body_at + body_len], &mut tb);
    let title = if tn > 0 {
        core::str::from_utf8(&tb[..tn]).unwrap_or(host)
    } else {
        host
    };
    w.set_title(title);
    let mut t = text();

    let tl = strip_html(&buf[body_at..body_at + body_len], &mut t);
    p.nlines = wrap(w, &t[..tl], body_w());
    p.ok = code >= 200 && code < 300;

    let mut d = [0u8; 64];
    let mut n = 0;
    n += digits(code.max(0) as u64, &mut d[n..]);
    d[n] = b' ';
    n += 1;
    n += digits(body_len as u64, &mut d[n..]);
    d[n] = b' ';
    n += 1;
    let n2 = copy_str(&mut d[n..], ui::l("字节", "bytes"));
    n += n2;
    d[n] = b' ';
    n += 1;
    let hn = host.len().min(48);
    d[n..n + hn].copy_from_slice(&host.as_bytes()[..hn]);
    n += hn;
    p.detail_len = copy_str(&mut p.detail, core::str::from_utf8(&d[..n]).unwrap_or(""));
    p.status = if p.ok {
        ui::l("已完成", "Done")
    } else if code >= 300 && code < 400 {
        if hops >= MAX_REDIRECTS {
            ui::l("重定向次数过多", "Too many redirects")
        } else {
            ui::l("重定向缺少 Location", "Redirect without a Location")
        }
    } else {
        ui::l("服务器返回错误", "The server returned an error")
    };
}

/* ---- geometry ---------------------------------------------------------- */

fn bar_h() -> i16 {
    ui::px(44)
}

fn back_rect() -> (i16, i16, i16, i16) {
    (ui::px(12), ui::px(8), ui::px(28), ui::px(28))
}

fn fwd_rect() -> (i16, i16, i16, i16) {
    (back_rect().0 + back_rect().2 + ui::px(4), ui::px(8), ui::px(28), ui::px(28))
}

fn addr_rect() -> (i16, i16, i16, i16) {
    (fwd_rect().0 + fwd_rect().2 + ui::px(8), ui::px(8),
     ui::cw() - (fwd_rect().0 + fwd_rect().2 + ui::px(8)) - ui::px(96 + 12 + 12),
     ui::px(28))
}

fn go_rect() -> (i16, i16, i16, i16) {
    let (ax, ay, aw, ah) = addr_rect();
    (ax + aw + ui::px(8), ay, ui::px(88), ah)
}

fn body_x() -> i16 {
    ui::px(16)
}

fn body_w() -> i16 {
    ui::cw() - ui::px(32)
}

fn body_y() -> i16 {
    bar_h() + ui::px(6)
}

/* Bottom strip for the response line. Nothing used to reserve it: the last
 * body line ran underneath and the status text - the only place a failure
 * explains itself - was drawn at `ch - 14`, half of it below the client area. */
const STATUS_H: i16 = 24;

fn status_y() -> i16 {
    ui::ch() - ui::px(STATUS_H) + ui::px(6)
}

fn line_h() -> i16 {
    /* Glyphs are painted at 1x (12 px tall), so a scaled pitch below 16 packs
     * the lines into each other on a small screen. 18 leaves six pixels of
     * leading at 1x, which keeps a dense Chinese paragraph from reading as one
     * grey block now that the glyph edges are antialiased. The wrap width
     * (body_w) does not depend on this, so the break points do not move. */
    let h = ui::px(18);

    if h < 16 { 16 } else { h }
}

fn visible() -> usize {
    (((ui::ch() - body_y() - ui::px(STATUS_H)) / line_h()).max(1)) as usize
}

/* ---- painting ---------------------------------------------------------- */

/* One text op carries at most NWM_TEXT_MAX (96) bytes; keep a little headroom
 * for the terminating NUL. A body line is now as wide as the column, so it is
 * painted in several ops, each cut on a character boundary. */
const OP_BYTES: usize = 92;

/* Paint `s` starting at (x, y) and return the x where the next run goes. */
fn paint(w: &mut wm::Win, x: i16, y: i16, color: u32, s: &str) -> i16 {
    let mut x = x;
    let mut rest = s;

    while !rest.is_empty() {
        let mut n = rest.len().min(OP_BYTES);
        while n > 0 && !rest.is_char_boundary(n) {
            n -= 1;
        }
        if n == 0 {
            break;
        }
        let part = &rest[..n];
        w.text(x, y, color, part);
        x += ui::width(part).max(0);
        rest = &rest[n..];
    }
    x
}

/* The address field: fill, border, the tail of the URL that fits, the
 * selection and the caret. Split out of draw() so an edit can repaint just
 * this strip instead of the whole page (see patch_addr). */
fn draw_addr(w: &mut wm::Win, p: &Page) {
    let (ax, ay, aw, ah) = addr_rect();

    w.fill(ax, ay, aw, ah, ui::bg());
    w.frame(ax, ay, aw, ah, if p.focused { ui::accent() } else { ui::line() });
    let url = core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("");
    /* The address shows its tail: drop characters from the front until it
     * fits the box and stays inside one text op (the WM carries 96 bytes). */
    let mut shown = url;
    let mut skip = 0usize;
    while !shown.is_empty()
        && (ui::width(shown) > aw - ui::px(16) || shown.len() > OP_BYTES)
    {
        let step = utf8_next(shown.as_bytes(), 0);
        skip += step;
        shown = &shown[step..];
    }
    /* A click on the field selects the whole address, the way a desktop
     * browser does, so the next keystroke starts a new address instead of
     * appending to the one already there. */
    if p.sel && !shown.is_empty() {
        let ink = ui::width(shown).min(aw - ui::px(16)).max(0);
        w.fill(ax + ui::px(8), ay + ui::px(5), ink, ah - ui::px(10), ui::accent());
    }
    w.text(ax + ui::px(8), ay + ui::px(7),
           if p.sel { ui::bg() } else { ui::text() }, shown);
    if p.focused && !p.sel {
        /* The bar shows the tail of a long address, so the caret is measured
         * from the first visible character, not from the start of the string.
         * A caret scrolled out of view parks on the left edge instead of
         * drawing outside the field. */
        let c = p.caret.min(p.url_len).max(skip);
        let ink = ui::width(&url[skip..c]).max(0);
        w.fill(ax + ui::px(8) + ink, ay + ui::px(5), ui::px(2), ah - ui::px(10), ui::accent());
    }
}

/* Repaint only the address field. There is deliberately no clear(): the WM
 * appends these items to the list it already published and replays it in
 * submission order, so the fill below covers the field's old contents and
 * everything after it lands on top. The page underneath keeps its pixels,
 * which is what makes typing cheap. */
fn patch_addr(w: &mut wm::Win, p: &Page) {
    draw_addr(w, p);
    w.invalidate();
}

fn draw(w: &mut wm::Win, p: &Page) {
    w.clear();
    w.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    w.fill(0, 0, ui::cw(), bar_h(), ui::card_bg());
    w.fill(0, bar_h() - 1, ui::cw(), 1, ui::line());

    /* Back / forward: filled when the entry exists, outlined otherwise, so the
     * toolbar still reads as two buttons on the first page. */
    let (bx, by, bw, bh) = back_rect();
    let back_on = p.hpos > 0;
    w.fill(bx, by, bw, bh, if back_on { ui::card_bg() } else { ui::bg() });
    w.frame(bx, by, bw, bh, if back_on { ui::line() } else { ui::dim() });
    w.text(bx + ui::px(10), by + ui::px(6),
           if back_on { ui::text() } else { ui::dim() }, "<");
    let (fx, fy, fw, fh) = fwd_rect();
    let fwd_on = p.hpos + 1 < p.hcount;
    w.fill(fx, fy, fw, fh, if fwd_on { ui::card_bg() } else { ui::bg() });
    w.frame(fx, fy, fw, fh, if fwd_on { ui::line() } else { ui::dim() });
    w.text(fx + ui::px(10), fy + ui::px(6),
           if fwd_on { ui::text() } else { ui::dim() }, ">");

    draw_addr(w, p);
    let (gx, gy, gw, gh) = go_rect();
    ui::button(w, gx, gy, gw, gh, ui::l("前往", "Go"), ui::accent());

    if p.nlines == 0 {
        w.text(body_x(), body_y() + ui::px(8), ui::dim(),
               if p.status.is_empty() { ui::l("输入地址后按回车", "Type an address and press Enter") }
               else { p.status });
        if p.detail_len > 0 {
            w.text(body_x(), body_y() + ui::px(8) + line_h(), ui::dim(),
                   core::str::from_utf8(&p.detail[..p.detail_len]).unwrap_or(""));
        }
        w.invalidate();
        return;
    }

    let t = text();
    let table = lines();
    let per = visible();
    let mut y = body_y();

    for i in p.scroll..p.nlines.min(p.scroll + per) {
        let (s, len) = table[i];
        paint_line(w, t, body_x(), y, s, len);
        y += line_h();
    }
    /* Scroll position, right aligned in the status strip. */
    if p.nlines > per {
        let mut d = [0u8; 32];
        let mut n = 0;
        n += digits((p.scroll + 1) as u64, &mut d[n..]);
        d[n] = b'/';
        n += 1;
        n += digits(p.nlines as u64, &mut d[n..]);
        let s = core::str::from_utf8(&d[..n]).unwrap_or("");
        w.text(ui::cw() - ui::px(16) - ui::width(s).max(0),
               status_y(), ui::dim(), s);
    }
    /* One status row along the bottom: what happened, then the response
     * facts. It used to sit at the top right, on top of the Go button. */
    {
        let by = status_y();
        w.fill(0, ui::ch() - ui::px(STATUS_H), ui::cw(), 1, ui::line());
        let sw = ui::width(p.status).max(0);
        w.text(body_x(), by, if p.ok { ui::dim() } else { ui::warn() }, p.status);
        if p.detail_len > 0 {
            w.text(body_x() + sw + ui::px(14), by, ui::dim(),
                   core::str::from_utf8(&p.detail[..p.detail_len]).unwrap_or(""));
        }
    }
    w.invalidate();
}

/* Insert a character at the caret. The buffer keeps one spare byte for the
 * terminator, so a full-length address still ends in NUL after the shift. */
fn insert_char(buf: &mut [u8], len: &mut usize, caret: &mut usize, key: u32, cap: usize) {
    if key < 0x20 || key > 0x10FFFF {
        return;
    }
    let Some(ch) = core::char::from_u32(key) else { return };
    let mut enc = [0u8; 4];
    let s = ch.encode_utf8(&mut enc);
    let n = s.len();

    if *len + n > cap {
        return;
    }
    let at = (*caret).min(*len);
    let mut i = *len;
    while i > at {
        buf[i - 1 + n] = buf[i - 1];
        i -= 1;
    }
    buf[at..at + n].copy_from_slice(s.as_bytes());
    *len += n;
    *caret = at + n;
    buf[*len] = 0;
}

/* Drop `a..b` and close the gap. */
fn remove_range(buf: &mut [u8], len: &mut usize, a: usize, b: usize) {
    if a >= b || b > *len {
        return;
    }
    let mut i = b;
    while i < *len {
        buf[i - (b - a)] = buf[i];
        i += 1;
    }
    *len -= b - a;
    buf[*len] = 0;
}

/* The character boundary before `caret` and after it, so one Backspace or
 * Delete removes a whole UTF-8 character and never splits a multi-byte one. */
fn boundary_before(buf: &[u8], caret: usize) -> usize {
    let mut a = caret;
    if a == 0 || a > buf.len() {
        return 0;
    }
    a -= 1;
    while a > 0 && (buf[a] & 0xC0) == 0x80 {
        a -= 1;
    }
    a
}

fn boundary_after(buf: &[u8], len: usize, caret: usize) -> usize {
    let mut b = caret;
    if b >= len {
        return len;
    }
    b += 1;
    while b < len && (buf[b] & 0xC0) == 0x80 {
        b += 1;
    }
    b
}

/* Backspace: erase the character left of the caret. */
fn erase_before(buf: &mut [u8], len: &mut usize, caret: &mut usize) {
    if *caret == 0 {
        return;
    }
    let a = boundary_before(buf, *caret);
    remove_range(buf, len, a, *caret);
    *caret = a;
}

/* Delete: erase the character right of the caret. */
fn erase_at(buf: &mut [u8], len: &mut usize, caret: usize) {
    if caret >= *len {
        return;
    }
    let b = boundary_after(buf, *len, caret);
    remove_range(buf, len, caret, b);
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] browser up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let sys_port = ipc::lookup(sinfo::PORT_NAME).unwrap_or(0);
    let (wx, wy, cw, ch) = ui::window_size(sys_port, DESIGN_W, DESIGN_H);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H,
                                        ui::l("Novus 浏览器", "Novus Web")) else {
        sys::exit(2)
    };

    ui::set_layout(cw, ch, DESIGN_W, DESIGN_H);
    if sys_port != 0 {
        ui::init(sys_port);
    }
    let mut p = Page {
        url: [0; URL_MAX],
        url_len: 0,
        caret: 0,
        focused: true,
        sel: true,
        status: "",
        detail: [0; 64],
        detail_len: 0,
        nlines: 0,
        scroll: 0,
        ok: true,
        hcount: 0,
        hpos: 0,
    };
    /* Start on the built-in page: the first frame then proves the whole
     * strip/wrap/paint path before any network is involved. */
    p.url_len = copy_str(&mut p.url, "about:novus");
    p.caret = p.url_len;
    remember(&mut p);
    load(&mut win, &mut p);
    draw(&mut win, &p);

    /* Graded repaint. A keystroke in the address bar changes about five items
     * in the display list, but a full draw() re-sends the whole page - roughly
     * 280 messages - and has the compositor replay all of it. Under TCG that
     * was close to a second per character, which is why a typed character only
     * seemed to appear after the next unrelated event. So: 2 = the page really
     * changed, redraw everything; 1 = only the field changed, append a patch
     * over it (the WM keeps the rest of the list and damages just the patch);
     * 0 = nothing to paint. */
    loop {
        let mut repaint: u8 = 0;
        /* Park on the inbox for the first event of a batch. ipc_send() wakes
         * exactly this task, so the next key is handled in the next slice
         * instead of waiting for this task's turn in the rotation. Draining
         * whatever is already queued afterwards keeps a burst of keystrokes to
         * one frame.
         *
         * Polling with sleep_ticks(1) - what this loop used to do - was the
         * "characters show up a second after the key" symptom in the address
         * bar: a key that arrived right after the task went to sleep waited a
         * full rotation to be looked at again, and the loop kept waking every
         * tick to re-poll three syscalls with nothing to do. */
        let mut first_ev = true;
        loop {
            let ev = if first_ev {
                first_ev = false;
                match win.wait_event() {
                    Some(e) => e,
                    None => break,
                }
            } else {
                match win.next_event() {
                    Some(e) => e,
                    None => break,
                }
            };
            match ev {
                wm::Ev::Close => {
                    let _ = win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL => {
                    /* The wheel scrolls the page, three lines a notch, and
                     * never touches the field: a reader who rolls while the
                     * address bar has the keyboard keeps both. */
                    let notches = m.wheel as i32;

                    if notches != 0 && p.nlines > 0 {
                        let last = p.nlines.saturating_sub(visible()) as i32;
                        let mut next = p.scroll as i32 - notches * 3;

                        if next < 0 {
                            next = 0;
                        }
                        if next > last {
                            next = last;
                        }
                        trace_wheel(m.x, m.y, notches, p.scroll as i32, next);
                        p.scroll = next as usize;
                    }
                    repaint = 2;
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT => {
                    if ui::inside(back_rect(), m.x, m.y) {
                        if p.hpos > 0 {
                            let prev = p.hpos - 1; go_entry(&mut win, &mut p, prev);
                        }
                    } else if ui::inside(fwd_rect(), m.x, m.y) {
                        if p.hpos + 1 < p.hcount {
                            let next = p.hpos + 1; go_entry(&mut win, &mut p, next);
                        }
                    } else if ui::inside(addr_rect(), m.x, m.y) {
                        p.focused = true;
                        p.sel = p.url_len > 0;
                        p.caret = p.url_len;
                    } else if ui::inside(go_rect(), m.x, m.y) {
                        p.focused = false;
                        p.sel = false;
                        remember(&mut p);
                        load(&mut win, &mut p);
                    } else if m.y >= body_y() as i32 {
                        /* A click on the page follows the link under it. The
                         * href goes through the same resolver a redirect does,
                         * so a relative target lands on the site that served
                         * the page instead of being ignored - which is what
                         * made every ordinary <a href="page.html"> a dead
                         * link. */
                        let row = ((m.y - body_y() as i32) / line_h() as i32).max(0) as usize;
                        let idx = p.scroll + row;
                        let mut target = [0u8; URL_MAX];
                        let mut tlen = 0;
                        if idx < p.nlines {
                            let (s, len) = lines()[idx];
                            if let Some(li) = link_at(m.x, s, len) {
                                let u = link_url(li as usize);
                                let text = core::str::from_utf8(u).unwrap_or("");
                                if u.starts_with(b"about:") {
                                    tlen = copy_str(&mut target, text);
                                } else {
                                    /* Resolved against the page on screen:
                                     * "docs/x.html" belongs to the site that
                                     * served the page, and hrefs are mostly
                                     * written that way. */
                                    let base = core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("");
                                    tlen = resolve_url(base, text, &mut target).unwrap_or(0);
                                }
                            }
                        }
                        if tlen > 0 {
                            p.url[..tlen].copy_from_slice(&target[..tlen]);
                            p.url[tlen] = 0;
                            p.url_len = tlen;
                            p.focused = false;
                            p.sel = false;
                            remember(&mut p);
                            load(&mut win, &mut p);
                        } else {
                            p.focused = false;
                            p.sel = false;
                        }
                    } else {
                        p.focused = false;
                        p.sel = false;
                    }
                    repaint = 2;
                }
                wm::Ev::Key(key, mods) => {
                    let _ = mods;
                    /* Which parts of the window this key can touch. Anything
                     * that loads, scrolls or walks history repaints the page;
                     * an edit of the field only needs its strip. */
                    let mut key_repaint: u8 = 1;

                    match key {
                        KEY_ENTER => {
                            /* Enter commits the address: the field gives up
                             * focus, so the page keeps the keyboard and the
                             * arrows walk history (or scroll, for up/down)
                             * instead of moving a caret nobody is watching. */
                            p.focused = false;
                            p.sel = false;
                            remember(&mut p);
                            load(&mut win, &mut p);
                            key_repaint = 2;
                        }
                        KEY_ESC => {
                            /* Esc cancels the edit rather than keeping the
                             * fragment the user typed: the bar must keep
                             * naming the page it is showing. */
                            if p.focused {
                                p.sel = false;
                                restore_addr(&mut p);
                            }
                            p.focused = false;
                            p.sel = false;
                        }
                        KEY_BACK => {
                            if p.focused {
                                if p.sel {
                                    p.url_len = 0;
                                    p.caret = 0;
                                    p.sel = false;
                                } else {
                                    erase_before(&mut p.url, &mut p.url_len, &mut p.caret);
                                }
                            } else if p.scroll > 0 {
                                p.scroll -= 1;
                                key_repaint = 2;
                            }
                        }
                        KEY_UP => {
                            key_repaint = 2;
                            if p.scroll > 0 {
                                p.scroll -= 1;
                            }
                        }
                        KEY_DOWN => {
                            key_repaint = 2;
                            if p.scroll + visible() < p.nlines {
                                p.scroll += 1;
                            }
                        }
                        KEY_HOME => {
                            /* Home / End belong to the page only once the
                             * address bar has given up the keyboard; while it
                             * is being edited they move the caret instead. */
                            if p.focused {
                                p.caret = 0;
                                p.sel = false;
                            } else {
                                p.scroll = 0;
                                key_repaint = 2;
                            }
                        }
                        KEY_END => {
                            if p.focused {
                                p.caret = p.url_len;
                                p.sel = false;
                            } else {
                                p.scroll = p.nlines.saturating_sub(visible());
                                key_repaint = 2;
                            }
                        }
                        KEY_PGUP => {
                            /* A page is one screen minus a line of overlap, so
                             * the reader can keep their place across the jump. */
                            let step = visible().saturating_sub(1).max(1);
                            p.scroll = p.scroll.saturating_sub(step);
                            key_repaint = 2;
                        }
                        KEY_PGDN => {
                            let step = visible().saturating_sub(1).max(1);
                            let last = p.nlines.saturating_sub(visible());
                            p.scroll = (p.scroll + step).min(last);
                            key_repaint = 2;
                        }
                        KEY_F5 => {
                            /* Reload the current page in place: no new history
                             * entry, no change to the address field. */
                            load(&mut win, &mut p);
                            key_repaint = 2;
                        }
                        KEY_LEFT => {
                            /* Inside the address field the arrow walks the
                             * caret; outside it walks the history, the way a
                             * viewer expects. */
                            key_repaint = if p.focused { 1 } else { 2 };
                            if p.focused {
                                if p.sel {
                                    p.caret = 0;
                                    p.sel = false;
                                } else {
                                    p.caret = boundary_before(&p.url, p.caret);
                                }
                            } else if p.hpos > 0 {
                                let prev = p.hpos - 1; go_entry(&mut win, &mut p, prev);
                            }
                        }
                        KEY_RIGHT => {
                            key_repaint = if p.focused { 1 } else { 2 };
                            if p.focused {
                                if p.sel {
                                    p.caret = p.url_len;
                                    p.sel = false;
                                } else {
                                    p.caret = boundary_after(&p.url, p.url_len, p.caret);
                                }
                            } else if p.hpos + 1 < p.hcount {
                                let next = p.hpos + 1; go_entry(&mut win, &mut p, next);
                            }
                        }
                        KEY_DELETE => {
                            /* Delete only means something while editing: with
                             * the page focused there is nothing to cut. */
                            if p.focused {
                                if p.sel {
                                    p.url_len = 0;
                                    p.caret = 0;
                                    p.sel = false;
                                } else {
                                    erase_at(&mut p.url, &mut p.url_len, p.caret);
                                }
                            }
                        }
                        _ => {
                            if p.focused {
                                if p.sel {
                                    p.url_len = 0;
                                    p.caret = 0;
                                    p.sel = false;
                                }
                                insert_char(&mut p.url, &mut p.url_len, &mut p.caret,
                                            key, URL_MAX - 1);
                            } else {
                                key_repaint = 0;
                            }
                        }
                    }
                    if key_repaint > repaint {
                        repaint = key_repaint;
                    }
                }
                _ => {}
            }
        }
        /* A patch keeps growing the committed list, and the WM drops items past
         * its budget: rebuild from a full frame while there is still room, so
         * a long typing session can never start losing the field. */
        let (used_s, used_t) = win.list_used();
        let room = used_s + 10 <= wm::MAX_SHAPES && used_t + 6 <= wm::MAX_TEXTS;

        if repaint == 2 || (repaint == 1 && !room) {
            draw(&mut win, &p);
        } else if repaint == 1 {
            patch_addr(&mut win, &p);
        }
        if sys_port != 0 && ui::poll(sys_port) {
            draw(&mut win, &p);
        }
        /* No sleep here: the loop parks on the inbox at the top, so an idle
         * browser costs nothing and the next key wakes it directly. The wait
         * above still returns empty every few seconds, which is what keeps the
         * ui::poll() above alive without a per-tick poll. */
    }
}
