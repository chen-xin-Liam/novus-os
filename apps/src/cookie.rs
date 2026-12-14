//! 浏览器 Cookie 罐（会话保持，PHP / 动态页的前提）。
//!
//! 这个浏览器一直是"一次请求一个世界"：请求里没有 `Cookie`，响应里的
//! `Set-Cookie` 也没人看。静态页看不出问题，但任何动态页都靠这一对头维持
//! 会话——PHP 的 `session_start()` 往客户端放 `PHPSESSID`，下一个请求要靠
//! 浏览器把它带回来才能找回同一个 `$_SESSION`；没有 Cookie，登录永远是
//! 未登录，验证码对不上，购物车每次刷新都清空。服务端看的是"每个请求都是
//! 新访客"，页面本身没错，错在客户端把会话丢了。
//!
//! 罐子最初只按主机存 `name=value`，`Domain` / `Path` 两个属性一律丢弃，
//! 于是两种真实站点上的会话都断：
//!
//!   * `Set-Cookie: sid=…; Domain=.example.com`（论坛的 `www` 与 `login`
//!     共用一个会话）。忽略 Domain 后这条只属于 `www.example.com`，跳到
//!     `login.example.com` 的下一步就是"新访客"，登录流程回到登录页。
//!   * `Set-Cookie: sid=…; Path=/admin`（面板与管理接口）。忽略 Path 后
//!     会话在所有路径都发：`/public` 的静态请求也带着管理员会话，越权面
//!     比服务端以为的大；反过来 `Path=/admin/` 与 `/administrator` 也分不开。
//!
//! 现在按 RFC 6265 收这两个属性：Domain 必须是请求主机的后缀（按标签边界，
//! 前导点舍去），不是就整条忽略——服务器不能替别的站点种 Cookie；Path 以 '/'
//! 开头才认，否则用 default-path（请求路径里最后一个 '/' 之前的部分）。发送时
//! 主机按 host-only / 后缀两条规则匹配，路径按 5.1.4 的前缀+边界规则匹配，
//! 长的路径先写（5.4）。Expires / Max-Age / Secure / HttpOnly 仍不实现：
//! 罐子是会话级、内存里、无分配器，过期与 https-only 需要时钟和 scheme，
//! 这一层拿不到。容量固定，被截断或装不下时宁可少带一个 Cookie，也不越界
//! 或伪造。纯字节逻辑，宿主机用例 (scripts/browser-cookie-selftest.rs) 编译
//! 的就是这份代码。

pub const JAR_SLOTS: usize = 8;
pub const HOST_MAX: usize = 64;
pub const PAIR_MAX: usize = 96;
pub const PATH_MAX: usize = 64;

/// 主机名的比较形式（RFC 6265 5.1.3 / RFC 4343：主机名大小写不敏感）。
///
/// 罐子以前按字节比主机名，于是 `Set-Cookie` 落在 `Example.COM` 上的会话
/// 在 `example.com` 的请求里一条都带不回去——用户把地址大写敲一遍，或者
/// 页面自己把链接写成 `Example.com`，登录就当场掉线；两种拼写还会各占
/// 一个槽位，同一个名字在 `Cookie:` 头里出现两次。ASCII 字母在这里折成
/// 小写（主机名只允许 ASCII，IDN 早在 ascii_host 里就成了 punycode）。
fn canon_host(host: &[u8], out: &mut [u8]) -> usize {
    let n = host.len().min(HOST_MAX - 1).min(out.len());

    for k in 0..n {
        out[k] = host[k].to_ascii_lowercase();
    }
    n
}

fn trim(s: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut b = s.len();

    while a < b && (s[a] == b' ' || s[a] == b'\t') {
        a += 1;
    }
    while b > a && (s[b - 1] == b' ' || s[b - 1] == b'\t') {
        b -= 1;
    }
    &s[a..b]
}

