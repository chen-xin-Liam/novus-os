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

use novus_apps::charset;
use novus_apps::cookie::Jar;
use novus_apps::html_entity;
use novus_apps::html_redirect;
use novus_apps::html_tag;
use novus_apps::http_chunk::dechunk;
use novus_apps::inflate;
use novus_apps::url::{
    ascii_url, ensure_scheme, find_href, frag_matches, fragment, looks_like_address, norm_url,
    resolve_url, same_document, scheme_of, search_url, split_url, strip_prefix_ci, strip_scheme,
    trim_url_space, URL_MAX, SCHEME_NOROOM, SCHEME_UNKNOWN,
};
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

/* Mirrors user_https_req_t in security/novu/novu_format.h: packed, 532 bytes,
 * the host, path and cookie NUL-terminated inside their arrays. `reserved`
 * carries NOVU_HTTP_FLAG_PLAIN for an http:// target. */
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
    /* `Cookie:` header value from the jar, "" when the host has no live
     * session. Dynamic pages (PHP's session_start(), any login) hand back a
     * session id in Set-Cookie and expect it on every later request; a client
     * that drops it is a new visitor on every page. */
    cookie: [u8; 192],
}

/* NOVU_HTTP_FLAG_PLAIN: bare TCP, no TLS, no trust anchor. */
const HTTP_FLAG_PLAIN: u8 = 0x01;

/* The app has one page open; keeping the buffers static keeps a 16 KB
 * response off the small user stack. */
static mut RAW: [u8; BODY_CAP] = [0; BODY_CAP];
/* Session cookies for the sites visited in this run of the app: the whole
 * jar is ~1 KB of BSS and survives navigations, which is the entire point -
 * a PHP session id handed out on the first page has to come back on the
 * second one. */
static mut JAR: Jar = Jar::new();
static mut TEXT: [u8; TEXT_CAP] = [0; TEXT_CAP];
/* Decompressed body. The wire body is at most BODY_CAP bytes, but a page can
 * inflate to far more than that; the plain text that survives strip_html is
 * what TEXT holds, so this buffer only has to hold one body, not two. */
static mut PLAIN: [u8; BODY_CAP] = [0; BODY_CAP];
/* GB2312/GBK body, transcoded to UTF-8. Chinese PHP pages (Discuz, phpBB, any
 * `header('Content-Type: text/html; charset=gb2312')`) arrive as two-byte GB
 * pairs, which are not UTF-8 at all: measured width was 0 and every glyph run
 * failed `from_utf8`, so the whole body vanished and the Chinese <title> fell
 * back to the host name. A GB pair is 2 bytes and its UTF-8 form is 3, so the
 * buffer has to be wider than the body. */
static mut DECODED: [u8; BODY_CAP * 2] = [0; BODY_CAP * 2];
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

/* In-page anchors (`id=` on any element, `<a name=…>`), each with the body
 * byte offset it sits at. This is what a fragment link scrolls to; before the
 * table existed the browser resolved "#toc" to the same document without the
 * fragment, so every table of contents re-downloaded the whole page and left
 * the reader at the top. Names are compared byte for byte against the
 * percent-decoded fragment (url::frag_matches); the first declaration of a
 * name wins, as HTML says. */
const ANCHOR_MAX: usize = 24;
const ANCHOR_NAME: usize = 40;
static mut ANCHOR_NAME_BUF: [[u8; ANCHOR_NAME]; ANCHOR_MAX] =
    [[0; ANCHOR_NAME]; ANCHOR_MAX];
static mut ANCHOR_OFF: [u16; ANCHOR_MAX] = [0; ANCHOR_MAX];
static mut ANCHOR_NLEN: [u8; ANCHOR_MAX] = [0; ANCHOR_MAX];
static mut NANCHOR: u8 = 0;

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

fn plain() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(PLAIN) as *mut u8, BODY_CAP) }
}

