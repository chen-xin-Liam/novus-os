//! 宿主机用例：浏览器 URL 拆分与相对解析。
//!
//! 直接编译 `apps/src/url.rs`（浏览器用的同一份代码），把地址形状一条条喂进去。
//! 重点是**基地地址本身带查询串或片段**的那一类：页面在 `http://host?q=1`
//! 时点一个相对链接，旧实现在 `resolve_raw()` 里只按 `'/'` 找 authority 的结束，
//! 于是 base 变成整条 `http://host?q=1`，拼出来的地址是
//! `http://host?q=1/page.html`；`split_url()` 再把它读成 host=`host`、
//! 请求目标 `?q=1/page.html`，服务器只能回 400。`#` 同理
//! （`http://host#top` + `x.html` → `http://host#top/x.html`）。
//!
//! 编译方式见 scripts/browser-url-selftest.sh。

#[path = "../apps/src/url.rs"]
mod url;

use url::{
    ensure_scheme, resolve_url, split_url, strip_frag, URL_MAX, SCHEME_ADDED, SCHEME_AS_IS,
    SCHEME_NOROOM, SCHEME_UNKNOWN,
};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 解析一条 href / Location，比对拼出来的完整地址。
    fn res(&mut self, name: &str, base: &str, loc: &str, want: Option<&str>) {
        let mut buf = [0u8; URL_MAX];
        let got = resolve_url(base, loc, &mut buf).map(|n| {
            String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".to_string())
        });
        self.checks += 1;
        let want = want.map(|s| s.to_string());
        if got != want {
            self.fails += 1;
            println!(
                "FAIL {}: resolve({:?}, {:?}) = {:?}, want {:?}",
                name, base, loc, got, want
            );
        }
    }

    /// 地址栏首尾空白裁剪：喂进去的就是粘贴进来的原始字节。
    fn trim(&mut self, name: &str, raw: &str, want: &str) {
        let mut buf = [0u8; URL_MAX];
        let b = raw.as_bytes();
        buf[..b.len()].copy_from_slice(b);
        let n = url::trim_url_space(&mut buf, b.len());
        let got = String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".into());
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {}: trim({:?}) = {:?}, want {:?}", name, raw, got, want);
        }
    }

    /// `href` 属性值 → 地址：喂进去的是标签里那两个引号之间的原始字节，
    /// 比对解码 + 去空白之后的名字。`None` 表示这个链接应当被丢掉。
    fn href(&mut self, name: &str, raw: &str, want: Option<&str>) {
        let mut buf = [0u8; URL_MAX];
        let got = url::href_attr(raw.as_bytes(), &mut buf).map(|n| {
            String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".into())
        });
        self.checks += 1;
        let want = want.map(|s| s.to_string());
        if got != want {
            self.fails += 1;
            println!("FAIL {}: href_attr({:?}) = {:?}, want {:?}", name, raw, got, want);
        }
    }

    /// 标签（`<a` 之后、`>` 之前的字节）里的 href → 地址。
    fn tag(&mut self, name: &str, tag: &str, want: Option<&str>) {
        let mut buf = [0u8; URL_MAX];
        let got = url::find_href(tag.as_bytes(), &mut buf).map(|n| {
            String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".into())
        });
        self.checks += 1;
        let want = want.map(|s| s.to_string());
        if got != want {
            self.fails += 1;
            println!("FAIL {}: find_href({:?}) = {:?}, want {:?}", name, tag, got, want);
        }
    }

    /// 折叠一条**写进复用缓冲**的地址：缓冲前半段是上一次更长的地址，`url` 只
    /// 覆盖真正的长度 `n`，后面留着旧字节。浏览器地址栏就是同一个 `[u8; URL_MAX]`
    /// 被反复覆写，所以这条路径必须只看 `n` 以内。
    fn norm_stale(&mut self, name: &str, stale: &str, url: &str, want: &str) {
        let mut buf = [0u8; URL_MAX];
        let s = stale.as_bytes();
        let u = url.as_bytes();
        assert!(s.len() > u.len(), "stale must be longer than url");
        buf[..s.len()].copy_from_slice(s);
        buf[..u.len()].copy_from_slice(u);
        let n = url::norm_url(&mut buf, u.len());
        let got = String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".into());
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!(
                "FAIL {}: norm({:?} in buffer {:?}) = {:?}, want {:?}",
                name, url, stale, got, want
            );
        }
    }

    fn split(&mut self, url: &str, want: Option<(&str, &str, u16, bool)>) {
        self.checks += 1;
        let got = split_url(url);
        if got != want {
            self.fails += 1;
            println!("FAIL split_url({:?}) = {:?}, want {:?}", url, got, want);
        }
    }

    /// 地址栏输入的补全：喂进去的是用户敲的原始字节，比对补完的地址与判定码。
    fn scheme(&mut self, name: &str, raw: &str, want: (&str, u8)) {
        let mut buf = [0u8; URL_MAX];
        let b = raw.as_bytes();
        buf[..b.len()].copy_from_slice(b);
        let (n, code) = ensure_scheme(&mut buf, b.len());
        let got = String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".into());
        self.checks += 1;
        if got != want.0 || code != want.1 {
            self.fails += 1;
            println!(
                "FAIL {}: ensure_scheme({:?}) = ({:?}, {}), want ({:?}, {})",
                name, raw, got, code, want.0, want.1
            );
        }
    }
}