/// `; name=value` 属性段里 `name` 的值（名字大小写不敏感，两侧空白裁掉）。
///
/// `attrs` 是第一条 `;` 起的原文，含分号本身。属性名没有 `=` 的直接跳过：
/// `HttpOnly`、`Secure` 这种开关在这里本来就不看。
fn attr<'a>(attrs: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let mut rest = attrs;

    while !rest.is_empty() {
        let end = rest.iter().position(|c| *c == b';').unwrap_or(rest.len());
        let seg = trim(&rest[..end]);
        rest = if end < rest.len() { &rest[end + 1..] } else { &[] };

        let Some(eq) = seg.iter().position(|c| *c == b'=') else {
            continue;
        };
        let k = trim(&seg[..eq]);

        if k.len() == name.len() && k.eq_ignore_ascii_case(name) {
            return Some(trim(&seg[eq + 1..]));
        }
    }
    None
}

/// `host` 是否就是 `req`，或者是从 `req` 末尾按标签边界切下来的后缀（两者
/// 都已折成小写、没带前导点）。
///
/// `Domain=.example.com` 要能命中 `example.com` 与 `www.example.com`，但不能
/// 命中 `notexample.com`——后缀对了，边界没对上。
fn domain_matches(host: &[u8], req: &[u8]) -> bool {
    if host.is_empty() || host.len() > req.len() {
        return false;
    }
    if host.len() == req.len() {
        return host == req;
    }
    let at = req.len() - host.len();

    req[at - 1] == b'.' && &req[at..] == host
}

/// 请求路径去掉查询与片段：Cookie 的路径匹配只看 URI path（RFC 6265 5.1.4），
/// `?page=2` 不是路径的一部分。空路径（`http://host` 这种）按 RFC 当 "/"：请求
/// 行里本来也会补上那个斜杠。
fn path_only(p: &[u8]) -> &[u8] {
    let cut = p
        .iter()
        .position(|c| *c == b'?' || *c == b'#')
        .unwrap_or(p.len());
    let p = &p[..cut];

    if p.is_empty() {
        b"/"
    } else {
        p
    }
}

/// RFC 6265 5.1.4 的 default-path：请求路径里最后一个 '/' 之前的部分；只有
/// 根、或根本不以 '/' 开头时就是 "/"。
fn default_path(req: &[u8]) -> &[u8] {
    if !req.starts_with(b"/") {
        return b"/";
    }
    match req.iter().rposition(|c| *c == b'/') {
        Some(i) if i > 0 => &req[..i],
        _ => b"/",
    }
}

/// RFC 6265 5.1.4 的路径匹配：完全相同，或者 Cookie 路径是本路径的前缀且边界
/// 落在 '/' 上（`/admin` 命中 `/admin`、`/admin/x`，不命中 `/administrator`）。
fn path_matches(cookie: &[u8], req: &[u8]) -> bool {
    if cookie == req {
        return true;
    }
    if !req.starts_with(cookie) {
        return false;
    }
    match cookie.last() {
        Some(&b'/') => true,
        _ => req.get(cookie.len()) == Some(&b'/'),
    }
}

pub struct Jar {
    host: [[u8; HOST_MAX]; JAR_SLOTS],
    host_len: [u8; JAR_SLOTS],
    /// 这条只属于 `host` 本身（host-only，`Set-Cookie` 没写 Domain），还是也
    /// 属于它的子域（写了 Domain）。
    host_only: [bool; JAR_SLOTS],
    path: [[u8; PATH_MAX]; JAR_SLOTS],
    path_len: [u8; JAR_SLOTS],
    pair: [[u8; PAIR_MAX]; JAR_SLOTS],
    pair_len: [u8; JAR_SLOTS],
    used: [bool; JAR_SLOTS],
    next: usize,
}

impl Jar {
    pub const fn new() -> Jar {
        Jar {
            host: [[0u8; HOST_MAX]; JAR_SLOTS],
            host_len: [0u8; JAR_SLOTS],
            host_only: [true; JAR_SLOTS],
            path: [[0u8; PATH_MAX]; JAR_SLOTS],
            path_len: [0u8; JAR_SLOTS],
            pair: [[0u8; PAIR_MAX]; JAR_SLOTS],
            pair_len: [0u8; JAR_SLOTS],
            used: [false; JAR_SLOTS],
            next: 0,
        }
    }

