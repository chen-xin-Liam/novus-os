//! 浏览器 Cookie 罐（会话保持，PHP / 动态页的前提）。
//!
//! 这个浏览器一直是"一次请求一个世界"：请求里没有 `Cookie`，响应里的
//! `Set-Cookie` 也没人看。静态页看不出问题，但任何动态页都靠这一对头维持
//! 会话——PHP 的 `session_start()` 往客户端放 `PHPSESSID`，下一个请求要靠
//! 浏览器把它带回来才能找回同一个 `$_SESSION`；没有 Cookie，登录永远是
//! 未登录，验证码对不上，购物车每次刷新都清空。服务端看的是"每个请求都是
//! 新访客"，页面本身没错，错在客户端把会话丢了。
//!
//! 这里的实现刻意保持极小：按主机存 `name=value`，不实现 Domain/Path/
//! Expires（会话级、单主机、全路径），容量固定，无分配器。被截断或装不下
//! 时宁可少带一个 Cookie，也不越界或伪造。纯字节逻辑，宿主机用例
//! (scripts/browser-cookie-selftest.rs) 编译的就是这份代码。

pub const JAR_SLOTS: usize = 8;
pub const HOST_MAX: usize = 64;
pub const PAIR_MAX: usize = 96;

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

pub struct Jar {
    host: [[u8; HOST_MAX]; JAR_SLOTS],
    host_len: [u8; JAR_SLOTS],
    pair: [[u8; PAIR_MAX]; JAR_SLOTS],
    pair_len: [u8; JAR_SLOTS],
    used: [bool; JAR_SLOTS],
    next: usize,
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

impl Jar {
    pub const fn new() -> Jar {
        Jar {
            host: [[0u8; HOST_MAX]; JAR_SLOTS],
            host_len: [0u8; JAR_SLOTS],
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
        self.pair_len[i] = 0;
    }

    /// 吸收一条 `Set-Cookie` 的头值。返回是否改动了罐子。
    ///
    /// 只取第一段 `name=value`：`; path=/; HttpOnly; expires=…` 这些属性
    /// 对单主机、会话级、全路径的最小实现没有意义。空值等于删除（服务端
    /// 退出会话就是这么发的）。名字里带空格或控制字节、没有 `=` 的一律
    /// 丢弃——宁可少存一条，也不把坏字节塞进后面的请求行。
    pub fn store(&mut self, host: &[u8], set_cookie: &[u8]) -> bool {
        let mut pair = trim(set_cookie);

        if let Some(semi) = pair.iter().position(|c| *c == b';') {
            pair = trim(&pair[..semi]);
        }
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
        /* 同一个名字先找原槽位：更新值就是覆盖，不新增一条。 */
        let mut slot: Option<usize> = None;
        for i in 0..JAR_SLOTS {
            if self.same_host(i, host) && self.same_name(i, name) {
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
        self.host[i][..host.len()].copy_from_slice(host);
        self.host_len[i] = host.len() as u8;
        self.pair[i][..n].copy_from_slice(&buf[..n]);
        self.pair_len[i] = n as u8;
        true
    }

    /// 给 `host` 拼 `Cookie:` 头的值（不含头名），返回长度。装不下时只写
    /// 完整的条目，绝不写半条。
    pub fn header(&self, host: &[u8], out: &mut [u8]) -> usize {
        let mut canon = [0u8; HOST_MAX];
        let hn = canon_host(host, &mut canon);
        let host = &canon[..hn];
        let mut n = 0usize;
        let mut any = false;

        for i in 0..JAR_SLOTS {
            if !self.same_host(i, host) {
                continue;
            }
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