/// 旧实现的补全判定（从 bin/browser.rs 原样搬来，做反证用）：带 http(s):// 或
/// about: 的原样放行，冒号之后不像端口的一律当"不支持的协议"，其余补 "http://"。
/// 它中间没有"//host"这一档，所以 "//h/x" 会被补成 "http:////h/x"。
fn old_ensure_scheme(raw: &str) -> Option<String> {
    let low = raw.to_ascii_lowercase();
    if raw.is_empty()
        || low.starts_with("http://")
        || low.starts_with("https://")
        || low.starts_with("about:")
    {
        return Some(raw.to_string());
    }
    let b = raw.as_bytes();
    if b[0].is_ascii_alphabetic() {
        let mut i = 1;
        while i < b.len()
            && (b[i].is_ascii_alphanumeric() || b[i] == b'+' || b[i] == b'-' || b[i] == b'.')
        {
            i += 1;
        }
        if i < b.len() && b[i] == b':' {
            let mut j = i + 1;
            while j < b.len() && b[j].is_ascii_digit() {
                j += 1;
            }
            let nd = j - (i + 1);
            let port_like =
                nd > 0 && nd <= 5 && (j == b.len() || b[j] == b'/' || b[j] == b'?' || b[j] == b'#');
            if !port_like {
                return None;
            }
        }
    }
    Some(format!("http://{}", raw))
}

/// 旧实现的 authority 切分：只认 `'/'`。留着它把「旧代码在同样输入上会拼出
/// 什么」钉在用例里，这样以后谁把 `'?'`/`'#'` 从切分条件里删掉，会同时看到
/// 这里变红，而不只是理解成一条风格差异。
fn old_base(cur: &str, loc: &str) -> String {
    let sep = cur.find("://").unwrap();
    let after = &cur[sep + 3..];
    let auth_end = after.find('/').unwrap_or(after.len());
    let base = &cur[..sep + 3 + auth_end];
    let page = strip_frag(&cur[sep + 3 + auth_end..]);
    let page = match page.find('?') {
        Some(i) => &page[..i],
        None => page,
    };
    if loc.starts_with('/') {
        return format!("{}{}", base, loc);
    }
    let dir = match page.rfind('/') {
        Some(i) => &page[..i + 1],
        None => "/",
    };
    format!("{}{}{}", base, dir, loc)
}