    fn same_host(&self, i: usize, host: &[u8]) -> bool {
        self.used[i]
            && self.host_len[i] as usize == host.len()
            && &self.host[i][..host.len()] == host
    }

    fn same_path(&self, i: usize, path: &[u8]) -> bool {
        self.used[i]
            && self.path_len[i] as usize == path.len()
            && &self.path[i][..path.len()] == path
    }

    /// 槽位 `i` 里存的 `name` 是否等于 `name`。
    fn same_name(&self, i: usize, name: &[u8]) -> bool {
        let pl = self.pair_len[i] as usize;
        let eq = match self.pair[i][..pl].iter().position(|c| *c == b'=') {
            Some(e) => e,
            None => return false,
        };
        eq == name.len() && &self.pair[i][..eq] == name
    }

    fn drop_slot(&mut self, i: usize) {
        self.used[i] = false;
        self.host_len[i] = 0;
        self.path_len[i] = 0;
        self.pair_len[i] = 0;
    }

    /// 吸收一条 `Set-Cookie` 的头值。`req_path` 是这次响应对应的请求目标
    /// （`/admin/index?p=1` 或 `?q=1` 这种空路径都行）。返回是否改动了罐子。
    ///
    /// 只取第一段 `name=value`，属性里只看 `Domain=` 与 `Path=`（见文件头的
    /// 说明）。空值等于删除（服务端退出会话就是这么发的）。名字里带空格或
    /// 控制字节、没有 `=` 的一律丢弃——宁可少存一条，也不把坏字节塞进后面的
    /// 请求行。
    pub fn store(&mut self, host: &[u8], req_path: &[u8], set_cookie: &[u8]) -> bool {
        let mut pair = trim(set_cookie);
        let attrs: &[u8] = match pair.iter().position(|c| *c == b';') {
            Some(semi) => {
                let a = &pair[semi..];
                pair = trim(&pair[..semi]);
                a
            }
            None => b"",
        };
        let eq = match pair.iter().position(|c| *c == b'=') {
            Some(e) => e,
            None => return false,
        };
        let name = trim(&pair[..eq]);
        let value = trim(&pair[eq + 1..]);
        if name.is_empty()
            || name.iter().any(|c| *c <= b' ' || *c == b';' || *c == b'=')
            || value.iter().any(|c| *c < b' ' || *c == 0x7f || *c == b';')
        {
            return false;
        }

        let mut canon = [0u8; HOST_MAX];
        let hn = canon_host(host, &mut canon);
        let host = &canon[..hn];
        if host.is_empty() {
            return false;
        }

        /* Domain= 把 Cookie 从「这一台机器」放宽到「这个域」（RFC 6265 5.1.3）。
         * 前导点舍去、折小写；它必须是请求主机的后缀，否则整条忽略——服务器
         * 不能替别人的站点种 Cookie。没写或写了空值就是 host-only。 */
        let mut dom = [0u8; HOST_MAX];
        let (domain, host_only) = match attr(attrs, b"domain") {
            Some(d) if !d.is_empty() => {
                let d = if d.first() == Some(&b'.') { &d[1..] } else { d };
                if d.is_empty() {
                    return false;
                }
                let dn = canon_host(d, &mut dom);
                let d = &dom[..dn];
                if !domain_matches(d, host) {
                    return false;
                }
                (d, false)
            }
            _ => (host, true),
        };

        /* Path= 以 '/' 开头才算数，否则按 RFC 用 default-path。这样登录页种的
         * 会话不会跟着去 `/logout`，`/admin` 的 Cookie 也不会出现在根页面。 */
        let req_path = path_only(req_path);
        let path: &[u8] = match attr(attrs, b"path") {
            Some(p) if p.first() == Some(&b'/') => p,
            _ => default_path(req_path),
        };
        if path.len() >= PATH_MAX {
            /* 路径本身就把槽位占满了：存不下就不存，不写半条（截断会把
             * 作用域悄悄放大到不该去的地方）。 */
            return false;
        }

        /* 同一个 (名字, 域, 路径) 先找原槽位：更新值就是覆盖，不新增一条。 */
        let mut slot: Option<usize> = None;
        for i in 0..JAR_SLOTS {
            if self.same_host(i, domain)
                && self.host_only[i] == host_only
                && self.same_path(i, path)
                && self.same_name(i, name)
            {
                slot = Some(i);
                break;
            }
        }

        if value.is_empty() {
            if let Some(i) = slot {
                self.drop_slot(i);
                return true;
            }
            return false;
        }

        let mut buf = [0u8; PAIR_MAX];
        let mut n = 0usize;
        for &c in name {
            if n + 2 >= PAIR_MAX {
                return false; /* 名字本身就把槽位占满了，存不下就不存 */
            }
            buf[n] = c;
            n += 1;
        }
        buf[n] = b'=';
        n += 1;
        /* 值过长时截断而不是丢弃：会话键都很短，被截断的多半是跟踪串，
         * 留个前缀也比整条丢掉更接近服务端的期望。 */
        for &c in value {
            if n + 1 >= PAIR_MAX {
                break;
            }
            buf[n] = c;
            n += 1;
        }

        let i = match slot {
            Some(i) => i,
            None => {
                let mut free = None;
                for k in 0..JAR_SLOTS {
                    if !self.used[k] {
                        free = Some(k);
                        break;
                    }
                }
                match free {
                    Some(k) => k,
                    /* 罐子满了：按轮转淘汰，不因为第 9 个站点就再也不记新会话。 */
                    None => {
                        let k = self.next % JAR_SLOTS;
                        self.next = (self.next + 1) % JAR_SLOTS;
                        k
                    }
                }
            }
        };
        self.used[i] = true;
        self.host[i][..domain.len()].copy_from_slice(domain);
        self.host_len[i] = domain.len() as u8;
        self.host_only[i] = host_only;
        self.path[i][..path.len()].copy_from_slice(path);
        self.path_len[i] = path.len() as u8;
        self.pair[i][..n].copy_from_slice(&buf[..n]);
        self.pair_len[i] = n as u8;
        true
    }

