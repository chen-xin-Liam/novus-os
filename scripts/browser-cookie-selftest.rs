//! 宿主机用例：浏览器 Cookie 罐（`apps/src/cookie.rs`，浏览器用的同一份代码）。
//!
//! HEAD 版本没有 Cookie 罐（`Set-Cookie` 一概丢弃、请求里也从不带 `Cookie`），
//! 所以这些断言在旧代码上整篇不成立；在当前代码上它们锁住的是动态页能连起来
//! 的几个必要条件：同名覆盖、跨主机隔离、空值即删除、属性段不进值、
//! 罐满轮转不越界、输出缓冲不够时不写半条、RFC 6265 的 Domain/Path
//! 作用域（`Domain=.example.com` 要让 `www` 与 `login` 共用会话，
//! `Path=/admin` 不能跟着去 `/public`，`/admin` 也不能命中 `/administrator`），
//! 以及 Expires / Max-Age 的过期判定（退出登录发的 `Max-Age=0` 必须真的删掉
//! 会话，正的秒数与绝对日期到点失效，过期槽位要能回收，没有时钟时不许把
//! 过去的 Date 当过期把会话全清掉），还有 `Secure` 的通道约束（安全 Cookie
//! 只在 TLS 上收/发，明文响应既不能种、也不能改写或删除已有的安全 Cookie）。
//!
//! 编译方式见 scripts/browser-cookie-selftest.sh。

#[path = "../apps/src/cookie.rs"]
mod cookie;

use cookie::{Jar, JAR_SLOTS, PAIR_MAX};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn ok(&mut self, name: &str, cond: bool, got: &[u8]) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!(
                "FAIL {name}: got {:?}",
                core::str::from_utf8(got).unwrap_or("<bytes>")
            );
        }
    }

    /// 根路径上的请求。绝大多数用例只关心主机，路径是 "/"。
    fn header_is(&mut self, jar: &Jar, host: &[u8], want: &[u8]) {
        self.header_is_at(jar, host, b"/", want);
    }

    fn header_is_at(&mut self, jar: &Jar, host: &[u8], path: &[u8], want: &[u8]) {
        let mut buf = [0u8; 512];
        let n = jar.header(host, path, &mut buf);
        self.ok(
            &format!(
                "header {:?} {:?}",
                core::str::from_utf8(host),
                core::str::from_utf8(path)
            ),
            &buf[..n] == want,
            &buf[..n],
        );
    }
}

fn host(i: usize) -> Vec<u8> {
    format!("h{i}.test").into_bytes()
}

fn pair(i: usize) -> Vec<u8> {
    format!("s{i}=v{i}").into_bytes()
}