fn decoded() -> &'static mut [u8] {
    unsafe {
        core::slice::from_raw_parts_mut(
            core::ptr::addr_of_mut!(DECODED) as *mut u8,
            BODY_CAP * 2,
        )
    }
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
    /* 这一页的 `<base href>`（已按文档地址解析成绝对地址），0 表示没声明。
     * 相对链接要按它解析，而不是一律按 `url`。 */
    base: [u8; URL_MAX],
    base_len: usize,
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
        cookie: [0; 192],
    };

    /* Cookies for this host, if a previous page set any. 191 bytes kept free
     * of the NUL so the kernel-side copy always finds a terminator. */
    {
        let jar = unsafe { &*core::ptr::addr_of!(JAR) };
        let n = jar.header(host.as_bytes(), &mut req.cookie[..191]);
        req.cookie[n] = 0;
        if n > 0 {
            sys::write(b"[APP] http cookie\n");
        }
    }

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
/* ---- 地址栏输入的 scheme 补全 -------------------------------------------
 *
 * 补全规则本身搬到了 apps/src/url.rs 的 ensure_scheme(): 它只处理字节, 不碰
 * 窗口、网络和分配器, 所以 scripts/browser-url-selftest.rs 能直接编译那份代码,
 * 把地址栏里真会出现的输入一条条喂进去。留在这里的时候, 唯一能验证的办法是
 * 启动桌面再用鼠标敲地址, 于是 "//host/path" 这种也就一直没人试过。
 */

/* A redirect chain is normal on the web (a bare name to a canonical path, an
 * http URL to its https twin), but it must end: a server that points the page
 * at itself would otherwise keep the browser inside one call forever. */
const MAX_REDIRECTS: usize = 4;

/* `Refresh: 0; url=…` / `<meta http-equiv=refresh>` is the other way a page
 * moves you, and the one PHP's `header('Refresh: …')` uses: the response is a
 * plain 200 whose body says "正在跳转…" and carries no link at all, so a browser
 * that ignores it parks the user on a dead stub. The chain is followed by
 * re-entering the loader; the budget is per user navigation, so a page that
 * refreshes to itself reports instead of spinning. */
const MAX_REFRESH: u8 = 3;
static mut AUTO_DEPTH: u8 = 0;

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

/* Chunked framing lives in novus_apps::http_chunk so the host regression test
 * can drive the exact same code: every chunk used to lose its first data byte
 * (and every chunk with an extension decoded from inside the extension), which
 * turned any Transfer-Encoding: chunked page into garbage. */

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

/* ---- in-page anchors ---------------------------------------------------- */

fn anchor_reset() {
    unsafe { *core::ptr::addr_of_mut!(NANCHOR) = 0 };
}

fn anchor_count() -> usize {
    (unsafe { *core::ptr::addr_of!(NANCHOR) }) as usize
}

fn anchor_name_at(i: usize) -> &'static [u8] {
    let n = unsafe { *core::ptr::addr_of!(ANCHOR_NLEN).cast::<u8>().add(i) } as usize;

    unsafe {
        core::slice::from_raw_parts(
            core::ptr::addr_of!(ANCHOR_NAME_BUF).cast::<u8>().add(i * ANCHOR_NAME),
            n,
        )
    }
}

fn anchor_add(name: &[u8], off: usize) {
    let n = anchor_count();

    if name.is_empty() || name.len() > ANCHOR_NAME || n >= ANCHOR_MAX || off > u16::MAX as usize {
        return;
    }
    /* First declaration wins: a page that repeats an id is broken, and the
     * browser everyone compares against jumps to the first one. */
    for i in 0..n {
        if anchor_name_at(i) == name {
            return;
        }
    }
    unsafe {
        let dst = core::ptr::addr_of_mut!(ANCHOR_NAME_BUF).cast::<u8>().add(n * ANCHOR_NAME);
        core::ptr::copy_nonoverlapping(name.as_ptr(), dst, name.len());
        *core::ptr::addr_of_mut!(ANCHOR_OFF).cast::<u16>().add(n) = off as u16;
        *core::ptr::addr_of_mut!(ANCHOR_NLEN).cast::<u8>().add(n) = name.len() as u8;
        *core::ptr::addr_of_mut!(NANCHOR) = (n + 1) as u8;
    }
}

/* The line a body byte offset falls on: the first line whose range reaches
 * past it. Offsets outside the table clamp to the last line. */
fn line_of(nlines: usize, off: usize) -> usize {
    let table = lines();

    for i in 0..nlines {
        let (s, len) = table[i];
        if (s as usize) + (len as usize) > off {
            return i;
        }
    }
    nlines.saturating_sub(1)
}

fn anchor_line(name: &[u8], nlines: usize) -> Option<usize> {
    for i in 0..anchor_count() {
        if anchor_name_at(i) == name {
            let off = unsafe { *core::ptr::addr_of!(ANCHOR_OFF).cast::<u16>().add(i) } as usize;
            return Some(line_of(nlines, off));
        }
    }
    None
}

