//! 宿主机用例：浏览器 Cookie 罐（`apps/src/cookie.rs`，浏览器用的同一份代码）。
//!
//! HEAD 版本没有 Cookie 罐（`Set-Cookie` 一概丢弃、请求里也从不带 `Cookie`），
//! 所以这些断言在旧代码上整篇不成立；在当前代码上它们锁住的是动态页能连起来
//! 的几个必要条件：同名覆盖、跨主机隔离、空值即删除、属性段不进值、
//! 罐满轮转不越界、输出缓冲不够时不写半条。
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

    fn header_is(&mut self, jar: &Jar, host: &[u8], want: &[u8]) {
        let mut buf = [0u8; 512];
        let n = jar.header(host, &mut buf);
        self.ok(&format!("header {:?}", core::str::from_utf8(host)), &buf[..n] == want, &buf[..n]);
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
    jar.store(b"10.0.2.2", b"PHPSESSID=deadbeef42; path=/; HttpOnly");
    r.header_is(&jar, b"10.0.2.2", b"PHPSESSID=deadbeef42");

    /* 2. 第二条不同名字的 Cookie 追加在后面，顺序稳定。 */
    jar.store(b"10.0.2.2", b"theme=dark; Path=/");
    r.header_is(&jar, b"10.0.2.2", b"PHPSESSID=deadbeef42; theme=dark");

    /* 3. 同名覆盖而不是新增一条（服务端刷新 session id 时就是这样）。 */
    jar.store(b"10.0.2.2", b"PHPSESSID=0123456789abcdef");
    r.header_is(&jar, b"10.0.2.2", b"PHPSESSID=0123456789abcdef; theme=dark");

    /* 4. 不同主机互不可见。 */
    r.header_is(&jar, b"example.com", b"");

    /* 5. 空值等于删除（退出会话）。 */
    jar.store(b"10.0.2.2", b"PHPSESSID=; expires=Thu, 01 Jan 1970 00:00:00 GMT");
    r.header_is(&jar, b"10.0.2.2", b"theme=dark");

    /* 6. 没有 '=' 的头值不是 Cookie（`Set-Cookie: deleted` 这类垃圾）。 */
    let before = {
        let mut b = [0u8; 64];
        jar.header(b"10.0.2.2", &mut b)
    };
    let changed = jar.store(b"10.0.2.2", b"novalue");
    r.ok("no '=' rejected", !changed && before == 10, b"novalue");
    r.header_is(&jar, b"10.0.2.2", b"theme=dark");

    /* 7. 名字/值两边的空白被裁掉，名字里的空格直接拒绝。 */
    jar.store(b"10.0.2.2", b"  lang = zh-CN ; path=/");
    r.header_is(&jar, b"10.0.2.2", b"lang=zh-CN; theme=dark");
    let bad = jar.store(b"10.0.2.2", b"bad name=1");
    r.ok("space in name rejected", !bad, b"bad name=1");

    /* 8. 值里的 CR/LF 不能进请求头（请求头注入）。 */
    let bad = jar.store(b"10.0.2.2", b"evil=a\r\nX-Injected: 1");
    r.ok("CRLF in value rejected", !bad, b"evil=...");
    r.header_is(&jar, b"10.0.2.2", b"lang=zh-CN; theme=dark");

    /* 9. 罐满：第 JAR_SLOTS+4 个主机挤掉最早的槽位，但不越界、不 panic。 */
    let mut full = Jar::new();
    for i in 0..(JAR_SLOTS + 4) {
        full.store(&host(i), &pair(i));
    }
    let last = JAR_SLOTS + 3;
    r.header_is(&full, &host(last), &pair(last));
    r.header_is(&full, &host(0), b"");

    /* 10. 超长值被截断到槽位能放下，不写出 PAIR_MAX，也不丢整条。 */
    let mut long = Jar::new();
    let mut set = Vec::new();
    set.extend_from_slice(b"big=");
    set.extend_from_slice(&[b'v'; PAIR_MAX * 2]);
    long.store(b"h", &set);
    let mut lb = [0u8; 256];
    let n = long.header(b"h", &mut lb);
    r.ok(
        "long value truncated to slot",
        n == PAIR_MAX - 1 && lb[..n].starts_with(b"big="),
        &lb[..n.min(32)],
    );

    /* 11. 输出缓冲装不下：一条都不写，缓冲尾部保持原样。 */
    let mut small = Jar::new();
    small.store(b"h", b"a=1234567890");
    small.store(b"h", b"b=1234567890");
    let mut tight = [0x77u8; 10];
    let n = small.header(b"h", &mut tight);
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
    cj.store(b"Example.COM", b"sid=abc");
    r.header_is(&cj, b"example.com", b"sid=abc");
    r.header_is(&cj, b"EXAMPLE.com", b"sid=abc");
    r.header_is(&cj, b"other.com", b"");

    /* 13. 换个大小写再发同一条 `Set-Cookie` 是覆盖同一个槽位，不是新占一个：
     * 否则同一个名字会在 `Cookie:` 头里出现两次，服务端读到的是旧值。 */
    cj.store(b"example.COM", b"sid=def");
    r.header_is(&cj, b"example.com", b"sid=def");

    /* 14. 大小写折叠只动字母：数字、点、连字符、下划线原样保留，IPv6 方括号
     * 也在（主机名不是 UTF-8）。 */
    let mut nj = Jar::new();
    nj.store(b"10.0.2.2", b"probe=1");
    r.header_is(&nj, b"10.0.2.2", b"probe=1");
    nj.store(b"my_host-A.test", b"k=v");
    r.header_is(&nj, b"MY_HOST-a.TEST", b"k=v");

    println!("cookie: {} checks, {} failures", r.checks, r.fails);

    if r.fails != 0 {
        std::process::exit(1);
    }
}
