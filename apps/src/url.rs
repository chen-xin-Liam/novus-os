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
            let ends = d == b.len() || b[d] == b'/' || b[d] == b'?' || b[d] == b'#';
            if digits > 0 && digits <= 5 && ends {
                return None; /* "host:8080": an address, not a scheme */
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

/// Split "http://host[:port]/path" into (host, path, port, tls).
pub fn split_url(url: &str) -> Option<(&str, &str, u16, bool)> {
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
 * the lookup. All of ASCII whitespace is trimmed now, on both sides. */
pub fn trim_url_space(buf: &mut [u8; URL_MAX], n: usize) -> usize {
    let mut n = if n > URL_MAX { URL_MAX } else { n };
    let mut start = 0usize;

    while start < n && is_url_space(buf[start]) {
        start += 1;
    }
    while n > start && is_url_space(buf[n - 1]) {
        n -= 1;
    }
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
    /* Any other scheme is something this browser cannot fetch. Before this
     * check such an href fell through to the relative branch: clicking
     * <a href="mailto:a@b"> asked DNS for the page's host and requested
     * "/dir/mailto:a@b" - a request no server answers - and the address bar
     * was rewritten to that imaginary address. `javascript:` links did the
     * same. Refusing here lets the caller say "unsupported scheme" instead of
     * pretending the user typed a bad address. */
    if scheme_of(loc).is_some() {
        return None;
    }
    let sep = cur.find("://")?;
    let scheme = &cur[..sep];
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