fn main() {
    let mut r = Runner::new();

    /* ---- 基地地址带查询串：这是本轮修的那一类 -------------------------- */
    r.res("query page + relative", "http://host?q=1", "page.html",
          Some("http://host/page.html"));
    r.res("query page + nested relative", "http://host?v=2", "a/b.html?x=1#f",
          Some("http://host/a/b.html?x=1"));
    r.res("query page + root absolute", "http://host?q=1", "/root",
          Some("http://host/root"));
    r.res("query page + query only", "http://host?q=1", "?p=2",
          Some("http://host/?p=2"));
    r.res("query page + scheme-relative", "http://host?q=1", "//cdn.example/x",
          Some("http://cdn.example/x"));

    /* ---- 基地地址带片段 ------------------------------------------------ */
    r.res("fragment page + relative", "http://host#top", "x.html",
          Some("http://host/x.html"));
    r.res("fragment page + root", "http://host#top", "/a",
          Some("http://host/a"));

    /* ---- 常规路径仍然要正确 -------------------------------------------- */
    r.res("bare host + relative", "http://h", "page", Some("http://h/page"));
    r.res("dir page + relative", "http://h/a/b/", "../up.html",
          Some("http://h/a/up.html"));
    r.res("deep dot segments", "http://h/a/b/c", "../../../x", Some("http://h/x"));
    r.res("query on dir page", "http://h/a/b?x=1", "c?y=2", Some("http://h/a/c?y=2"));

    /* ---- 非 http/https 的 scheme：必须拒绝，不能拼成相对路径 -------------
     * 旧实现只认 http:// 与 https://，其余一律落到相对分支：点一个
     * <a href="mailto:a@b"> 会对页面所在的域发一个 "/dir/mailto:a@b" 请求，
     * 地址栏也被改写成这个不存在的地址。 */
    r.res("mailto refused", "http://h/dir/page", "mailto:a@b", None);
    r.res("javascript refused", "http://h/dir/page", "javascript:void(0)", None);
    r.res("ftp refused", "http://h/dir/page", "ftp://files.example/x", None);
    r.res("tel refused", "http://h/dir/page", "tel:+8610", None);
    r.res("data refused", "http://h/dir/page", "data:text/html,hi", None);
    r.res("uppercase scheme still taken", "http://h/dir/page", "HTTPS://Other/x",
          Some("HTTPS://Other/x"));
    /* 形如 host:port 的不是 scheme：冒号后全是数字，仍按相对路径解析。 */
    r.res("host:port is relative", "http://h/dir/page", "example.com:8080/x",
          Some("http://h/dir/example.com:8080/x"));
    /* 纯片段仍然解析成同一文档（不能被 scheme 检查误伤）。 */
    r.res("fragment still same doc", "http://h/a#x", "#sec", Some("http://h/a"));
    r.res("absolute href wins", "http://h/a", "https://other/z", Some("https://other/z"));
    r.res("absolute href case", "http://h/a", "HTTP://H/x", Some("HTTP://H/x"));
    r.res("pure fragment", "http://h/a", "#sec", Some("http://h/a"));
    r.res("port kept", "http://h:8080/a", "b", Some("http://h:8080/b"));
    r.res("userinfo kept in base", "http://u:p@h/a", "b", Some("http://u:p@h/b"));
    r.res("empty href", "http://h/a", "", Some("http://h/a"));
    r.res("no scheme in base", "host/a", "b", None);

    /* ---- 拆分：authority 在 '/', '?', '#' 处结束 ------------------------ */
    r.split("http://h/x", Some(("h", "/x", 80, false)));
    r.split("https://h/x", Some(("h", "/x", 443, true)));
    r.split("http://h:8080?q=1", Some(("h", "?q=1", 8080, false)));
    r.split("http://h?q=1", Some(("h", "?q=1", 80, false)));
    /* 片段不上线: 拆出来就是根路径本身。 */
    r.split("http://h#f", Some(("h", "/", 80, false)));
    r.split("http://h", Some(("h", "/", 80, false)));
    r.split("http://u:p@h:81/x", Some(("h", "/x", 81, false)));
    r.split("http://h:0/x", None);
    r.split("ftp://h/x", None);
    r.split("http:///x", None);

    /* ---- 点段折叠不得读越本条 URL 的长度 -------------------------------- */
    /* 地址栏/解析缓冲是复用的：上一条更长的地址会在 `n` 之后留字节。旧实现
     * `at_is()` 拿 buf.len() 判界，`"/a/."` 后面残留一个 '/' 就被当成 `"/./"`，
     * 尾斜杠被吃掉，地址栏显示 "http://h/a"，页面上的相对链接于是解析到上一级
     * 目录。 */
    r.norm_stale("dot leaf after longer page", "http://h/a/b/c", "http://h/a/.",
                 "http://h/a/");
    r.norm_stale("dot leaf deeper after longer page", "http://h/a/b/c/",
                 "http://h/a/b/.", "http://h/a/b/");
    /* 反方向：`..b` 是普通名字，陈旧字节也不能让它被当成 `..` 段。 */
    r.norm_stale("dotted name untouched", "http://h/a/b/c/", "http://h/a/..b",
                 "http://h/a/..b");
    r.norm_stale("double dot leaf", "http://h/a/b/c/d",
                 "http://h/a/b/..", "http://h/a/");

    /* ---- 地址栏首尾空白：粘贴来的 CRLF 也要裁掉 -------------------------- */
    r.trim("paste trailing LF", "http://h/a\n", "http://h/a");
    r.trim("paste trailing CRLF", "http://h/a\r\n", "http://h/a");
    r.trim("paste leading LF", "\nhttp://h/a", "http://h/a");
    r.trim("paste leading spaces", "  http://h/a", "http://h/a");
    r.trim("paste trailing space only", "http://h/a?q=1 ", "http://h/a?q=1");
    r.trim("inner space kept", "http://h/a b", "http://h/a b");
    r.trim("all blank", " \t\r\n", "");

    /* ---- 地址栏补全 ------------------------------------------------------
     * 这一批修的是"输入本身没问题、补全把它改坏了"的两类：
     *   "//host/path" 是 scheme-relative, 没有页面可参照时用默认传输;
     *   旧实现只认得"已经是 http://"和"别的 scheme", 于是它被补成
     *   "http:////host/path"(authority 为空 -> "地址无法解析");
     *   "http:host" / "http:/host" 是 RFC 3986 允许的分层写法, 旧实现把它
     *   当"别的 scheme"拒掉, 提示"只支持 http 与 https" - 而它本来就是 http。
     */
    r.scheme("scheme-relative", "//host/x", ("http://host/x", SCHEME_ADDED));
    r.scheme("scheme-relative with port", "//10.0.2.2:8000/",
             ("http://10.0.2.2:8000/", SCHEME_ADDED));
    r.scheme("scheme-relative bare", "//host", ("http://host", SCHEME_ADDED));
    r.scheme("http without slashes", "http:host/x", ("http://host/x", SCHEME_ADDED));
    r.scheme("http with one slash", "http:/host/x", ("http://host/x", SCHEME_ADDED));
    r.scheme("https without slashes", "https:host", ("https://host", SCHEME_ADDED));
    r.scheme("http extra slashes", "http:////host/x", ("http://host/x", SCHEME_ADDED));
    r.scheme("uppercase kept", "HTTP:Host/x", ("HTTP://Host/x", SCHEME_ADDED));
    /* 已经能直接取的原样放行。 */
    r.scheme("http as is", "http://host/x", ("http://host/x", SCHEME_AS_IS));
    r.scheme("https as is", "https://host/x", ("https://host/x", SCHEME_AS_IS));
    r.scheme("about as is", "about:novus", ("about:novus", SCHEME_AS_IS));
    /* 裸主机名与 host:port 仍然补 http://。 */
    r.scheme("bare host", "example.com/x", ("http://example.com/x", SCHEME_ADDED));
    r.scheme("host:port", "example.com:8080/x",
             ("http://example.com:8080/x", SCHEME_ADDED));
    /* 别的 scheme 明确拒绝, 不偷偷换成 http。 */
    r.scheme("ftp refused", "ftp://h/x", ("ftp://h/x", SCHEME_UNKNOWN));
    r.scheme("mailto refused", "mailto:a@b", ("mailto:a@b", SCHEME_UNKNOWN));
    r.scheme("file refused", "file:///x", ("file:///x", SCHEME_UNKNOWN));
    r.scheme("data refused", "data:text/html,hi", ("data:text/html,hi", SCHEME_UNKNOWN));
    /* 补前缀会超出 URL_MAX 时必须拒绝, 不能截断成另一个地址。 */
    {
        let long = format!("h{}", "a".repeat(192)); /* 193 字节 + "http://" + NUL > 200 */
        r.scheme("too long", &long, (long.as_str(), SCHEME_NOROOM));
    }
    r.scheme("empty stays empty", "", ("", SCHEME_AS_IS));

    /* ---- href 属性值：字符引用与换行 ------------------------------------
     * 属性不是 URL。页面里 `?p=2&amp;q=x` 过去被原样塞进链接表，服务器收到
     * 的第二个参数叫 "amp;q"；`href="/a\n/b"` 把裸换行写进请求行，请求行
     * 在 "/a" 之后就被截断。 */
    r.href("amp in query", "?p=2&amp;q=x", Some("?p=2&q=x"));
    r.href("numeric amp", "?a=1&#38;b=2", Some("?a=1&b=2"));
    r.href("hex numeric amp", "?a=1&#x26;b=2", Some("?a=1&b=2"));
    r.href("uppercase entity", "?a=1&AMP;b=2", Some("?a=1&b=2"));
    r.href("lt and gt", "/x?a=&lt;b&gt;", Some("/x?a=<b>"));
    r.href("quot", "/q?a=&quot;v&quot;", Some("/q?a=\"v\""));
    r.href("apos", "/q?a=&apos;v&apos;", Some("/q?a='v'"));
    /* 不认识的实体与裸 & 都是普通文本，不能凭空吃掉。 */
    r.href("unknown entity kept", "/q?a=&foo;b", Some("/q?a=&foo;b"));
    r.href("bare ampersand kept", "/q?a=1&b=2", Some("/q?a=1&b=2"));
    r.href("half entity kept", "/q?a=&ampb", Some("/q?a=&ampb"));
    /* 折行的属性值：制表/换行属于排版，不属于地址；首尾空白裁掉，
     * 中间的空格保留（请求目标那一步会百分号编码）。 */
    r.href("newline inside", "/a\n/b", Some("/a/b"));
    r.href("tab inside", "/a\t/b", Some("/a/b"));
    r.href("crlf inside", "/a\r\n/b", Some("/a/b"));
    r.href("padded", "  /a/b  ", Some("/a/b"));
    r.href("inner space kept", "/a b", Some("/a b"));
    r.href("utf8 numeric", "&#20013;.html", Some("中.html"));
    r.href("empty", "", None);
    r.href("only space", "   ", None);
    r.href("nul ref replaced", "/a&#0;b", Some("/a\u{FFFD}b"));

    /* 端到端：属性 → 解析出的完整地址。 */
    {
        let mut buf = [0u8; URL_MAX];
        let n = url::href_attr(b"?p=2&amp;q=x", &mut buf).unwrap();
        let loc = String::from_utf8(buf[..n].to_vec()).unwrap();
        let got = resolve_url("http://host/list?p=1", &loc, &mut buf)
            .map(|m| String::from_utf8(buf[..m].to_vec()).unwrap());
        r.checks += 1;
        if got.as_deref() != Some("http://host/list?p=2&q=x") {
            r.fails += 1;
            println!("FAIL href->resolve amp: got {:?}", got);
        }
        /* 无引号 `/a/b`：旧实现遇到 '/' 就断，名字为空，链接整个消失。 */
        let n = url::href_attr(b"/a/b", &mut buf).unwrap();
        let loc = String::from_utf8(buf[..n].to_vec()).unwrap();
        let got = resolve_url("http://host/dir/page.html", &loc, &mut buf)
            .map(|m| String::from_utf8(buf[..m].to_vec()).unwrap());
        r.checks += 1;
        if got.as_deref() != Some("http://host/a/b") {
            r.fails += 1;
            println!("FAIL href->resolve unquoted: got {:?}", got);
        }
    }
    /* 超长属性值拒绝，不截断成另一个地址。 */
    {
        let long = format!("/{}", "a".repeat(URL_MAX));
        r.href("too long refused", &long, None);
    }

    /* 标签里取 href：引号 / 无引号 / 大小写 / 缺等号 / 没有 href。
     * ` href=/a/b` 旧实现遇到 '/' 就断，取到空串，链接整个消失。 */
    r.tag("quoted", " href=\"/a/b\"", Some("/a/b"));
    r.tag("quoted single", " href='/a/b'", Some("/a/b"));
    r.tag("unquoted path", " href=/a/b", Some("/a/b"));
    r.tag("unquoted trailing slash", " href=/a/", Some("/a/"));
    r.tag("unquoted amp entity", " href=\"?p=2&amp;q=x\"", Some("?p=2&q=x"));
    r.tag("unquoted with entity", " href=?p=2&amp;q=x", Some("?p=2&q=x"));
    r.tag("uppercase", " HREF=\"/x\"", Some("/x"));
    r.tag("space around =", " href = \"/x\" ", Some("/x"));
    r.tag("missing equals", " hreffoo=\"/x\"", None);
    r.tag("no href", " id=\"main\"", None);
    r.tag("empty value", " href=\"\"", None);
    r.tag("wrapped value", " href=\"/a\n/b\"", Some("/a/b"));
    r.tag("followed by attr", " href=/a/b class=x", Some("/a/b"));

    /* ---- 反证：旧实现在同样输入上会给出什么 ----------------------------- */
    r.checks += 1;
    if old_ensure_scheme("//host/x").as_deref() != Some("http:////host/x") {
        r.fails += 1;
        println!("FAIL counter-evidence: old_ensure_scheme(//host/x) changed");
    }
    r.checks += 1;
    if split_url(&old_ensure_scheme("//host/x").unwrap()) != None {
        r.fails += 1;
        println!("FAIL counter-evidence: old //host/x still parses");
    }
    r.checks += 1;
    if old_ensure_scheme("http:host/x").is_some() {
        r.fails += 1;
        println!("FAIL counter-evidence: old http:host/x was accepted");
    }


    r.checks += 1;
    if old_base("http://host?q=1", "page.html") != "http://host?q=1/page.html" {
        r.fails += 1;
        println!("FAIL counter-evidence: old_base(query page) changed");
    }
    r.checks += 1;
    if old_base("http://host#top", "x.html") != "http://host#top/x.html" {
        r.fails += 1;
        println!("FAIL counter-evidence: old_base(fragment page) changed");
    }

    println!("[BROWSER-URL-TEST] {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}