fn main() {
    let mut r = Runner::new();
    let mut jar = Jar::new();

    /* 1. 一条 PHP 会话 Cookie，属性段（path/HttpOnly/expires）不能进值。 */
    jar.store(b"10.0.2.2", b"/", b"PHPSESSID=deadbeef42; path=/; HttpOnly");
    r.header_is(&jar, b"10.0.2.2", b"PHPSESSID=deadbeef42");

    /* 2. 第二条不同名字的 Cookie 追加在后面，顺序稳定（同一条路径上按创建
     * 顺序，RFC 6265 5.4）。 */
    jar.store(b"10.0.2.2", b"/", b"theme=dark; Path=/");
    r.header_is(&jar, b"10.0.2.2", b"PHPSESSID=deadbeef42; theme=dark");

    /* 3. 同名覆盖而不是新增一条（服务端刷新 session id 时就是这样）。 */
    jar.store(b"10.0.2.2", b"/", b"PHPSESSID=0123456789abcdef");
    r.header_is(&jar, b"10.0.2.2", b"PHPSESSID=0123456789abcdef; theme=dark");

    /* 4. 不同主机互不可见。 */
    r.header_is(&jar, b"example.com", b"");

    /* 5. 空值等于删除（退出会话）。 */
    jar.store(
        b"10.0.2.2",
        b"/",
        b"PHPSESSID=; expires=Thu, 01 Jan 1970 00:00:00 GMT",
    );
    r.header_is(&jar, b"10.0.2.2", b"theme=dark");

    /* 6. 没有 '=' 的头值不是 Cookie（`Set-Cookie: deleted` 这类垃圾）。 */
    let before = {
        let mut b = [0u8; 64];
        jar.header(b"10.0.2.2", b"/", &mut b)
    };
    let changed = jar.store(b"10.0.2.2", b"/", b"novalue");
    r.ok("no '=' rejected", !changed && before == 10, b"novalue");
    r.header_is(&jar, b"10.0.2.2", b"theme=dark");

    /* 7. 名字/值两边的空白被裁掉，名字里的空格直接拒绝。 */
    jar.store(b"10.0.2.2", b"/", b"  lang = zh-CN ; path=/");
    r.header_is(&jar, b"10.0.2.2", b"lang=zh-CN; theme=dark");
    let bad = jar.store(b"10.0.2.2", b"/", b"bad name=1");
    r.ok("space in name rejected", !bad, b"bad name=1");

    /* 8. 值里的 CR/LF 不能进请求头（请求头注入）。 */
    let bad = jar.store(b"10.0.2.2", b"/", b"evil=a\r\nX-Injected: 1");
    r.ok("CRLF in value rejected", !bad, b"evil=...");
    r.header_is(&jar, b"10.0.2.2", b"lang=zh-CN; theme=dark");

    /* 9. 罐满：第 JAR_SLOTS+4 个主机挤掉最早的槽位，但不越界、不 panic。 */
    let mut full = Jar::new();
    for i in 0..(JAR_SLOTS + 4) {
        full.store(&host(i), b"/", &pair(i));
    }
    let last = JAR_SLOTS + 3;
    r.header_is(&full, &host(last), &pair(last));
    r.header_is(&full, &host(0), b"");

    /* 10. 超长值被截断到槽位能放下，不写出 PAIR_MAX，也不丢整条。 */
    let mut long = Jar::new();
    let mut set = Vec::new();
    set.extend_from_slice(b"big=");
    set.extend_from_slice(&[b'v'; PAIR_MAX * 2]);
    long.store(b"h", b"/", &set);
    let mut lb = [0u8; 256];
    let n = long.header(b"h", b"/", &mut lb);
    r.ok(
        "long value truncated to slot",
        n == PAIR_MAX - 1 && lb[..n].starts_with(b"big="),
        &lb[..n.min(32)],
    );

    /* 11. 输出缓冲装不下：一条都不写，缓冲尾部保持原样。 */
    let mut small = Jar::new();
    small.store(b"h", b"/", b"a=1234567890");
    small.store(b"h", b"/", b"b=1234567890");
    let mut tight = [0x77u8; 10];
    let n = small.header(b"h", b"/", &mut tight);
    r.ok("short buffer writes nothing", n == 0, &tight[..]);
    r.ok(
        "short buffer untouched",
        tight.iter().all(|c| *c == 0x77),
        &tight[..],
    );

    /* 12. 主机名大小写不敏感（RFC 6265 5.1.3 / RFC 4343）：用户在地址栏大写
     * 敲一遍、页面里把链接写成 `Example.com`，指的仍是同一台机器，会话必须
     * 跟着走。旧实现按字节比主机名，这四条里前两条都拿不到 Cookie。 */
    let mut cj = Jar::new();
    cj.store(b"Example.COM", b"/", b"sid=abc");
    r.header_is(&cj, b"example.com", b"sid=abc");
    r.header_is(&cj, b"EXAMPLE.com", b"sid=abc");
    r.header_is(&cj, b"other.com", b"");

    /* 13. 换个大小写再发同一条 `Set-Cookie` 是覆盖同一个槽位，不是新占一个：
     * 否则同一个名字会在 `Cookie:` 头里出现两次，服务端读到的是旧值。 */
    cj.store(b"example.COM", b"/", b"sid=def");
    r.header_is(&cj, b"example.com", b"sid=def");

    /* 14. 大小写折叠只动字母：数字、点、连字符、下划线原样保留，IPv6 方括号
     * 也在（主机名不是 UTF-8）。 */
    let mut nj = Jar::new();
    nj.store(b"10.0.2.2", b"/", b"probe=1");
    r.header_is(&nj, b"10.0.2.2", b"probe=1");
    nj.store(b"my_host-A.test", b"/", b"k=v");
    r.header_is(&nj, b"MY_HOST-a.TEST", b"k=v");

    /* 15. `Domain=.example.com`：`www` 上种下的会话必须也能出现在
     * `login.example.com`——论坛跳转到登录子域时换的就是主机名。前导点舍去，
     * 域按标签边界匹配，`notexample.com`、`other.com` 都不能命中。 */
    let mut dj = Jar::new();
    dj.store(b"www.example.com", b"/", b"sid=abc; Domain=.example.com; Path=/");
    r.header_is_at(&dj, b"login.example.com", b"/auth", b"sid=abc");
    r.header_is(&dj, b"example.com", b"sid=abc");
    r.header_is(&dj, b"www.example.com", b"sid=abc");
    r.header_is(&dj, b"notexample.com", b"");
    r.header_is(&dj, b"other.com", b"");

    /* 16. host-only（没写 Domain）的 Cookie 不能去子域：`example.com` 上的
     * 会话被 `www.example.com` 读到是越界，不是方便。 */
    let mut hj = Jar::new();
    hj.store(b"example.com", b"/", b"k=v");
    r.header_is(&hj, b"example.com", b"k=v");
    r.header_is(&hj, b"www.example.com", b"");

    /* 17. 服务器替别人的域种 Cookie：Domain 不是请求主机的后缀时整条忽略
     * （RFC 6265 5.3 第 6 步）。 */
    let bad = dj.store(b"a.example.com", b"/", b"evil=1; Domain=b.example.com");
    r.ok("foreign Domain rejected", !bad, b"evil=1");
    let bad = dj.store(b"a.example.com", b"/", b"evil=1; Domain=ample.com");
    r.ok("label boundary respected", !bad, b"evil=1");

    /* 18. `Path=/admin`：`/admin` 与 `/admin/login` 带，`/administrator`、
     * `/public` 不带；`/` 上的会话两条请求都带。长的路径先写（5.4）。 */
    let mut pj = Jar::new();
    pj.store(b"h.test", b"/admin/login.php", b"adm=1; Path=/admin");
    pj.store(b"h.test", b"/admin/login.php", b"root=1; Path=/");
    r.header_is_at(&pj, b"h.test", b"/admin", b"adm=1; root=1");
    r.header_is_at(&pj, b"h.test", b"/admin/users", b"adm=1; root=1");
    r.header_is_at(&pj, b"h.test", b"/administrator", b"root=1");
    r.header_is_at(&pj, b"h.test", b"/public", b"root=1");

    /* 19. 没有 Path 属性时用 RFC 5.1.4 的 default-path：请求路径里最后一个
     * '/' 之前的部分。`/dir/page.html` 上的会话属于 `/dir`，不属于 `/`。 */
    let mut fj = Jar::new();
    fj.store(b"h.test", b"/dir/page.html", b"d=1");
    r.header_is_at(&fj, b"h.test", b"/dir/other", b"d=1");
    r.header_is_at(&fj, b"h.test", b"/dir", b"d=1");
    r.header_is(&fj, b"h.test", b"");
    /* 根目录下的页面（`/index`）default-path 就是 "/"。 */
    fj.store(b"h.test", b"/index", b"r=1");
    r.header_is(&fj, b"h.test", b"r=1");

    /* 20. 查询与片段不是路径：`/admin?x=1` 仍然命中 `Path=/admin`，
     * `/admin#top` 同理。 */
    r.header_is_at(&pj, b"h.test", b"/admin?x=1", b"adm=1; root=1");
    r.header_is_at(&pj, b"h.test", b"/admin#top", b"adm=1; root=1");

    /* 21. 同名不同路径是两条 Cookie（RFC 的 (名字, 域, 路径) 身份），
     * 长的先写；只有各自的作用域里出现。 */
    let mut sj = Jar::new();
    sj.store(b"h.test", b"/", b"a=1; Path=/");
    sj.store(b"h.test", b"/", b"a=2; Path=/sub");
    r.header_is_at(&sj, b"h.test", b"/sub/x", b"a=2; a=1");
    r.header_is_at(&sj, b"h.test", b"/other", b"a=1");

    /* 22. 删除也要按域和路径找同一条：退出时服务端发
     * `sid=; Domain=example.com; Path=/`，别的子域上不能再留着它。 */
    dj.store(b"login.example.com", b"/auth", b"sid=; Domain=example.com; Path=/");
    r.header_is(&dj, b"www.example.com", b"");
    r.header_is_at(&dj, b"login.example.com", b"/auth", b"");

    /* 23. Expires / Max-Age（RFC 6265 5.2.2 / 5.3）。退出登录发的是
     * `sid=deleted; Max-Age=0`——值不是空的，只有属性说"立刻过期"。旧实现
     * 只把"空值"当删除，于是这条被当普通 Cookie 存下来，浏览器退出之后每个
     * 页面还带着它去服务端，退出看起来没生效，槽位也被死条目占着。
     * 正值的 Max-Age 与绝对 Expires 要真的到点失效并回收槽位；没有时钟
     * （`now == 0`）时不许把 Expires 当过期，否则读不到 RTC 的机器一开机就
     * 把所有会话清掉。 */
    const T: i64 = 1_797_206_400; /* 2026-12-14T00:00:00Z */

    r.ok(
        "epoch 1970-01-01T00:00:01",
        cookie::epoch_from_civil(1970, 1, 1, 0, 0, 1) == Some(1),
        b"1",
    );
    r.ok(
        "epoch 2000-01-01",
        cookie::epoch_from_civil(2000, 1, 1, 0, 0, 0) == Some(946_684_800),
        b"946684800",
    );
    r.ok(
        "epoch 2026-12-14",
        cookie::epoch_from_civil(2026, 12, 14, 0, 0, 0) == Some(T),
        b"1797206400",
    );
    r.ok(
        "epoch 2024-02-29 accepted",
        cookie::epoch_from_civil(2024, 2, 29, 0, 0, 0).is_some(),
        b"2024-02-29",
    );
    r.ok(
        "epoch 2026-02-31 rejected",
        cookie::epoch_from_civil(2026, 2, 31, 0, 0, 0).is_none(),
        b"2026-02-31",
    );
    r.ok(
        "epoch 1900-02-29 rejected (not leap)",
        cookie::epoch_from_civil(1900, 2, 29, 0, 0, 0).is_none(),
        b"1900-02-29",
    );
    r.ok(
        "epoch local +08 → UTC",
        cookie::epoch_from_local(2026, 12, 14, 8, 0, 0, 8) == Some(T),
        b"1797206400",
    );

    let mut ej = Jar::new();
    ej.now = T;
    ej.store(b"h.test", b"/", b"sid=live; Path=/");
    r.header_is(&ej, b"h.test", b"sid=live");
    /* 退出登录：值非空，只是 Max-Age=0。 */
    let changed = ej.store(b"h.test", b"/", b"sid=deleted; Path=/; Max-Age=0");
    r.ok("Max-Age=0 deletes", changed, b"sid=deleted");
    r.header_is(&ej, b"h.test", b"");
    r.ok("Max-Age=0 leaves nothing behind", ej.prune() == 0, b"");
    /* 负数同样立刻过期；罐子里没有这条时不算改动了罐子。 */
    r.ok(
        "Max-Age=-1 is an expiry too",
        !ej.store(b"h.test", b"/", b"s2=a; Max-Age=-1"),
        b"s2=a",
    );
    /* 已经过去的 Expires，值非空，同样不存。 */
    r.ok(
        "past Expires not stored",
        !ej.store(
            b"h.test",
            b"/",
            b"sid=ghost; Path=/; Expires=Thu, 01 Jan 1970 00:00:01 GMT"
        ),
        b"sid=ghost",
    );
    r.header_is(&ej, b"h.test", b"");

    /* 正的 Max-Age：T + 3600 秒那一刻就失效（RFC 的 <= 比较）。 */
    ej.store(b"h.test", b"/", b"tick=1; Max-Age=3600");
    r.header_is(&ej, b"h.test", b"tick=1");
    ej.now = T + 3600;
    r.header_is(&ej, b"h.test", b"");

    /* 绝对 Expires（IMF-fixdate），默认大小写与两位日都不影响。 */
    let mut xj = Jar::new();
    xj.now = T;
    xj.store(
        b"h.test",
        b"/",
        b"exp=1; Expires=Mon, 14 Dec 2026 01:00:00 GMT",
    );
    r.header_is(&xj, b"h.test", b"exp=1");
    xj.now = T + 3600;
    r.header_is(&xj, b"h.test", b"");

    /* RFC 850 形状（`14-Dec-2026`，老站点还在发）也认。 */
    let mut rj = Jar::new();
    rj.now = T;
    rj.store(
        b"h.test",
        b"/",
        b"old=1; Expires=Monday, 14-Dec-2026 01:00:00 GMT",
    );
    r.header_is(&rj, b"h.test", b"old=1");
    rj.now = T + 3600;
    r.header_is(&rj, b"h.test", b"");

    /* 两位年份（RFC 6265 5.1.1：70..=99 → 19xx，00..=69 → 20xx）。Netscape 时代
     * 的 `Expires=Sun, 06-Nov-94 …` 今天仍能在老站点的退出登录里遇到：解析
     * 失败会把它退化成会话 Cookie，sid 就清不掉；正确解析成 1994 才会当场删。 */
    let mut yj = Jar::new();
    yj.now = T;
    yj.store(
        b"h.test",
        b"/",
        b"trace=1; Expires=Sun, 06-Nov-94 08:49:37 GMT",
    );
    r.header_is(&yj, b"h.test", b"");
    yj.store(
        b"h.test",
        b"/",
        b"two=1; Expires=Mon, 14-Dec-26 01:00:00 GMT",
    );
    r.header_is(&yj, b"h.test", b"two=1");
    yj.now = T + 3600;
    r.header_is(&yj, b"h.test", b"");

    /* Max-Age 优先于 Expires（5.3 第 3 步）：过去日期 + 正秒数仍是活的。 */
    let mut mj = Jar::new();
    mj.now = T;
    mj.store(
        b"h.test",
        b"/",
        b"combo=1; Expires=Thu, 01 Jan 1970 00:00:00 GMT; Max-Age=60",
    );
    r.header_is(&mj, b"h.test", b"combo=1");

    /* 坏日期不许变成"某个时刻"（31 Feb 会被钳成 3 月 3 日）：整条当没写，
     * Cookie 退化成会话级，仍在发送。 */
    mj.store(b"h.test", b"/", b"keep=1; Expires=31 Feb 2026 00:00:00 GMT");
    r.header_is(&mj, b"h.test", b"combo=1; keep=1");
    mj.store(b"h.test", b"/", b"keep2=1; Expires=not a date");
    r.header_is(&mj, b"h.test", b"combo=1; keep=1; keep2=1");

    /* 没有钟（now == 0）：过去的 Expires 不判过期（读不到 RTC 不能清会话），
     * 但 Max-Age<=0 这种不需要钟的删除照做。 */
    let mut nj = Jar::new();
    nj.store(
        b"h.test",
        b"/",
        b"sid=x; Expires=Thu, 01 Jan 1970 00:00:01 GMT",
    );
    r.header_is(&nj, b"h.test", b"sid=x");
    nj.store(b"h.test", b"/", b"sid=y; Max-Age=0");
    r.header_is(&nj, b"h.test", b"");

    /* 过期槽位要能回收：7 条到期 + 1 条活着，prune 只清那 7 条，活着的不动。 */
    let mut qj = Jar::new();
    qj.now = T;
    for i in 0..(JAR_SLOTS - 1) {
        let mut s = pair(i);
        s.extend_from_slice(b"; Max-Age=60");
        qj.store(&host(i), b"/", &s);
    }
    qj.store(b"live.test", b"/", b"live=1");
    qj.now = T + 120;
    let dropped = qj.prune();
    r.ok(
        "prune drops expired slots only",
        dropped == JAR_SLOTS - 1,
        format!("{dropped}").as_bytes(),
    );
    r.header_is(&qj, b"live.test", b"live=1");

    /* 24. Secure（RFC 6265 5.2.2 / 5.3 第 10 步）。https 上种下的登录会话不能
     * 出现在同一站点的 http 请求里——站点只有一两个页面还走明文，会话就在那
     * 里原样露出去。反方向也要挡：明文响应既不能种新的安全 Cookie，也不能
     * 改写/删除已有的——否则 http 页面（或被注入的内容）就能把会话换成它选
     * 的值，Secure 形同虚设。`Secure=false` 仍是"带了这个属性"（5.3 第 9 步
     * 只看属性名），不能当成明文可用。 */
    let mut sj = Jar::new();
    sj.over_tls = true;
    r.ok(
        "Secure stored over TLS",
        sj.store(b"h.test", b"/", b"sid=live; Path=/; Secure"),
        b"sid=live; Secure",
    );
    sj.store(b"h.test", b"/", b"theme=dark; Path=/");
    r.header_is(&sj, b"h.test", b"sid=live; theme=dark");
    sj.over_tls = false;
    r.header_is(&sj, b"h.test", b"theme=dark");
    r.ok(
        "Secure cookie refused from plaintext",
        !sj.store(b"h.test", b"/", b"plain=1; Secure"),
        b"plain=1; Secure",
    );
    r.ok(
        "plaintext cannot overwrite secure cookie",
        !sj.store(b"h.test", b"/", b"sid=evil; Path=/"),
        b"sid=evil",
    );
    r.ok(
        "plaintext cannot delete secure cookie",
        !sj.store(b"h.test", b"/", b"sid=; Path=/; Max-Age=0"),
        b"sid=deleted",
    );
    sj.over_tls = true;
    r.header_is(&sj, b"h.test", b"sid=live; theme=dark");
    r.ok(
        "Secure=false still marks it",
        sj.store(b"h.test", b"/", b"k=1; Secure=false"),
        b"k=1; Secure=false",
    );
    sj.over_tls = false;
    r.header_is(&sj, b"h.test", b"theme=dark");
    /* TLS 上的删除照常生效，槽位回收后同名普通 Cookie 可以在明文里重新种。 */
    sj.over_tls = true;
    r.ok(
        "Max-Age=0 deletes secure cookie over TLS",
        sj.store(b"h.test", b"/", b"sid=; Path=/; Max-Age=0"),
        b"sid=",
    );
    r.header_is(&sj, b"h.test", b"theme=dark; k=1");
    sj.over_tls = false;
    r.ok(
        "slot reuse drops the secure flag",
        sj.store(b"h.test", b"/", b"sid=again; Path=/"),
        b"sid=again",
    );
    r.header_is(&sj, b"h.test", b"sid=again; theme=dark");

    /* 25. 作用域不许被放大到后缀（RFC 6265 5.3 第 4/5 步）。`evil.com` 上一条
     * `Domain=com` 能通过"后缀 + 标签边界"的检查，存下来之后这条 Cookie 会被
     * 送给**每一个** .com 站点——任何能发 `Set-Cookie` 的页面都能给别人的站点
     * 塞一个会话键（会话固定/覆盖）。IP 字面量同理：`1.2.3.4` 上的
     * `Domain=3.4` 会把 Cookie 广播到所有 `*.3.4`。两种情形都只能退化成
     * host-only（`Domain` 恰好等于请求主机时作用域本来就一样），不能放宽。 */
    let mut piece = Jar::new();
    r.ok(
        "Domain=com refused",
        !piece.store(b"evil.com", b"/", b"sid=pwn; Domain=com; Path=/"),
        b"sid=pwn",
    );
    r.ok(
        "Domain=.com refused",
        !piece.store(b"evil.com", b"/", b"sid=pwn; Domain=.com; Path=/"),
        b"sid=pwn",
    );
    r.header_is(&piece, b"bank.com", b"");
    r.header_is(&piece, b"example.com", b"");
    r.header_is(&piece, b"evil.com", b"");
    let mut ipj = Jar::new();
    r.ok(
        "Domain=3.4 on an IP host refused",
        !ipj.store(b"1.2.3.4", b"/", b"x=1; Domain=3.4; Path=/"),
        b"x=1",
    );
    r.header_is(&ipj, b"1.2.3.4", b"");
    r.header_is(&ipj, b"5.3.4", b"");
    /* `Domain` 正好等于主机本名时落成 host-only，不丢会话。 */
    r.ok(
        "Domain equal to the IP host is kept as host-only",
        ipj.store(b"1.2.3.4", b"/", b"x=2; Domain=1.2.3.4; Path=/"),
        b"x=2",
    );
    r.header_is(&ipj, b"1.2.3.4", b"x=2");
    r.header_is(&ipj, b"9.1.1.1", b"");
    /* 内网单标签主机（`localhost`、`nas`）本来就只有一个标签：`Domain` 不能把
     * 会话丢掉，但也不能变成"所有单标签主机共用"。 */
    let mut loj = Jar::new();
    r.ok(
        "Domain=localhost stays host-only",
        loj.store(b"localhost", b"/", b"sid=lo; Domain=localhost; Path=/"),
        b"sid=lo",
    );
    r.header_is(&loj, b"localhost", b"sid=lo");
    r.header_is(&loj, b"nas", b"");
    r.ok(
        "Domain=nas on localhost refused",
        !loj.store(b"localhost", b"/", b"evil=1; Domain=nas; Path=/"),
        b"evil=1",
    );
    r.header_is(&loj, b"nas", b"");

    /* 26. RFC 6265 5.1.1 的第三种日期形状：asctime（`Sun Nov  6 08:49:37 1994`），
     * 没有逗号、字段顺序是「星期 月 日 时 年」。以前按「日 月 年 时」解析，
     * 第一个令牌就是星期几 → 整条 Expires 判坏 → 早已过去的过期日期被当成
     * 没写，服务端"退出登录"发的清 Cookie 反而让会话活到进程结束。 */
    let mut aj = Jar::new();
    aj.now = 1_700_000_000; /* 2023-11-14 */
    aj.store(b"old.example", b"/", b"sid=1; Path=/");
    r.header_is(&aj, b"old.example", b"sid=1");
    r.ok(
        "asctime past Expires deletes the cookie",
        aj.store(
            b"old.example",
            b"/",
            b"sid=1; Path=/; Expires=Sun Nov  6 08:49:37 1994",
        ),
        b"asctime past",
    );
    r.header_is(&aj, b"old.example", b"");
    r.ok(
        "asctime future Expires keeps the cookie",
        aj.store(
            b"old.example",
            b"/",
            b"sid=2; Path=/; Expires=Wed Nov  6 08:49:37 2097",
        ),
        b"asctime future",
    );
    r.header_is(&aj, b"old.example", b"sid=2");
    aj.now = 4_100_000_000; /* 2099-12 之后（2097-11-06 的绝对秒约 4.03e9） */
    r.header_is(&aj, b"old.example", b"");
    r.ok(
        "asctime with a zone token still parses",
        aj.store(
            b"old.example",
            b"/",
            b"sid=3; Path=/; Expires=Wed Nov  6 08:49:37 2097 GMT",
        ),
        b"asctime + GMT",
    );

    /* 27. 带尾点的绝对主机名（`example.com.`，RFC 3986 3.2.2 的根标签）是同一
     * 台主机：页面里写一次绝对名就把会话分成两份、其中一份一条 Cookie 都带不
     * 回去，登录看起来"点一下就掉了"。 */
    let mut tj = Jar::new();
    tj.store(b"example.com", b"/", b"sid=abs; Path=/");
    r.header_is(&tj, b"EXAMPLE.com.", b"sid=abs");
    tj.store(b"Example.COM.", b"/", b"sid=abs; Path=/");
    r.header_is(&tj, b"example.com", b"sid=abs");

    /* 28. 属性重复出现与坏值（RFC 6265 5.2.2 追加顺序 + 5.3 "last attribute"）。
     * 服务端和框架很常写成"默认值 + 覆盖值"两条同名属性，5.3 每一步读的都是
     * cookie-attribute-list 里**最后**一个；取第一个会把 `Path=/shop; Path=/`
     * 落成窄路径（该站点其余页面都收不到会话），把 `Expires=<过去>; Expires=
     * <将来>` 落成删除。`Max-Age` 的值不合语法时，5.2.2 只丢这一个属性，5.3
     * 的 otherwise 分支仍要回到 `Expires`——以前整条 `match` 落到 None 就不再
     * 看 Expires，删除指令变成一条进程内一直有效的会话 Cookie。 */
    let mut uj = Jar::new();
    uj.now = T;
    r.ok(
        "Max-Age=soon keeps the cookie but Expires still governs",
        !uj.store(
            b"h.test",
            b"/",
            b"sid=x; Path=/; Max-Age=soon; Expires=Thu, 01 Jan 1970 00:00:01 GMT",
        ),
        b"bad Max-Age with past Expires",
    );
    r.header_is(&uj, b"h.test", b"");
    r.ok(
        "Max-Age=+5 is not a number, Expires=2097 applies",
        uj.store(
            b"h.test",
            b"/",
            b"sid=y; Path=/; Max-Age=+5; Expires=Wed Nov  6 08:49:37 2097 GMT",
        ),
        b"bad Max-Age with future Expires",
    );
    uj.now = T + 60;
    r.header_is(&uj, b"h.test", b"sid=y");
    uj.now = 4_100_000_000;
    r.header_is(&uj, b"h.test", b"");

    let mut vj = Jar::new();
    vj.now = T;
    /* 两条 Path，后者覆盖前者：作用域是 "/"（不是 "/shop"）。 */
    vj.store(b"h.test", b"/", b"sid=1; Path=/shop; Path=/");
    r.header_is_at(&vj, b"h.test", b"/", b"sid=1");
    r.header_is_at(&vj, b"h.test", b"/other", b"sid=1");
    r.header_is_at(&vj, b"h.test", b"/shop/cart", b"sid=1");
    /* 反过来就是另一条 Cookie（Path 是身份的一部分），窄路径先发。 */
    vj.store(b"h.test", b"/", b"sid=2; Path=/; Path=/shop; Max-Age=60");
    r.header_is_at(&vj, b"h.test", b"/shop/cart", b"sid=2; sid=1");
    r.header_is_at(&vj, b"h.test", b"/", b"sid=1");

    vj.store(
        b"h.test",
        b"/",
        b"k=1; Path=/; Expires=Thu, 01 Jan 1970 00:00:01 GMT; Expires=Wed Nov  6 08:49:37 2097 GMT",
    );
    r.header_is_at(&vj, b"h.test", b"/", b"sid=1; k=1");

    println!("cookie: {} checks, {} failures", r.checks, r.fails);

    if r.fails != 0 {
        std::process::exit(1);
    }
}
