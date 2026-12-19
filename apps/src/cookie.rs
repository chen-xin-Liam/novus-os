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
//! 长的路径先写（5.4）。
//!
//! Expires / Max-Age 也收了（5.2.2 / 5.3）：`Max-Age=0` 或负数是"立刻删除"，
//! 这正是 PHP `session_destroy()` 与各家"退出登录"发的形状
//! （`Set-Cookie: sid=deleted; Max-Age=0`）。以前只把"空值"当删除，于是退出
//! 之后浏览器继续带着 `sid=deleted` 去每个页面——服务端每次都要新建会话，
//! 退出看起来没生效，槽位还被这条死 Cookie 占着。正的 Max-Age 与 `Expires`
//! 换算成绝对秒数（Unix epoch）存在槽位里，到点就不再发送并回收槽位；
//! Max-Age 优先于 Expires（5.3 第 3 步），两个都没有就是会话级（本进程内
//! 一直有效）。时钟由调用方通过 `now` 字段给出：`0` 表示"这一层没有钟"，
//! 此时绝对时间无从判断，只执行 `Max-Age<=0` 这种不需要钟的删除，其余按
//! 会话级保留——把没有时钟当成"全都过期"会当场清空所有会话。
//!
//! `Secure` 也收了（5.2.2 / 5.3 第 10 步）：带 `Secure` 的 Cookie 只从 TLS
//! 响应里接收，明文响应里整条忽略——连"删除"也忽略，服务端不能借明文通道动
//! 别人的安全会话。发送时同样只走 TLS：明文请求里一条都不带，否则 https 页
//! 种下的登录会话会在站点任意一个 http 页面上原样露出去。反方向的覆盖也挡住
//! （6265bis 的同一条保护）：明文响应不能改写已存在的安全 Cookie，否则同一
//! 站点 http 下的页面（或被注入的内容）就能把 https 的会话换成它选的值。
//! scheme 不在这一层的参数里，由调用方把当前这一跳的情况写进 `over_tls`
//! 字段——请求和响应各自按自己那一跳设置，重定向跨 scheme 时才不会串。
//!
//! `HttpOnly` 只收不执行：这个浏览器没有页内脚本引擎，也就没有能被它挡住的
//! 读接口。容量固定，被截断或装不下时宁可少带一个 Cookie，也不越界或伪造。
//! 纯字节逻辑（日期换算也是纯整数），宿主机用例 (scripts/browser-cookie-selftest.rs)
//! 编译的就是这份代码。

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
    /* `example.com.` 是 `example.com` 的绝对名（尾点是根标签，RFC 3986 3.2.2），
     * 两者是同一台主机。以前按字节比，页面里写了一次带点的绝对名，同一个站点
     * 的会话就分成了两份：带点那一跳一条 Cookie 都带不回去（登录看起来掉了），
     * 不带点那一跳也读不到带点那次种下的东西。折掉尾点再比。 */
    let mut host = host;
    if host.len() > 1 && host[host.len() - 1] == b'.' {
        host = &host[..host.len() - 1];
    }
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
/// `HttpOnly`、`Secure` 这种开关由 `flag()` 单独判定。
///
/// 同名属性出现多次时取**最后**一个：RFC 6265 5.2.2 把每个属性按出现顺序
/// 追加到 cookie-attribute-list，5.3 每一步读的都是 "the last attribute ...
/// with an attribute-name of X"（Domain / Path / Max-Age / Expires 都一样）。
/// 取第一个会让 `Path=/; Path=/shop` 这种覆盖写法落到旧的宽路径上，而服务端
/// 是按后者发出去的。
fn attr<'a>(attrs: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let mut rest = attrs;
    let mut found = None;

    while !rest.is_empty() {
        let end = rest.iter().position(|c| *c == b';').unwrap_or(rest.len());
        let seg = trim(&rest[..end]);
        rest = if end < rest.len() { &rest[end + 1..] } else { &[] };

        let Some(eq) = seg.iter().position(|c| *c == b'=') else {
            continue;
        };
        let k = trim(&seg[..eq]);

        if k.len() == name.len() && k.eq_ignore_ascii_case(name) {
            found = Some(trim(&seg[eq + 1..]));
        }
    }
    found
}