/* Scroll to the fragment in `url` against the page already parsed (the anchor
 * table belongs to it). Returns false when the address has no fragment or no
 * such anchor; an empty fragment, as in a bare "#", means the top of the page,
 * which is what every browser does with it. */
fn scroll_to_frag(p: &mut Page, url: &[u8]) -> bool {
    let s = core::str::from_utf8(url).unwrap_or("");
    let Some(frag) = fragment(s) else { return false };
    let last = p.nlines.saturating_sub(visible());

    if frag.is_empty() {
        p.scroll = 0;
        return true;
    }
    for i in 0..anchor_count() {
        let name = core::str::from_utf8(anchor_name_at(i)).unwrap_or("");
        if frag_matches(name, frag) {
            let off = unsafe { *core::ptr::addr_of!(ANCHOR_OFF).cast::<u16>().add(i) } as usize;
            p.scroll = line_of(p.nlines, off).min(last);
            return true;
        }
    }
    false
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
    /* Entities are short; a miss copies the '&' and lets the text through.
     * The names themselves live in apps/src/html_entity.rs so the host test
     * drives the same table the browser uses. */
    let rest = &src[*i..];
    let semi = rest.iter().take(12).position(|c| *c == b';');

    if let Some(s) = semi {
        if let Some(c) = html_entity::decode(&rest[1..s]) {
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

/* Absorb every Set-Cookie the response carried. Called before a redirect
 * hop is followed, so a login flow that answers 302 with a fresh session id
 * arrives at the next page already holding it - PHP's header("Location: …")
 * after session_start() is exactly this shape. */
fn cookie_absorb(host: &str, raw: &[u8]) {
    let end = find(raw, b"\r\n\r\n").unwrap_or(raw.len());
    let head = &raw[..end];
    let jar = unsafe { &mut *core::ptr::addr_of_mut!(JAR) };

    for line in head.split(|c| *c == b'\n') {
        let line = trim_cr(line);
        if starts_ci(line, b"set-cookie:") {
            jar.store(host.as_bytes(), trim_blanks(&line[11..]));
        }
    }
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
    anchor_reset();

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
                /* Everything between the element name and '>', which is what
                 * the attribute readers want (html_tag::attr, find_href). */
                let attrs = &src[name_end..i + len];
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
                        if nl < LINK_MAX && find_href(attrs, &mut buf).is_some() {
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

                if !is_close
                    && (tag_is(name, b"script")
                        || tag_is(name, b"style")
                        || tag_is(name, b"title"))
                {
                    /* Skip to the matching close tag; a page without one ends
                     * the document rather than dumping code as text.
                     *
                     * `title` belongs here for the same reason `script` does:
                     * its text is not body content. Leaving it in made every
                     * page with a <title> start with the title as a duplicate
                     * first line ("PHP 会话演示" twice, "echo" above "第二页"),
                     * which reads as a rendering fault rather than the page
                     * saying the same thing twice. */
                    let mut j = i + len + 1;
                    let mut found = false;
                    while j + 8 <= src.len() {
                        if src[j] == b'<'
                            && (starts_ci(&src[j..], b"</script")
                                || starts_ci(&src[j..], b"</style")
                                || starts_ci(&src[j..], b"</title"))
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
                /* 页内锚点：任意元素的 id、<a name> 都记下名字和它所在的正文
                 * 偏移。记在块级换行之后，锚点才落在标题自己那一行的行首，
                 * 而不是上一段的末尾。 */
                if !is_close {
                    let mut anb = [0u8; ANCHOR_NAME];
                    let an = html_tag::anchor_name(name, attrs, &mut anb);
                    if an > 0 {
                        anchor_add(&anb[..an], n);
                    }
                }
                /* 不画出来的元素也要留个记号（html_tag::placeholder）：以前
                 * <img> 和 <input> 整段消失，图片站是一页空白，登录页只剩
                 * "用户名 密码 登录"，看不出哪里能输入。占位是正文的一部分，
                 * 所以放在锚点的 span 里——<a href="/big.png"><img …></a>
                 * 这种只有图的链接因此也点得动了。 */
                if !is_close {
                    let mut ph = [0u8; 64];
                    let pn = html_tag::placeholder(name, attrs, &mut ph);
                    push_lit(out, &mut n, &ph[..pn]);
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
 * Tags inside the title are dropped, runs of whitespace collapse to one space
 * and character references are decoded (html_tag::title): `<title>A&amp;B</title>`
 * used to reach the title bar as the literal "A&amp;B", which is the same page
 * telling two different stories about the same bytes - the body decoded the
 * reference and the title did not. Missing title, or one that is only
 * whitespace, yields 0 and the caller keeps its own fallback. */
fn page_title(html: &[u8], out: &mut [u8]) -> usize {
    html_tag::title(html, out)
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

/* The bar and the current history entry name the address that is actually being
 * requested. Used once, right before a search URL replaces what was typed: on a
 * page that never loads the bar still shows the search that was asked for,
 * which is also what F5 re-runs. (The load path rewrites the same two fields for
 * redirects; see the block before `final_url`.) */
fn bar_set(p: &mut Page, url: &[u8]) {
    let n = url.len();

    p.url_len = n;
    p.url[..n].copy_from_slice(url);
    p.url[n] = 0;
    if p.hcount > 0 {
        let dst = hist_url(p.hpos);
        dst[..n].copy_from_slice(url);
        dst[n] = 0;
        hist_set_len(p.hpos, n as u16);
    }
}

/* A followed `Refresh:`/meta redirect lands the user on a new address the same
 * way a 3xx does: the bar and the current history entry take the target (Back
 * goes to the page before the chain, not to the stub), and the caret moves to
 * the end so a later edit cannot insert inside the old URL. */
fn set_nav_url(p: &mut Page, url: &[u8]) {
    bar_set(p, url);
    p.caret = p.url_len;
}

/* One user navigation: the refresh budget starts over here. Every internal
 * re-entry (a followed refresh) goes through load_inner, so it spends from the
 * same budget instead of resetting it and looping forever. */
fn load(w: &mut wm::Win, p: &mut Page) {
    unsafe { AUTO_DEPTH = 0; }
    load_inner(w, p);
}

fn load_inner(w: &mut wm::Win, p: &mut Page) {
    /* The address is copied out of the page record first: the load then
     * mutates that record (status, detail, scroll) while the parsed host and
     * path borrow this stack copy. */
    let mut ubuf = [0u8; URL_MAX];
    let mut sbuf = [0u8; URL_MAX];
    let mut un = p.url_len.min(URL_MAX);

    ubuf[..un].copy_from_slice(&p.url[..un]);
    /* Cleared before anything can fail: a page that dies on the way keeps no
     * link base from the page before it. */
    p.base_len = 0;
    /* ASCII whitespace around a typed address is not part of it: every browser
     * trims it, because the most common way to get one is a copy-paste that
     * brought a trailing space or newline along. The rule itself lives in
     * url::trim_url_space() so the host test can drive it with the bytes a
     * paste actually carries. The bar and the history entry are rewritten to
     * the trimmed form so a reload stays consistent. */
    un = trim_url_space(&mut ubuf, un);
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
    /* Address bar, then search box: a word or a phrase that is not an address
     * goes to the default engine (url::SEARCH_BASE, Bing). This is decided
     * before ensure_scheme() because that one answers "http://bing", which then
     * dies in DNS - the browser used to accept text in its bar and report
     * "cannot parse that address", blaming the user for the only thing the bar
     * could not do. A scheme the user did type (ftp:, mailto:, about:) is left
     * to the branches below, which say precisely what is unsupported. */
    if un > 0 {
        let typed = core::str::from_utf8(&ubuf[..un]).unwrap_or("");
        let address = strip_prefix_ci(typed, b"about:").is_some()
            || scheme_of(typed).is_some()
            || looks_like_address(&ubuf[..un]);

        if !address {
            let Some(n) = search_url(&ubuf[..un], &mut sbuf) else {
                p.ok = false;
                p.status = ui::l("搜索词过长", "Search phrase too long");
                set_detail(p, "");
                p.nlines = 0;
                return;
            };
            ubuf[..n].copy_from_slice(&sbuf[..n]);
            un = n;
            bar_set(p, &ubuf[..un]);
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
    /* A host name typed the way it is written ("中文.example") cannot go on the
     * wire as UTF-8: DNS and the Host header carry ASCII, so it becomes its
     * punycode form here, after the address is final and before any request is
     * built. The bar keeps what the user typed; only the request changes. */
    match ascii_url(&mut ubuf, un) {
        Some(k) => un = k,
        None => {
            p.ok = false;
            p.status = ui::l(
                "域名无法转换为 ASCII",
                "Host name is not encodable as ASCII",
            );
            set_detail(p, "");
            p.nlines = 0;
            return;
        }
    }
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
        p.scroll = 0;
        scroll_to_frag(p, &ubuf[..un]);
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
            /* While loading, and on every failure path below, the title bar
             * names the host being fetched. Without this a failed load left the
             * previous page's title over an empty body, which reads as "that
             * page is still here". A rendered page replaces it with <title>. */
            w.set_title(host);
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
        cookie_absorb(host, &buf[..got]);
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
            let mut bad_host = false;

            if let Some(loc) = head_value(&buf[..got], b"location:") {
                if let Ok(l) = core::str::from_utf8(loc) {
                    next = resolve_url(url, l, &mut nbuf);
                    /* A Location can name a host in its own script as well, so
                     * the same mapping runs here: otherwise one redirect takes
                     * the request back to a UTF-8 host name. */
                    if let Some(n) = next {
                        match ascii_url(&mut nbuf, n) {
                            Some(k) => next = Some(k),
                            None => {
                                next = None;
                                bad_host = true;
                            }
                        }
                    }
                    if bad_host {
                        p.ok = false;
                        p.status = ui::l(
                            "重定向到的域名无法转换为 ASCII",
                            "Redirect host is not encodable as ASCII",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    }
                    /* A redirect to a scheme this browser cannot fetch is a
                     * definite stop, not a page to render: the stub body of a
                     * 302 says nothing, and rendering it put the user on a
                     * blank page under "Done". */
                    if next.is_none() && scheme_of(l).is_some() {
                        p.ok = false;
                        p.status = ui::l(
                            "重定向到不受支持的协议",
                            "Redirected to an unsupported scheme",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    }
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
    let mut body_len = if chunked {
        dechunk(buf, body_at, got - body_at)
    } else {
        got - body_at
    };
    /* A server answering our Accept-Encoding (or one that compresses without
     * waiting to be asked) sends deflate/gzip. Painting those bytes as text is
     * a wall of mojibake with no title and no links; decoding here is also what
     * lets the 16 KB response buffer carry a whole page rather than one
     * screen. A body that claims to be compressed and then fails to decode is
     * an error to report, not binary to render. */
    let mut body: &[u8] = &buf[body_at..body_at + body_len];
    if let Some(enc) = head_value(&buf[..got], b"content-encoding:") {
        if inflate::is_encoded(enc) {
            let scr = plain();
            /* Truncating at the 16 KB page buffer is the normal case for a
             * compressed page, not an error: what is left is exactly what the
             * window can show. */
            match inflate::decode_body_fill(enc, body, scr) {
                Some((n, cut)) => {
                    body = &scr[..n];
                    body_len = n;
                    if cut {
                        sys::write(b"[APP] http body truncated at cap\n");
                    }
                }
                None => {
                    p.ok = false;
                    p.status = ui::l("正文解压失败", "Could not decompress the page body");
                    set_detail(p, "");
                    p.nlines = 0;
                    return;
                }
            }
        }
    }
    /* A Chinese page that says it is GB2312/GBK is not UTF-8 and never was:
     * the body is decoded before anything reads it (the refresh target, the
     * <title>, the link table and the text all come from these bytes). A body
     * that is valid UTF-8 despite the declaration is left alone - servers do
     * put `charset=gb2312` on pages they encode as UTF-8, and mis-decoding
     * those would break pages that render correctly today. */
    if charset::declared(&buf[..got], body) && core::str::from_utf8(body).is_err() {
        let scr = decoded();
        let n = charset::to_utf8(body, scr);
        body = &scr[..n];
        body_len = n;
    }
    /* PHP answers a redirect with 200 and puts the target in a `Refresh:`
     * header or a `<meta http-equiv=refresh>` in the body; every "正在跳转…"
     * stub from Discuz/phpBB is this shape, and it carries no link to click.
     * Rendering the stub left the user parked on it forever. A delay of 0
     * means "now"; a page that asks to wait is left on screen, because there
     * is no timer here and jumping over a page the site meant to show for a
     * few seconds is worse than staying on it. */
    if code >= 200 && code < 300 {
        let want = head_value(&buf[..got], b"refresh:")
            .and_then(html_redirect::parse_refresh)
            .filter(|v| v.0 == 0 && !v.1.is_empty())
            .map(|v| v.1)
            .or_else(|| html_redirect::meta_target(body));
        if let Some(target) = want {
            if let Ok(link) = core::str::from_utf8(target) {
                let mut rbuf = [0u8; URL_MAX];
                if let Some(off) = resolve_url(final_url, link, &mut rbuf) {
                    let depth = unsafe { AUTO_DEPTH };
                    if depth >= MAX_REFRESH {
                        p.ok = false;
                        p.status = ui::l(
                            "自动跳转次数过多",
                            "Too many automatic redirects",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    }
                    let Some(n) = ascii_url(&mut rbuf, off) else {
                        p.ok = false;
                        p.status = ui::l(
                            "跳转地址的域名无法转换为 ASCII",
                            "Refresh target host is not encodable as ASCII",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    };
                    unsafe { AUTO_DEPTH = depth + 1; }
                    set_nav_url(p, &rbuf[..n]);
                    p.status = ui::l("正在跳转…", "Following the page's redirect…");
                    draw(w, p);
                    load_inner(w, p);
                    return;
                }
            }
        }
    }
    /* `<base href>`：页面用一行声明把所有相对链接的根挪到别处。不信这一行
     * 的话，同一份模板发在两个深度上（首页在 `/b/`、文档在 `/deep/sub/`）时，
     * `href="a.html"` 一律按页面自己那一级解析，链接整批指到不存在的文件。
     * base 本身也可能是相对的，仍按文档地址解析；解析不出来或域名不能转成
     * ASCII 就当没有声明——退回页面地址是旧行为，不会更糟。 */
    p.base_len = 0;
    {
        let mut bh = [0u8; URL_MAX];
        let bn = html_tag::base_href(body, &mut bh);

        if bn > 0 {
            if let Ok(link) = core::str::from_utf8(&bh[..bn]) {
                let mut rbuf = [0u8; URL_MAX];
                if let Some(off) = resolve_url(final_url, link, &mut rbuf) {
                    if let Some(off) = ascii_url(&mut rbuf, off) {
                        p.base[..off].copy_from_slice(&rbuf[..off]);
                        p.base_len = off;
                    }
                }
            }
        }
    }
    /* The title bar names the page; a page without a usable title is named by
     * its host, which is what the address already shows. */
    let mut tb = [0u8; 32];
    let tn = page_title(body, &mut tb);
    let title = if tn > 0 {
        core::str::from_utf8(&tb[..tn]).unwrap_or(host)
    } else {
        host
    };
    w.set_title(title);
    let mut t = text();

    let tl = strip_html(body, &mut t);
    p.nlines = wrap(w, &t[..tl], body_w());
    p.ok = code >= 200 && code < 300;
    /* A typed or linked "page.html#part2" opens on the anchor, not on the
     * first line: the anchor table was just filled by strip_html(). */
    if !scroll_to_frag(p, &ubuf[..un]) {
        p.scroll = 0;
    }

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
        base: [0; URL_MAX],
        base_len: 0,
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
                                     * written that way. A page that declares
                                     * `<base href>` moves that root, and every
                                     * relative href on it means the declared
                                     * base instead. */
                                    let base = if p.base_len > 0 {
                                        core::str::from_utf8(&p.base[..p.base_len]).unwrap_or("")
                                    } else {
                                        core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("")
                                    };
                                    tlen = resolve_url(base, text, &mut target).unwrap_or(0);
                                    /* A link this browser cannot fetch
                                     * (mailto:, javascript:, ftp: ...) is not
                                     * a dead link: say why nothing happened
                                     * instead of leaving the row looking
                                     * broken. */
                                    if tlen == 0 && scheme_of(text).is_some() {
                                        p.status = ui::l(
                                            "此链接的协议不受支持（只支持 http / https / about）",
                                            "Link scheme not supported (http / https / about only)",
                                        );
                                    }
                                }
                            }
                        }
                        if tlen > 0 {
                            let target_s = core::str::from_utf8(&target[..tlen]).unwrap_or("");
                            let cur_s = core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("");
                            /* 页内目录（<a href="#part2">）的目标就是眼前这份
                             * 文档：重新请求一遍等于把整页从网上下第二遍，
                             * 而且停在顶部——目录点下去像没反应。这里只改
                             * 地址并把滚动位置移到锚点。 */
                            let hash_here = target_s.contains('#')
                                && same_document(target_s, cur_s)
                                && p.nlines > 0;

                            p.url[..tlen].copy_from_slice(&target[..tlen]);
                            p.url[tlen] = 0;
                            p.url_len = tlen;
                            p.focused = false;
                            p.sel = false;
                            remember(&mut p);
                            if hash_here {
                                scroll_to_frag(&mut p, &target[..tlen]);
                            } else {
                                load(&mut win, &mut p);
                            }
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

