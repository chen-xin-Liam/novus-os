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

#[path = "../apps/src/html_entity.rs"]
mod html_entity;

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

    /// 一条布尔断言：名字 + 条件，失败时只打名字。
    fn yes(&mut self, name: &str, ok: bool) {
        self.checks += 1;
        if !ok {
            self.fails += 1;
            println!("FAIL {}", name);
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

    /// 地址栏里敲的是地址还是搜索词：比对判定结果本身。
    fn addr(&mut self, name: &str, typed: &str, want: bool) {
        let got = url::looks_like_address(typed.as_bytes());
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {}: looks_like_address({:?}) = {}, want {}", name, typed, got, want);
        }
    }

    /// 搜索词 → 默认引擎地址（Bing），比对百分号编码后的完整 URL。
    fn query(&mut self, name: &str, typed: &str, want: &str) {
        let mut buf = [0u8; URL_MAX];
        let got = url::search_url(typed.as_bytes(), &mut buf)
            .map(|n| String::from_utf8(buf[..n].to_vec()).unwrap_or_else(|_| "<non-utf8>".into()));
        self.checks += 1;
        if got.as_deref() != Some(want) {
            self.fails += 1;
            println!("FAIL {}: search_url({:?}) = {:?}, want {:?}", name, typed, got, want);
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

    /// 两条地址是否同一份文档（片段不算）。
    fn same(&mut self, name: &str, a: &str, b: &str, want: bool) {
        let got = url::same_document(a, b);
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {}: same_document({:?}, {:?}) = {}, want {}", name, a, b, got, want);
        }
    }

    /// 片段与页面上的 `id` 是否指同一个锚点。
    fn anchor(&mut self, name: &str, id: &str, frag: &str, want: bool) {
        let got = url::frag_matches(id, frag);
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {}: frag_matches({:?}, {:?}) = {}, want {}", name, id, frag, got, want);
        }
    }

    /// 地址里的片段部分。
    fn frag(&mut self, name: &str, url: &str, want: Option<&str>) {
        let got = url::fragment(url);
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("FAIL {}: fragment({:?}) = {:?}, want {:?}", name, url, got, want);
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

    /// 主机名 ASCII 化（IDN）：整条地址进，整条地址出，None = 这个主机名
    /// 写不成 ASCII（或转换后放不进 URL_MAX）。
    fn idn(&mut self, name: &str, raw: &str, want: Option<&str>) {
        let mut buf = [0u8; URL_MAX];
        let b = raw.as_bytes();
        assert!(b.len() <= URL_MAX, "test url does not fit URL_MAX");
        buf[..b.len()].copy_from_slice(b);
        let got = url::ascii_url(&mut buf, b.len())
            .map(|n| String::from_utf8_lossy(&buf[..n]).into_owned());
        self.checks += 1;
        let want = want.map(|s| s.to_string());
        if got != want {
            self.fails += 1;
            println!("FAIL {}: ascii_url({:?}) = {:?}, want {:?}", name, raw, got, want);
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
          Some("http://host/a/b.html?x=1#f"));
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
    /* 纯片段仍然解析成同一文档，并且片段留在地址里（见下面的锚点组）。 */
    r.res("fragment still same doc", "http://h/a#x", "#sec", Some("http://h/a#sec"));
    r.res("absolute href wins", "http://h/a", "https://other/z", Some("https://other/z"));
    r.res("absolute href case", "http://h/a", "HTTP://H/x", Some("HTTP://H/x"));
    r.res("pure fragment", "http://h/a", "#sec", Some("http://h/a#sec"));
    r.res("port kept", "http://h:8080/a", "b", Some("http://h:8080/b"));
    r.res("userinfo kept in base", "http://u:p@h/a", "b", Some("http://u:p@h/b"));
    r.res("empty href", "http://h/a", "", Some("http://h/a"));
    r.res("no scheme in base", "host/a", "b", None);

    /* ---- RFC 3986 5.4：参考实现给的标准向量 ----------------------------
     * 这些不是随手编的地址，而是 RFC 5.4.1/5.4.2 里逐条列出的 base + 引用 →
     * 目标。片段不参与解析（它不是路径的一部分），但属于地址：以前它被整个
     * 丢掉，"#s" 和 "g#s" 的期望值都不带片段；现在接回去了，见每条的期望值。 */
    let base = "http://a/b/c/d;p?q";
    let rfc: &[(&str, &str)] = &[
        ("g", "http://a/b/c/g"),
        ("./g", "http://a/b/c/g"),
        ("g/", "http://a/b/c/g/"),
        ("/g", "http://a/g"),
        ("//g", "http://g"),
        ("?y", "http://a/b/c/d;p?y"),
        ("g?y", "http://a/b/c/g?y"),
        ("#s", "http://a/b/c/d;p?q#s"),
        ("g#s", "http://a/b/c/g#s"),
        ("g?y#s", "http://a/b/c/g?y#s"),
        (";x", "http://a/b/c/;x"),
        ("g;x", "http://a/b/c/g;x"),
        ("g;x?y#s", "http://a/b/c/g;x?y#s"),
        ("", "http://a/b/c/d;p?q"),
        (".", "http://a/b/c/"),
        ("./", "http://a/b/c/"),
        ("..", "http://a/b/"),
        ("../", "http://a/b/"),
        ("../g", "http://a/b/g"),
        ("../..", "http://a/"),
        ("../../", "http://a/"),
        ("../../g", "http://a/g"),
        /* 5.4.2 越界点段：折到根为止，不能上到 authority 之外。 */
        ("../../../g", "http://a/g"),
        ("../../../../g", "http://a/g"),
        ("/./g", "http://a/g"),
        ("/../g", "http://a/g"),
        ("g.", "http://a/b/c/g."),
        (".g", "http://a/b/c/.g"),
        ("g..", "http://a/b/c/g.."),
        ("..g", "http://a/b/c/..g"),
        ("./../g", "http://a/b/g"),
        ("./g/.", "http://a/b/c/g/"),
        ("g/./h", "http://a/b/c/g/h"),
        ("g/../h", "http://a/b/c/h"),
        ("g;x=1/./y", "http://a/b/c/g;x=1/y"),
        ("g;x=1/../y", "http://a/b/c/y"),
        /* 查询串里的点段不是路径：原样保留。 */
        ("g?y/./x", "http://a/b/c/g?y/./x"),
        ("g?y/../x", "http://a/b/c/g?y/../x"),
        ("g#s/./x", "http://a/b/c/g#s/./x"),
        ("g#s/../x", "http://a/b/c/g#s/../x"),
        /* 5.4.2 的 "http:g"（浏览器读法，不是 RFC 的严格读法）。 */
        ("http:g", "http://a/b/c/g"),
    ];
    for (loc, want) in rfc {
        r.res(loc, base, loc, Some(want));
    }

    /* ---- 页面自己的 scheme 写在 href 里：是本页协议，不是"别的协议" -----
     * <a href="http:page.html"> 是朴素生成器常见的写法。旧实现把它当不支持
     * 的协议丢掉，点上去只显示"此链接的协议不受支持"——而那是 http。 */
    r.res("same scheme relative", base, "http:g", Some("http://a/b/c/g"));
    r.res("same scheme root path", base, "http:/g", Some("http://a/g"));
    r.res("same scheme bare name", base, "http:other/x",
          Some("http://a/b/c/other/x"));
    r.res("same scheme nothing after colon", base, "http:",
          Some("http://a/b/c/d;p?q"));
    r.res("same scheme case-insensitive", "https://h/a/b", "HTTPS:c",
          Some("https://h/a/c"));
    /* 反方向：页面是 https，href 写 http: 是一次降级，仍然拒绝而不是悄悄换
     * 传输层。这是原有判定，本用例把它固定住。 */
    r.res("downgrade still refused", "https://h/a/b", "http:g", None);

    /* ---- 空 href：RFC 3986 5.4 的引用就是"本文档" ----------------------
     * 上面 href 一节已把空值与纯空白固定为长度 0 的地址；这里补标签层：
     * 无引号的空值同样是空引用，而 hreflang / data-href 不能被误认成 href
     * 而把一条空引用塞进链接表。 */
    r.tag("anchor with bare empty href", " href=", Some(""));
    /* 同一批用例的反证：hreflang / data-href 不是 href，不能被当成空值命中。 */
    r.tag("hreflang is not href", " hreflang=\"en\"", None);
    r.tag("data-href is not href", " data-href=\"/x\"", None);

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

    /* ---- 主机名里夹着空格或控制字符 -------------------------------------
     * 主机名原样进 `Host:` 头，所以 CR/LF 不只是解析失败，而是往请求里插了一
     * 行新的头；空格则让 DNS 去查一个带空格的机器名。两者都必须在这里被拒。 */
    r.split("http://ho st/x", None);
    r.split("http://h\r\nst/x", None);
    r.split("http://h\nst/x", None);
    r.split("http://h\tst/x", None);
    r.split("http://h\u{7f}st/x", None);
    /* 反证：路径里的空格不是一个"坏地址"，它会被百分号编码成 %20 发出去。 */
    r.split("http://h/a b.txt", Some(("h", "/a b.txt", 80, false)));
    /* 反证：userinfo 本来就要被丢掉，里面有什么都不影响主机名。 */
    r.split("http://u ser@h/x", Some(("h", "/x", 80, false)));

    /* ---- IPv6 字面量：方括号是主机的一部分 ------------------------------ */
    /* RFC 3986 3.2.2 的 IPv6 地址写成 "[::1]"，方括号属于主机名（Host 头和
     * 解析器都按带方括号的形式收）。旧实现无条件用 rfind(':') 找端口，于是
     * "http://[::1]/" 里方括号内的冒号被当成分隔符：主机 "["、端口 ":1]"，
     * 端口校验不过，一条完全合法的地址被整个拒掉；而没闭合的
     * "http://[::1" 反倒被收下，主机 "[:"、端口 1。 */
    r.split("http://[::1]/x", Some(("[::1]", "/x", 80, false)));
    r.split("http://[::1]", Some(("[::1]", "/", 80, false)));
    r.split("https://[::1]/", Some(("[::1]", "/", 443, true)));
    r.split("http://[fe80::1]:8080/x", Some(("[fe80::1]", "/x", 8080, false)));
    r.split("http://[::1]:80?q=1", Some(("[::1]", "?q=1", 80, false)));
    r.split("http://u:p@[::1]/x", Some(("[::1]", "/x", 80, false)));
    /* 反证：没闭合 / 方括号后面还有别的东西 / 方括号里不是地址。 */
    r.split("http://[::1", None);
    r.split("http://[::1]x/y", None);
    r.split("http://[]/x", None);
    r.split("http://[abc]/x", None);
    r.split("http://[::1]:/x", Some(("[::1]", "/x", 80, false)));
    r.split("http://[::1]:65536/x", None);

    /* ---- 空端口 -------------------------------------------------------- */
    /* RFC 3986 3.2.3: port = *DIGIT —— 零个数字也是合法端口，取该 scheme 的
     * 默认值。以前只认「全是数字」，于是 "http://h:/x" 这种别家浏览器都能打开
     * 的地址被判成无法解析，用户看到的是「无法解析该地址」，像是站点坏了。
     * 反证留在同一组里：冒号后不是数字仍然必须拒绝。 */
    r.split("http://h:/x", Some(("h", "/x", 80, false)));
    r.split("http://h:", Some(("h", "/", 80, false)));
    r.split("https://h:/x", Some(("h", "/x", 443, true)));
    r.split("http://h:8080:/x", None);
    r.split("http://h:abc/x", None);
    r.split("http://h:99999/x", None);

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
    /* 中文输入法/Word/微信里复制出来的地址，首尾常常是不可见的全角空格
     * U+3000、不换行空格 U+00A0、零宽空格 U+200B 或者 BOM(U+FEFF)。它们
     * 都不含 ASCII 空格字节，旧的逐字节裁剪把它们留在原地：首部那个把
     * scheme 读成"\u{3000}http"，地址栏直接报"不支持的协议"，尾部的则把主机名
     * 改成 DNS 里不存在的名字。两边都要裁掉，且只裁完整的 UTF-8 序列。 */
    r.trim(
        "full-width space around",
        "\u{3000}http://h/a\u{3000}",
        "http://h/a",
    );
    r.trim("nbsp around", "\u{00A0}http://h/a\u{00A0}", "http://h/a");
    r.trim("zero width space", "http://h/a\u{200B}", "http://h/a");
    r.trim("bom in front", "\u{FEFF}http://h/a", "http://h/a");
    r.trim(
        "mixed invisible runs",
        "\u{3000} \t\u{00A0}http://h/a\r\n\u{200B}\u{3000}",
        "http://h/a",
    );
    r.trim("only ideographic space", "\u{3000}\u{3000}", "");
    r.trim("inner full-width space kept", "http://h/a\u{3000}b", "http://h/a\u{3000}b");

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

    /* ---- 地址栏：这一串是地址还是搜索词 ------------------------------------
     * 旧实现给任何输入都补 "http://"，于是 "bing" 变成去解析主机 "bing"，
     * 浏览器回一句"地址无法解析" —— 地址栏收了文字，却只为它做不了的那件事
     * 怪用户。这一批把界线钉住：能放进 authority 的正常写法仍是地址，
     * 单词/短语/小数/带空格的都走搜索引擎。 */
    r.addr("domain", "baidu.com", true);
    r.addr("domain with path", "www.bing.com/search?q=x", true);
    r.addr("dotted quad", "10.0.2.2", true);
    r.addr("dotted quad with port", "10.0.2.2:8000/", true);
    r.addr("localhost", "localhost", true);
    r.addr("localhost port upper", "LOCALHOST:1234", true);
    r.addr("two letter tld", "example.co.uk/x", true);
    r.addr("trailing root dot", "example.com.", true);
    r.addr("scheme relative", "//host/x", true);
    /* WHATWG special scheme 把 '\' 当 '/'。上面的 r.scheme 已经钉住
     * ensure_scheme("\\\\host\\x.html") 与 "bing.com\\search?q=x" 能规范成
     * 正确地址，但地址栏在这之前先问 looks_like_address()；旧实现只把
     * '/'、'?'、'#' 当分隔符，于是这两类输入被判成搜索词，根本走不到
     * ensure_scheme()。 */
    r.addr("scheme relative with backslashes", "\\\\host\\x", true);
    r.addr("scheme relative with backslashes and dotted file", "\\\\host\\x.html", true);
    r.addr("domain with backslash path", "bing.com\\search", true);
    r.addr("domain with backslash path and query", "bing.com\\search?q=x", true);
    r.addr("dotted quad with backslash path", "10.0.2.2\\index", true);
    r.addr("host:port with backslash path", "localhost:8000\\x", true);
    r.addr("absolute path", "/a/b", true);
    r.addr("userinfo", "user@host", true);
    r.addr("ipv6 literal", "[::1]:80", true);
    r.addr("bare word", "bing", false);
    r.addr("phrase", "novus os", false);
    r.addr("chinese phrase", "怎样修电脑", false);
    r.addr("decimal", "3.14", false);
    r.addr("numeric tail", "1.2.3.4.5", false);
    r.addr("hyphen word", "rust-lang", false);
    r.addr("empty label", "a..b", false);
    r.addr("single label with port-less colon tail", "a:b", true);
    r.addr("empty", "", true);

    /* ---- 搜索词 → 默认引擎：Bing ------------------------------------------
     * 编码用 RFC 3986 的 unreserved 集合，其余全部百分号转义：请求行里的空格
     * 会提前结束请求行，`&`/`=` 会凭空多出参数，非 ASCII（中文）必须走 UTF-8
     * 转义，`%` 自身也要转义（否则 "100%" 会变成半个转义序列）。 */
    const B: &str = "https://www.bing.com/search?q=";
    r.query("word", "bing", &format!("{}bing", B));
    r.query("space", "novus os", &format!("{}novus%20os", B));
    r.query("chinese", "怎样修电脑",
            &format!("{}{}", B,
                     "%E6%80%8E%E6%A0%B7%E4%BF%AE%E7%94%B5%E8%84%91"));
    r.query("ampersand", "a&b=c", &format!("{}a%26b%3Dc", B));
    r.query("plus", "C++", &format!("{}C%2B%2B", B));
    r.query("percent", "100%", &format!("{}100%25", B));
    r.query("slash stays encoded", "a/b", &format!("{}a%2Fb", B));
    r.query("unreserved kept", "a-b_c.d~e", &format!("{}a-b_c.d~e", B));
    /* 放不下就整体拒绝，绝不截断成另一个搜索词。 */
    {
        let long = "a".repeat(URL_MAX);
        let mut buf = [0u8; URL_MAX];
        r.checks += 1;
        if url::search_url(long.as_bytes(), &mut buf).is_some() {
            r.fails += 1;
            println!("FAIL too long query was accepted");
        }
    }
    /* 搜索串里带点段/查询符号，规范化不能碰它：整条地址原样进入请求。 */
    {
        let mut buf = [0u8; URL_MAX];
        let n = url::search_url("a/../b?c#d".as_bytes(), &mut buf).unwrap();
        let before = String::from_utf8(buf[..n].to_vec()).unwrap();
        let n2 = url::norm_url(&mut buf, n);
        let after = String::from_utf8(buf[..n2].to_vec()).unwrap();
        r.checks += 1;
        if before != after || !after.starts_with(B) {
            r.fails += 1;
            println!("FAIL norm mangled a search url: {:?} -> {:?}", before, after);
        }
        r.checks += 1;
        let (h, p, port, tls) = split_url(&after).unwrap();
        if h != "www.bing.com" || p != "/search?q=a%2F..%2Fb%3Fc%23d" || port != 443 || !tls {
            r.fails += 1;
            println!("FAIL search url splits to ({:?},{:?},{},{})", h, p, port, tls);
        }
    }

    /* ---- href 属性值：字符引用与换行 ------------------------------------
     * 属性不是 URL。页面里 `?p=2&amp;q=x` 过去被原样塞进链接表，服务器收到
     * 的第二个参数叫 "amp;q"；`href="/a\n/b"` 把裸换行写进请求行，请求行
     * 在 "/a" 之后就被截断。 */
    r.href("amp in query", "?p=2&amp;q=x", Some("?p=2&q=x"));
    r.href("numeric amp", "?a=1&#38;b=2", Some("?a=1&b=2"));
    r.href("hex numeric amp", "?a=1&#x26;b=2", Some("?a=1&b=2"));
    /* HTML 的字符引用名字区分大小写，`&AMP;` 不在表里，浏览器一律按字面量
     * 保留（以前 href 这边自己写了一份 eq_ignore_ascii_case 的对照表，把它
     * 当成了 `&amp;`，和正文、标题的解码结果不一致）。 */
    r.href("uppercase entity kept", "?a=1&AMP;b=2", Some("?a=1&AMP;b=2"));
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
    /* href 的字符引用走的是和正文/标题同一个解码器（html_entity::at）：
     * 以前这里只认 amp/lt/gt/quot/apos 五个名字，`&eacute;` 原样进了请求行。 */
    r.href("named ref beyond the five", "/s?q=caf&eacute;s", Some("/s?q=cafés"));
    r.href("nbsp in href", "/a&nbsp;b", Some("/a\u{00A0}b"));
    /* 省略分号：属性值里紧跟空白不受限制，紧跟字母数字或 '=' 时不解码。 */
    r.href("semicolon-less nbsp", "/a&nbsp b", Some("/a\u{00A0} b"));
    r.href("semicolon-less copy kept", "/x?a=1&copy=2", Some("/x?a=1&copy=2"));
    r.href("numeric without semicolon", "/x?n=&#169", Some("/x?n=©"));
    r.href("cp1252 numeric in href", "/x?q=don&#146;t", Some("/x?q=don\u{2019}t"));
    /* RFC 3986 5.4 的空引用是"本文档"，不是"没有地址"：长度 0 写进链接表，
     * resolve_raw() 再解析回当前页。旧实现在这里返回 None，锚点连链接表都
     * 进不去，点上去毫无反应。 */
    r.href("empty", "", Some(""));
    r.href("only space", "   ", Some(""));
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
    r.tag("empty value", " href=\"\"", Some(""));
    r.tag("wrapped value", " href=\"/a\n/b\"", Some("/a/b"));
    r.tag("followed by attr", " href=/a/b class=x", Some("/a/b"));

    /* ---- IDN：主机名按书写形式输入，上线路的必须是 ASCII ------------------
     * DNS 和 Host 头只认 ASCII。以前 "http://中文.example/" 被原样当主机名
     * 交给解析器：查的是一个 UTF-8 字节串，结果 NXDOMAIN，界面上写"连接失败"，
     * 而地址本身在别的浏览器里是好的。punycode 向量取自 RFC 3492 第 7.1 节和
     * Python 的 punycode 编解码器（同一算法的独立实现）。 */
    r.idn("chinese label", "http://中文.example/", Some("http://xn--fiq228c.example/"));
    r.idn("german label", "http://bücher.example/", Some("http://xn--bcher-kva.example/"));
    /* RFC 3492 7.1 (B): 他们为什么不说中文 */
    r.idn("rfc3492 sample B", "http://他们为什么不说中文.example/",
          Some("http://xn--ihqwcrb4cv8a8dqg056pqjye.example/"));
    r.idn("two non-ascii labels", "http://例え.テスト/",
          Some("http://xn--r8jz45g.xn--zckzah/"));
    r.idn("umlaut", "http://münchen.example/", Some("http://xn--mnchen-3ya.example/"));
    /* RFC 3492 7.1 (J)。RFC 的原文保留基础码点的大小写（"Tisaoh...Vit-"），
     * 而 IDNA 的 ToASCII 先折叠成小写，所以这里跟 Python 的 idna 编解码器对：
     * xn--tisaohkhngthchnitingvit-kjcr8268qyxafd2f1b9g。 */
    r.idn("rfc3492 sample J", "http://TạisaohọkhôngthểchỉnóitiếngViệt.example/",
          Some("http://xn--tisaohkhngthchnitingvit-kjcr8268qyxafd2f1b9g.example/"));
    r.idn("mixed case basic", "http://Bücher.example/", Some("http://xn--bcher-kva.example/"));
    r.idn("ascii and non-ascii", "http://Ab中文.example/", Some("http://xn--ab-ry2cs33g.example/"));
    /* 中文键盘打出来的句号也是分隔符（IDNA 的三个点号），否则整条会被当成一个
     * 标签，编码出来的名字没人注册。 */
    r.idn("ideographic full stop", "http://中文。example/", Some("http://xn--fiq228c.example/"));
    r.idn("fullwidth full stop", "http://中文．example/", Some("http://xn--fiq228c.example/"));
    r.idn("halfwidth ideographic full stop", "http://中文｡example/",
          Some("http://xn--fiq228c.example/"));
    /* 根点保留，它指向根而不是一个空标签。 */
    r.idn("trailing root dot", "http://中文.example./", Some("http://xn--fiq228c.example./"));
    /* ASCII 主机一律小写（DNS 大小写不敏感，Host 也该是规范形式），路径和查询
     * 一个字节都不动。 */
    r.idn("ascii host lowercased", "HTTP://WWW.Example.COM/Path?Q=1",
          Some("HTTP://www.example.com/Path?Q=1"));
    r.idn("port kept", "http://中文.example:8080/a?b=1",
          Some("http://xn--fiq228c.example:8080/a?b=1"));
    r.idn("userinfo kept", "http://user:pw@中文.example/x",
          Some("http://user:pw@xn--fiq228c.example/x"));
    /* 已经是 ASCII（含已经写好的 punycode）就一个字节不改。 */
    r.idn("punycode already", "http://xn--fiq228c.example/", Some("http://xn--fiq228c.example/"));
    r.idn("ipv6 literal", "http://[::1]:80/x", Some("http://[::1]:80/x"));
    r.idn("about page", "about:novus", Some("about:novus"));
    /* 写不成主机名的名字明确拒绝，不猜一个相近的：空格、超长标签、破折号在
     * 两端、中间的空标签、编码后超过 63 字节的标签。 */
    r.idn("space in host", "http://中文 example/", None);
    r.idn("label of 64 ascii", &format!("http://{}.example/", "a".repeat(64)), None);
    r.idn("leading hyphen", "http://-a.example/", None);
    r.idn("trailing hyphen", "http://a-.example/", None);
    r.idn("empty middle label", "http://a..b/", None);
    r.idn("punycode longer than 63", &format!("http://{}.example/", "日".repeat(60)), None);

    /* ---- 片段：属于地址、不参与解析、决定滚动 ---------------------------- */
    r.res("typed page with fragment", "http://h/", "http://h/doc#part2",
          Some("http://h/doc#part2"));
    r.res("relative with fragment", "http://h/a/page", "x.html#p1",
          Some("http://h/a/x.html#p1"));
    r.res("root path with fragment", "http://h/a/page", "/b#p1", Some("http://h/b#p1"));
    r.res("query with fragment", "http://h/a", "?q=1#p1", Some("http://h/a?q=1#p1"));
    r.res("bare hash", "http://h/a", "#", Some("http://h/a#"));
    r.res("empty href has no fragment", "http://h/a#x", "", Some("http://h/a"));
    r.res("fragment keeps dots out of the path", "http://h/a/b", "c#x/./y",
          Some("http://h/a/c#x/./y"));
    r.frag("fragment of a page", "http://h/a#part2", Some("part2"));
    r.frag("no fragment", "http://h/a", None);
    r.frag("empty fragment", "http://h/a#", Some(""));
    /* 页内目录靠这个判断「滚动」还是「重新请求」：host、path、query 都得一样，
     * 只差片段；http/https 与查询串不同都算另一份文档。 */
    r.same("hash nav is same doc", "http://h/a#x", "http://h/a", true);
    r.same("two fragments same doc", "http://h/a#x", "http://h/a#y", true);
    r.same("query differs", "http://h/a", "http://h/a?q=1", false);
    r.same("host differs", "http://h/a", "http://g/a", false);
    r.same("scheme differs", "https://h/a", "http://h/a", false);
    r.same("path differs", "http://h/a/x", "http://h/a/y", false);
    /* 锚点匹配：原样优先，其次百分号解码，最后 ASCII 大小写不敏感。 */
    r.anchor("exact", "part2", "part2", true);
    r.anchor("case-insensitive", "part2", "Part2", true);
    r.anchor("percent decoded", "第 1 节", "%E7%AC%AC%201%20%E8%8A%82", true);
    r.anchor("wrong anchor", "part2", "part3", false);
    r.anchor("not decoded twice", "a%20b", "a%2520b", true);
    r.anchor("bad escape stays literal", "a%zzb", "a%25zzb", true);
    r.anchor("truncated escape", "a%2", "a%252", true);
    r.anchor("empty id never matches", "", "x", false);

    /* ---- about: 内置页面：空白页要真空白，写错名字要拒绝 -----------------
     * 旧实现只有两个答案：`about:keys` 或"其它"，于是 `about:blank` 渲染成
     * 欢迎页并且状态栏还写 `about:novus`，`about:key` 这种拼错的名字同样
     * "加载成功"——存在与不存在的名字在屏幕上一模一样。 */
    r.yes("about:keys",
          url::about_page("keys") == url::ABOUT_PAGE_KEYS);
    r.yes("about:KEYS is case-insensitive",
          url::about_page("KEYS") == url::ABOUT_PAGE_KEYS);
    r.yes("about:blank",
          url::about_page("blank") == url::ABOUT_PAGE_BLANK);
    r.yes("about:Blank is case-insensitive",
          url::about_page("Blank") == url::ABOUT_PAGE_BLANK);
    r.yes("about:novus",
          url::about_page("novus") == url::ABOUT_PAGE_HOME);
    r.yes("about:home is the same document",
          url::about_page("home") == url::ABOUT_PAGE_HOME);
    r.yes("about: with nothing after the colon",
          url::about_page("") == url::ABOUT_PAGE_HOME);
    r.yes("about:key is refused",
          url::about_page("key") == url::ABOUT_PAGE_NONE);
    r.yes("about:blanket is refused",
          url::about_page("blanket") == url::ABOUT_PAGE_NONE);

    /* ---- 反斜杠：special scheme 里它就是 '/' ------------------------------
     *
     * `http:`/`https:` 属 WHATWG 的 special scheme，反斜杠是路径分隔符。旧实现
     * 把第一个 '/' 之前的一切都当 authority：地址栏里的
     * `http://host\index.html` 变成去查一台叫 `host\index.html` 的机器，
     * `href="\x.html"` 变成 `http://host/dir/\x.html`（请求行里再转 %5C）。
     */
    r.scheme("typed address, backslash after the host",
             "http://host\\index.html",
             ("http://host/index.html", SCHEME_AS_IS));
    r.scheme("typed bare host with backslashes",
             "host\\dir\\x.html",
             ("http://host/dir/x.html", SCHEME_ADDED));
    r.scheme("backslash inside the query is data, not a separator",
             "http://host\\a?q=1\\2",
             ("http://host/a?q=1\\2", SCHEME_AS_IS));
    r.scheme("typed address, backslashes right after the scheme",
             "http:\\\\host\\index.html",
             ("http://host/index.html", SCHEME_AS_IS));
    r.scheme("typed https address with backslashes after the colon",
             "https:\\\\host\\x",
             ("https://host/x", SCHEME_AS_IS));
    r.scheme("scheme followed by one backslash",
             "http:\\host",
             ("http://host", SCHEME_ADDED));
    r.scheme("scheme-relative address written with backslashes",
             "\\\\host\\x.html",
             ("http://host/x.html", SCHEME_ADDED));
    r.scheme("host:port followed by a backslash instead of a slash",
             "localhost:8000\\x",
             ("http://localhost:8000/x", SCHEME_ADDED));
    /* split_url() 拿到的是**已经规范过**的地址，所以这里只钉住"反斜杠不会被
     * 当成主机名的一部分"这条：authority 在 '\\' 处就结束。路径本身保持原样，
     * 由请求编码那一步（browser.rs fetch）把 '\\' 写成 '/'。 */
    r.split("http://host\\index.html",
            Some(("host", "\\index.html", 80, false)));
    r.split("https://host\\a\\b?q=1",
            Some(("host", "\\a\\b?q=1", 443, true)));
    r.res("relative link written with a backslash",
          "http://host/dir/page.html", "sub\\x.html",
          Some("http://host/dir/sub/x.html"));
    r.res("site-root link written with one backslash",
          "http://host/dir/page.html", "\\x.html",
          Some("http://host/x.html"));
    r.res("parent link written with backslashes",
          "http://host/dir/sub/page.html", "..\\x.html",
          Some("http://host/dir/x.html"));

    /* ---- 带点的主机名＋空端口不是 scheme ------------------------------- */
    /* RFC 3986 3.1 的字法允许 scheme 里出现 '.'，所以 "example.com:" 会被
     * scheme_of() 读成 scheme "example.com"，地址栏据此回「不支持的协议」——
     * 用户只是敲了个域名就在 ':' 上停了手。没有任何注册 scheme 带点，而这一
     * 位置上的带点单词必是主机名，于是按裸地址补 http://，末尾那个空端口冒号
     * 一并去掉。反证：真 scheme 仍要原样保留 / 仍然拒绝。 */
    r.scheme("host name with a trailing colon", "example.com:",
             ("http://example.com", SCHEME_ADDED));
    r.scheme("host name with a port and a trailing colon", "example.com:8080:",
             ("http://example.com:8080", SCHEME_ADDED));
    r.scheme("mailto: is still an unknown scheme", "mailto:a@b",
             ("mailto:a@b", SCHEME_UNKNOWN));
    r.scheme("about: is untouched", "about:blank", ("about:blank", SCHEME_AS_IS));
    r.res("base itself carries backslashes",
          "http://host\\dir\\page.html", "x.html",
          Some("http://host/dir/x.html"));
    r.href("href value with a backslash", "sub\\x.html", Some("sub/x.html"));
    r.href("an already escaped %5C stays escaped", "a%5Cb", Some("a%5Cb"));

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
    /* 旧地址栏把单词当主机：补成 "http://bing"，DNS 里查 "bing"，用户看到的是
     * "连接失败" 或 "地址无法解析" —— 也就是搜索这件事以前根本不存在。 */
    r.checks += 1;
    if old_ensure_scheme("bing").as_deref() != Some("http://bing") {
        r.fails += 1;
        println!("FAIL counter-evidence: old bar no longer turned a word into a host");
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