    /// 给主机 `host` 上 `req_path` 这条请求拼 `Cookie:` 头的值（不含头名），
    /// 返回长度。装不下时只写完整的条目，绝不写半条。
    pub fn header(&self, host: &[u8], req_path: &[u8], out: &mut [u8]) -> usize {
        let mut canon = [0u8; HOST_MAX];
        let hn = canon_host(host, &mut canon);
        let host = &canon[..hn];
        let req_path = path_only(req_path);
        let mut idx = [0usize; JAR_SLOTS];
        let mut cnt = 0usize;

        for i in 0..JAR_SLOTS {
            if !self.used[i] {
                continue;
            }
            let hl = self.host_len[i] as usize;
            let sl = self.path_len[i] as usize;
            let h = &self.host[i][..hl];
            let ok_host = if self.host_only[i] {
                h == host
            } else {
                domain_matches(h, host)
            };

            if !ok_host || !path_matches(&self.path[i][..sl], req_path) {
                continue;
            }
            idx[cnt] = i;
            cnt += 1;
        }
        /* RFC 6265 5.4：路径长的先写（`/admin` 的会话排在 `/` 的会话前面），
         * 同一路径按创建时间（槽位顺序就是创建顺序）。罐子只有 8 个槽位，
         * 插入排序足够。 */
        for a in 1..cnt {
            let mut b = a;

            while b > 0 && self.path_len[idx[b - 1]] < self.path_len[idx[b]] {
                idx.swap(b - 1, b);
                b -= 1;
            }
        }

        let mut n = 0usize;
        let mut any = false;

        for k in 0..cnt {
            let i = idx[k];
            let pl = self.pair_len[i] as usize;
            let sep = if any { 2 } else { 0 };
            if n + sep + pl > out.len() {
                break;
            }
            if any {
                out[n] = b';';
                out[n + 1] = b' ';
                n += 2;
            }
            out[n..n + pl].copy_from_slice(&self.pair[i][..pl]);
            n += pl;
            any = true;
        }
        n
    }
}