/// 开关型属性（`Secure`）在不在。RFC 6265 5.3 第 9 步只认属性名，不认值：
/// `Secure`、`Secure=`、`Secure=false` 都算带了这个属性（浏览器也不会把
/// `Secure=false` 当成"不要求安全通道"）。属性名大小写不敏感。
fn flag(attrs: &[u8], name: &[u8]) -> bool {
    let mut rest = attrs;

    while !rest.is_empty() {
        let end = rest.iter().position(|c| *c == b';').unwrap_or(rest.len());
        let seg = trim(&rest[..end]);
        rest = if end < rest.len() { &rest[end + 1..] } else { &[] };

        let k = match seg.iter().position(|c| *c == b'=') {
            Some(eq) => trim(&seg[..eq]),
            None => seg,
        };
        if k.len() == name.len() && k.eq_ignore_ascii_case(name) {
            return true;
        }
    }
    false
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

/// `host` 是不是 IP 字面量（IPv4 四段十进制，或含冒号的 IPv6）。
///
/// RFC 6265 5.3 第 5 步：请求主机本身是 IP 时，带 `Domain` 属性的整条拒绝。
/// 这条不是形式主义——`domain_matches()` 只验后缀，`Domain=3.4` 在
/// `1.2.3.4` 上完全合法（`3.4` 是它的标签边界的后缀），于是这条 Cookie
/// 会被送给 `5.3.4`、`6.3.4` 之类毫不相干的主机；`Domain=2.3.4` 同理。
fn is_ip_host(host: &[u8]) -> bool {
    if host.contains(&b':') {
        return true; /* IPv6 字面量 */
    }
    let mut parts = 0usize;

    for seg in host.split(|c| *c == b'.') {
        parts += 1;
        if seg.is_empty() || seg.len() > 3 || !seg.iter().all(|c| c.is_ascii_digit()) {
            return false;
        }
    }
    parts == 4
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

fn is_leap(y: i64) -> bool {
    y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)
}

fn days_in_month(y: i64, m: i64) -> i64 {
    match m {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 => {
            if is_leap(y) {
                29
            } else {
                28
            }
        }
        _ => 0,
    }
}

/// 公历日期到 1970-01-01 的天数（Howard Hinnant 的 days_from_civil）。不能
/// 用"每四年一闰"的近似式：1900、2100 不是闰年，误差会在 Cookie 的过期日
/// 上直接变成差一天。
fn days_from_civil(y: i64, m: i64, d: i64) -> i64 {
    let y = y - if m <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = (m + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    era * 146097 + doe - 719468
}

/// 一个 UTC 时刻的 Unix 秒数。字段越界（2 月 30 日、25 点）返回 None——
/// 坏日期不能变成一个"某个时刻"，否则 `Expires=31 Feb` 会删掉会话。
pub fn epoch_from_civil(y: i64, m: i64, d: i64, hh: i64, mi: i64, ss: i64) -> Option<i64> {
    if m < 1 || m > 12 || d < 1 || d > days_in_month(y, m) || hh < 0 || hh > 23 || mi < 0
        || mi > 59 || ss < 0 || ss > 59
    {
        return None;
    }
    Some(days_from_civil(y, m, d) * 86400 + hh * 3600 + mi * 60 + ss)
}

/// 本地时刻（内核 `localtime` 给的是已经按 `tz_hours` 平移过的钟面）换回
/// UTC 秒。浏览器拿它填 `Jar::now`，这样过期的会话不必等用户改时区。
pub fn epoch_from_local(
    y: i64,
    m: i64,
    d: i64,
    hh: i64,
    mi: i64,
    ss: i64,
    tz_hours: i64,
) -> Option<i64> {
    epoch_from_civil(y, m, d, hh, mi, ss).map(|e| e - tz_hours * 3600)
}

fn month_of(b: &[u8]) -> Option<i64> {
    const NAMES: [&[u8; 3]; 12] = [
        b"jan", b"feb", b"mar", b"apr", b"may", b"jun", b"jul", b"aug", b"sep", b"oct", b"nov",
        b"dec",
    ];

    if b.len() != 3 {
        return None;
    }
    let mut i = 0;

    while i < NAMES.len() {
        if b.eq_ignore_ascii_case(NAMES[i]) {
            return Some(i as i64 + 1);
        }
        i += 1;
    }
    None
}

fn digits(b: &[u8], min: usize, max: usize) -> Option<i64> {
    if b.len() < min || b.len() > max || !b.iter().all(|c| c.is_ascii_digit()) {
        return None;
    }
    let mut v: i64 = 0;

    for &c in b {
        v = v * 10 + (c - b'0') as i64;
    }
    Some(v)
}

/// RFC 6265 5.2.2 的 `Expires`：`Wdy, DD Mon YYYY HH:MM:SS GMT`（RFC 2616 的
/// 全日期），也认老的 `Wdy, DD-Mon-YYYY HH:MM:SS GMT`（RFC 850）——十年以上
/// 的老站点还在发。星期几只当分隔符丢掉，日期各段之间用空格或 '-' 都一样，
/// 后面的 GMT/UTC 可省略。末尾多出来的令牌直接判坏，不猜。
fn parse_http_date(v: &[u8]) -> Option<i64> {
    let s = trim(v);
    let s = match s.iter().position(|c| *c == b',') {
        Some(i) => trim(&s[i + 1..]),
        None => s,
    };
    let mut it = s
        .split(|c| *c == b' ' || *c == b'-')
        .filter(|t| !t.is_empty())
        .peekable();
    /* asctime 形状（`Sun Nov  6 08:49:37 1994`，RFC 6265 5.1.1 要求认）没有
     * 逗号，星期几只靠空格隔开：上面按逗号切就切不掉它，第一个令牌是
     * `Sun`，`digits()` 直接判坏，整条 Expires 被当成没写——一条早已过去的
     * 过期日期于是变成会话级 Cookie（退出登录删不掉东西）。而且 asctime 的
     * 字段顺序是「月 日 时:分:秒 年」，跟 RFC 1123 的「日 月 年 时:分:秒」
     * 正好换了头和尾：光扔掉星期几还不够，日月与年份的位置也得按形态走。 */
    let mut asctime = false;

    if let Some(first) = it.peek() {
        if first.len() == 3
            && first.iter().all(|c| c.is_ascii_alphabetic())
            && month_of(first).is_none()
        {
            it.next();
            asctime = true;
        }
    }
    /* asctime 的字段顺序是「月 日 时 年」，其余形态是「日 月 年 时」。 */
    let (d, m, yv, t) = if asctime {
        let m = month_of(it.next()?)?;
        let d = digits(it.next()?, 1, 2)?;
        let t = it.next()?;
        let yv = it.next()?;
        (d, m, yv, t)
    } else {
        let d = digits(it.next()?, 1, 2)?;
        let m = month_of(it.next()?)?;
        let yv = it.next()?;
        let t = it.next()?;
        (d, m, yv, t)
    };
    /* 年份认两位到四位（RFC 6265 5.1.1 的算法）：Netscape 时代的老站点还在发
     * `Expires=Sun, 06-Nov-94 08:49:37 GMT`，两位年份 70..=99 是 19xx、
     * 00..=69 是 20xx。以前只收四位，这类日期解析失败 → 整条 Expires 被当没
     * 写，Cookie 退化成会话级：老站"退出登录"发的 94 年（早过期）日期不但没
     * 删掉 sid，反而让它活到进程结束。一位数年份仍然判坏。 */
    let mut y = digits(yv, 2, 4)?;
    if yv.len() == 2 {
        y += if y >= 70 { 1900 } else { 2000 };
    }

    if t.len() < 5 {
        return None;
    }
    let mut tp = t.split(|c| *c == b':');
    let hh = digits(tp.next()?, 1, 2)?;
    let mi = digits(tp.next()?, 1, 2)?;
    let ss = digits(tp.next()?, 1, 2)?;
    if tp.next().is_some() {
        return None;
    }
    if let Some(zone) = it.next() {
        if !zone.eq_ignore_ascii_case(b"gmt") && !zone.eq_ignore_ascii_case(b"utc") {
            return None;
        }
    }
    if it.next().is_some() {
        return None;
    }
    epoch_from_civil(y, m, d, hh, mi, ss)
}

/// RFC 6265 5.2.2 的 `Max-Age`：可选的 '-' 加十进制秒数。'+' 不在语法里，
/// 有 '+' 的整条当坏（让 `Expires` 去决定），不猜用户是不是想加。值过大时
/// 饱和到 i64 上限，避免乘法溢出变成负数被当成"立刻过期"。
fn parse_max_age(v: &[u8]) -> Option<i64> {
    let s = trim(v);
    let (neg, s) = match s.split_first() {
        Some((&b'-', rest)) => (true, rest),
        _ => (false, s),
    };
    if s.is_empty() || s.len() > 18 || !s.iter().all(|c| c.is_ascii_digit()) {
        return None;
    }
    let mut v: i64 = 0;

    for &c in s {
        v = v.saturating_mul(10).saturating_add((c - b'0') as i64);
    }
    Some(if neg { -v } else { v })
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
    /// 绝对过期时刻（Unix 秒）；`0` 表示会话级（没有 Expires/Max-Age）。
    expires: [i64; JAR_SLOTS],
    /// 这条带了 `Secure`：只在 TLS 上发送，也只从 TLS 响应里接收/改写。
    secure: [bool; JAR_SLOTS],
    /// 调用方给的"现在"（Unix 秒）。`0` 表示这一层没有时钟：只做
    /// `Max-Age<=0` 的删除，不用绝对时间判过期。浏览器每次请求前都会刷新
    /// 它（`sys::localtime` + `sys::tz_hours`），宿主机用例直接赋定值。
    pub now: i64,
    /// 当前这一跳是否走 TLS。`Secure` 的收/发/改写都按它判定；浏览器在
    /// `fetch()` 前按请求的 `tls`、在 `cookie_absorb()` 里按响应的 `tls`
    /// 写入，所以跨 scheme 重定向时不会把上一跳的结论带到下一跳。
    pub over_tls: bool,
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
            expires: [0i64; JAR_SLOTS],
            secure: [false; JAR_SLOTS],
            now: 0,
            over_tls: false,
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
        self.expires[i] = 0;
        self.secure[i] = false;
    }

    /// 吸收一条 `Set-Cookie` 的头值。`req_path` 是这次响应对应的请求目标
    /// （`/admin/index?p=1` 或 `?q=1` 这种空路径都行）。返回是否改动了罐子。
    /// 这条响应走没走 TLS 由 `over_tls` 给出，`Secure` 的接收/改写都按它判。
    ///
    /// 只取第一段 `name=value`，属性里看 `Domain=` / `Path=` / `Max-Age=` /
    /// `Expires=` / `Secure`（见文件头的说明）。空值、`Max-Age<=0`、已经过去的
    /// `Expires` 都是删除（服务端退出会话就是这么发的）。名字里带空格或控制
    /// 字节、没有 `=` 的一律丢弃——宁可少存一条，也不把坏字节塞进后面的请求行。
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

        /* RFC 6265 5.3 第 10 步：带 Secure 的 Cookie 只从安全通道上接收。
         * 明文响应里整条忽略，连删除也不执行——否则明文通道上的任何一方都能
         * 替站点把安全会话"删掉"。 */
        let secure = flag(attrs, b"secure");
        if secure && !self.over_tls {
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
                /* 两条不许"放宽到整个后缀"的情形（RFC 6265 5.3 第 4/5 步）：
                 *
                 *   * 单标签域（`Domain=com`、`Domain=.com`、`Domain=local`）。
                 *     `evil.com` 上一条 `Domain=com` 通过了后缀校验，因为
                 *     `com` 是它的标签边界后缀；存下来之后这条 Cookie 会被
                 *     送给**每一个** .com 站点——任何能发 Set-Cookie 的页面
                 *     都能给别人的站点塞一个会话键。真实的域至少有两个标签；
                 *     公共后缀表这里没有，单标签已经是这条规则的最小实现。
                 *   * IP 字面量主机（见 is_ip_host）：IP 没有"子域"这回事，
                 *     `Domain=3.4` 在 `1.2.3.4` 上会把 Cookie 广播到所有
                 *     `*.3.4`。
                 *
                 * 两种情况的正确落点都是 host-only：`Domain` 恰好等于请求
                 * 主机本名时，host-only 的作用域和它一模一样（`localhost`
                 * 这类内网单标签主机还靠这一步保住会话）；只是不再往下层
                 * 扩。真正的放宽（`Domain=example.com` 之于 `www.example.com`）
                 * 不受影响。 */
                if is_ip_host(host) || !d.contains(&b'.') {
                    if d != host {
                        return false;
                    }
                    (host, true)
                } else {
                    (d, false)
                }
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

        /* 明文响应不能改写已有的安全 Cookie（6265bis 的保护，RFC 6265 本身
         * 没有这一条）：否则同一站点在 http 下的页面（或被注入的内容）就能
         * 把 https 种下的会话换成它选的值，Secure 等于白设。删除一起挡住。 */
        if !self.over_tls {
            if let Some(i) = slot {
                if self.secure[i] {
                    return false;
                }
            }
        }

        /* 过期（RFC 6265 5.2.2 + 5.3）：`Max-Age` 优先于 `Expires`，`Max-Age`
         * 是相对秒数、`Expires` 是绝对日期。`Max-Age=0` / 负数与"已经过去的
         * Expires"都是删除——退出登录发的就是这种形状。没有 `self.now`
         * 就判不了绝对时间：此时只执行不需要钟的 `Max-Age<=0`，正的
         * Max-Age 与 Expires 退化成会话级，宁可在本进程里多留一会，也不能
         * 因为"不知道现在几点"把用户的会话全清掉。
         *
         * `Max-Age` 的值不合语法时按 5.2.2 只丢这一个属性，`Expires` 仍然
         * 生效（5.3 的 "otherwise" 分支）。以前把整段换成 None 就不再回头看
         * Expires，`Set-Cookie: sid=x; Max-Age=soon; Expires=Thu, 01 Jan 1970
         * 00:00:01 GMT` 这种删除指令会变成一条进程内一直有效的会话 Cookie。 */
        let mut expires_at: i64 = 0;
        let mut delete = value.is_empty();
        let max_age = attr(attrs, b"max-age").and_then(parse_max_age);

        match max_age {
            Some(d) if d <= 0 => delete = true, /* 立刻过期 */
            Some(d) => {
                if self.now > 0 {
                    expires_at = self.now.saturating_add(d);
                }
            }
            None => {
                if let Some(t) = attr(attrs, b"expires").and_then(parse_http_date) {
                    if self.now > 0 && t <= self.now {
                        delete = true;
                    } else {
                        expires_at = t;
                    }
                }
            }
        }

        if delete {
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
        self.expires[i] = expires_at;
        self.secure[i] = secure;
        true
    }

    /// 给主机 `host` 上 `req_path` 这条请求拼 `Cookie:` 头的值（不含头名），
    /// 返回长度。装不下时只写完整的条目，绝不写半条。安全 Cookie 只在
    /// `over_tls` 为真时有资格出场（RFC 6265 5.4 第 1 步）。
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
            /* 到点的 Cookie 不再发送（RFC 6265 5.4 第 1 步的过期判定）。
             * 没有时钟时 `expires` 只能是会话级或绝对值待判，一律照发。 */
            if self.expires[i] != 0 && self.now > 0 && self.expires[i] <= self.now {
                continue;
            }
            /* 安全 Cookie 不走明文：https 页种下的登录会话不能出现在同一站点
             * 的任何一个 http 请求里，那里谁都读得到。 */
            if self.secure[i] && !self.over_tls {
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

    /// 回收已经过期的槽位，返回清掉几条。罐子只有 8 个槽位，不回收的话
    /// 过期条目会一直占着位置，第 9 个站点靠轮转淘汰时丢掉的可能是别的
    /// 站点**还活着**的会话。浏览器在每个请求前调用一次（`now` 由它刷新）。
    pub fn prune(&mut self) -> usize {
        if self.now <= 0 {
            return 0; /* 没有钟，判不了绝对时间 */
        }
        let mut dropped = 0usize;

        for i in 0..JAR_SLOTS {
            if self.used[i] && self.expires[i] != 0 && self.expires[i] <= self.now {
                self.drop_slot(i);
                dropped += 1;
            }
        }
        dropped
    }
}
