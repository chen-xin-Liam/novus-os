//! 宿主机模糊用例（第二批入口）：拿畸形字节打浏览器里**还没被模糊过**的解析器。
//!
//! scripts/browser-parser-fuzz.rs 只覆盖字符集、断行、标签、实体、CSS 声明、
//! UA、颜色、对齐和解压。剩下这些同样直接吃网络字节、却一条模糊用例都没有：
//!
//!   - `cookie::Jar::store()` / `header()`：`Set-Cookie` 是服务器说什么就是什么的
//!     字节串，字段缺值、只有分号、`Expires` 里塞进超长日期都由对方决定；
//!   - `http_head`：状态行、`Location`、`Transfer-Encoding` 的取值；
//!   - `http_chunk::dechunk()`：chunk 大小行、扩展字段、截断正文；
//!   - `html_list`：`<ol start>`、`<li value>`、罗马/字母编号的边界；
//!   - `html_redirect`：`Refresh` 头与 `<meta http-equiv=refresh>`；
//!   - `html_css_color` / `html_rule`：颜色值与 CSS 规则行的切分；
//!   - `url`：scheme 补齐、host 拆分、相对解析、百分号与片段；
//!   - `tzfmt` / `openwith`：时区参数的数值解析与扩展名匹配。
//!
//! 判定标准只有一条：**不能 panic**。浏览器是独立进程，解析器里一次切片越界
//! 就是"打开某个页面内核里直接少一个进程"，用户拿到的是空白窗口而不是错误页。
//!
//! 用法：
//!   rustc -O --edition 2021 scripts/browser-input-fuzz.rs -o /tmp/bif
//!   FUZZ_ROUNDS=20000 /tmp/bif
//! 退出码 0 = 没有 panic；1 = 至少一处 panic（已打印复现输入）。

#[path = "../apps/src/html_entity.rs"]
mod html_entity;
#[path = "../apps/src/html_color.rs"]
mod html_color;
#[path = "../apps/src/url.rs"]
mod url;
#[path = "../apps/src/cookie.rs"]
mod cookie;
#[path = "../apps/src/http_head.rs"]
mod http_head;
#[path = "../apps/src/http_chunk.rs"]
mod http_chunk;
#[path = "../apps/src/html_list.rs"]
mod html_list;
#[path = "../apps/src/html_redirect.rs"]
mod html_redirect;
#[path = "../apps/src/html_css_color.rs"]
mod html_css_color;
#[path = "../apps/src/html_rule.rs"]
mod html_rule;
#[path = "../apps/src/tzfmt.rs"]
mod tzfmt;
#[path = "../apps/src/openwith.rs"]
mod openwith;

use std::panic;

struct Rng(u64);

impl Rng {
    fn next(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        self.0 = x;
        x.wrapping_mul(0x2545F4914F6CDD1D)
    }
    fn below(&mut self, n: u64) -> u64 {
        if n == 0 {
            0
        } else {
            self.next() % n
        }
    }
}

/// 真实响应里出现过的形状。随机字节几乎都在第一个字节就被拒，先变异这些
/// 才走得到解析器深处。
const SEEDS: &[&str] = &[
    "a=b; Path=/; Expires=Wed, 21 Oct 2026 07:28:00 GMT; Max-Age=60; Secure; HttpOnly",
    "session=abc123; Domain=.example.com; Path=/x/y; SameSite=Lax",
    "x=; Path=; Expires=; Max-Age=",
    "HTTP/1.1 302 Found\r\nLocation: /next?a=1#f\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.0 200 OK\nTransfer-Encoding: chunked\n\n4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n",
    "HTTP/1.1 103 Early Hints\r\nLink: </a.css>; rel=preload\r\n\r\nHTTP/1.1 200 OK\r\n\r\nx",
    "<ol start=\"5\"><li value=\"7\">七</li><li>八</li></ol>",
    "<ul><li><ul><li>嵌套</li></ul></li></ul>",
    "<meta http-equiv=\"refresh\" content=\"3; url=/next\">",
    "3; URL='/a b/c?d=e#f'",
    "rgb(1,2,3) rgba(255,0,0,0.5) #fff #aabbcc hsl(120, 50%, 50%)",
    ".a > b, #id.cls:hover { color: red; }",
    "https://example.com:8080/a/b?q=1#f",
    "//host/path",
    "http:\\\\host\\path",
    "例子.测试/x?q=中文",
    "+08:00",
];

fn rand_bytes(rng: &mut Rng, cap: usize) -> Vec<u8> {
    let n = rng.below(cap as u64) as usize;
    let mut v = Vec::with_capacity(n);
    for _ in 0..n {
        v.push(rng.below(256) as u8);
    }
    v
}

fn mutate(rng: &mut Rng, seed: &[u8]) -> Vec<u8> {
    let mut v = seed.to_vec();
    let edits = rng.below(6) + 1;
    for _ in 0..edits {
        match rng.below(5) {
            0 if !v.is_empty() => {
                let at = rng.below(v.len() as u64) as usize;
                v.remove(at);
            }
            1 => {
                let at = rng.below(v.len() as u64 + 1) as usize;
                let b = match rng.below(8) {
                    0 => b';',
                    1 => b'=',
                    2 => b'\r',
                    3 => b'\n',
                    4 => b'\0',
                    5 => 0x81,
                    6 => b'%',
                    _ => b'.',
                };
                v.insert(at, b);
            }
            2 if !v.is_empty() => {
                let at = rng.below(v.len() as u64) as usize;
                v[at] = rng.below(256) as u8;
            }
            3 if !v.is_empty() => {
                /* 重复一段：长字段、长列表、长 set-cookie 的值 */
                let at = rng.below(v.len() as u64) as usize;
                let take = (rng.below(16) + 1) as usize;
                let end = (at + take).min(v.len());
                let piece: Vec<u8> = v[at..end].to_vec();
                let at2 = rng.below(v.len() as u64 + 1) as usize;
                for (k, b) in piece.into_iter().enumerate() {
                    v.insert((at2 + k).min(v.len()), b);
                }
            }
            _ => {
                if !v.is_empty() {
                    let cut = rng.below(v.len() as u64 + 1) as usize;
                    v.truncate(cut);
                }
            }
        }
    }
    v
}

fn main() {
    let rounds: u64 = std::env::var("FUZZ_ROUNDS")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or(20_000);
    panic::set_hook(Box::new(|_| {}));

    let mut rng = Rng(0x9E3779B97F4A7C15);
    let mut fails = 0u32;
    let mut out = String::new();

    macro_rules! guard {
        ($name:expr, $i:expr, $bytes:expr, $body:expr) => {{
            let r = panic::catch_unwind(panic::AssertUnwindSafe(|| $body));
            if r.is_err() {
                fails += 1;
                out.push_str(&format!("PANIC {} round={} input={:?}\n", $name, $i, $bytes));
            }
        }};
    }

    for i in 0..rounds {
        let bytes: Vec<u8> = if rng.below(3) != 0 {
            let seed = SEEDS[rng.below(SEEDS.len() as u64) as usize];
            mutate(&mut rng, seed.as_bytes())
        } else {
            rand_bytes(&mut rng, 300)
        };
        let src = bytes.as_slice();
        let s = String::from_utf8_lossy(src).to_string();
        let sref = s.as_str();

        guard!("cookie::store", i, bytes, {
            let mut jar = cookie::Jar::new();
            /* host 也吃畸形字节：`Set-Cookie` 的 domain/path 匹配全靠它。 */
            let host = &src[..src.len().min(48)];
            let path = &src[src.len().min(48)..src.len().min(96)];
            for at in 0..src.len().min(3) {
                let _ = jar.store(host, path, &src[at..]);
            }
            let _ = jar.store(b"example.com", b"/", src);
            let mut hdr = [0u8; 512];
            let _ = jar.header(b"example.com", b"/", &mut hdr);
            let _ = jar.header(host, path, &mut hdr);
            let _ = jar.prune();
        });
        guard!("cookie::epoch", i, bytes, {
            for k in 0..4u8 {
                let _ = cookie::epoch_from_civil(
                    (k as i64) * 9999 - 400,
                    ((i % 20) as i64) - 5,
                    ((i % 40) as i64) - 8,
                    ((i % 30) as i64) - 3,
                    ((i % 80) as i64) - 10,
                    ((i % 70) as i64) - 5,
                );
            }
        });
        guard!("http_head", i, bytes, {
            let _ = http_head::head_end(src);
            let _ = http_head::response_head(src);
            let _ = http_head::split(src);
            let _ = http_head::value(src, b"location:");
            let _ = http_head::value(src, b"");
            let _ = http_head::redirect(src);
        });
        guard!("http_chunk::dechunk", i, bytes, {
            let mut buf = src.to_vec();
            let n = buf.len();
            let _ = http_chunk::dechunk(&mut buf, 0, n);
            if n > 1 {
                let _ = http_chunk::dechunk(&mut buf, n / 2, n / 2);
            }
        });
        guard!("html_list", i, bytes, {
            let mut lists = html_list::Lists::new();
            let mut out = [0u8; 32];
            let attrs = &src[..src.len().min(64)];
            /* 真标签配畸形属性：只有标签真的被认出来，`attr_num`、`style_of`、
             * 罗马/字母编号这些深处才会被执行。 */
            let names: [&[u8]; 4] = [b"ul", b"ol", b"li", b"UL"];
            for r in 0..4usize {
                lists.tag_attrs(names[r], false, attrs);
                lists.item(attrs);
                let _ = lists.marker(&mut out);
                lists.tag_attrs(names[r], true, attrs);
                let _ = lists.marker(&mut out);
            }
            /* 属性型 `<ol start>`：把变异字节塞进属性值里。 */
            let mut tag = Vec::new();
            tag.extend_from_slice(b"<ol start=\"");
            tag.extend_from_slice(attrs);
            tag.extend_from_slice(b"\" type=\"");
            tag.extend_from_slice(attrs);
            tag.extend_from_slice(b"\">");
            lists.tag_attrs(b"ol", false, &tag);
            for _ in 0..8 {
                lists.item(&tag);
                let _ = lists.marker(&mut out);
            }
            /* 很深的嵌套：缩进与记号必须放得下 */
            for _ in 0..12 {
                lists.tag_attrs(b"ol", false, attrs);
            }
            let _ = lists.marker(&mut out);
            let mut huge = [0u8; 64];
            let _ = lists.marker(&mut huge);
            let _ = html_list::hang_len(src);
            let _ = html_list::hang_len(b"a. text");
        });
        guard!("html_redirect", i, bytes, {
            let _ = html_redirect::parse_refresh(src);
            let mut o = [0u8; url::URL_MAX];
            let _ = html_redirect::meta_target(src, &mut o);
        });
        guard!("html_css_color", i, bytes, {
            let c = html_css_color::parse(src);
            if let Some(v) = c {
                let _ = html_css_color::is_light(v);
            }
            let _ = html_css_color::eq_ci(src, src);
            let _ = html_css_color::eq_ci(b"", src);
        });
        guard!("html_rule::rule_len", i, bytes, {
            for at in 0..src.len().min(24) {
                let _ = html_rule::rule_len(&src[at..]);
            }
        });
        guard!("url", i, bytes, {
            let _ = url::strip_scheme(sref);
            let _ = url::scheme_of(sref);
            let _ = url::split_url(sref);
            let _ = url::looks_like_address(src);
            let _ = url::about_page(sref);
            let _ = url::strip_frag(sref);
            let _ = url::fragment(sref);
            let _ = url::same_document(sref, sref);
            let _ = url::frag_matches(sref, sref);
            let mut b1 = [0u8; url::URL_MAX];
            let n = src.len().min(url::URL_MAX);
            b1[..n].copy_from_slice(&src[..n]);
            let (_n2, _kind) = url::ensure_scheme(&mut b1, n);
            let mut b2 = [0u8; url::URL_MAX];
            let n3 = src.len().min(url::URL_MAX);
            b2[..n3].copy_from_slice(&src[..n3]);
            let n4 = url::norm_url(&mut b2, n3);
            let _ = url::trim_url_space(&mut b2, n4);
            let _ = url::ascii_url(&mut b2, n4);
            let mut o = [0u8; url::URL_MAX];
            let _ = url::ascii_host(sref, &mut o);
            let _ = url::search_url(src, &mut o);
            let _ = url::href_attr(src, &mut o);
            let _ = url::find_href(src, &mut o);
            let _ = url::resolve_url("http://example.com/a/b", sref, &mut o);
            let _ = url::resolve_url(sref, sref, &mut o);
            let _ = url::concat_url(sref, sref, sref, &mut o);
        });
        guard!("tzfmt", i, bytes, {
            let _ = tzfmt::parse_hours(src);
            let mut o = [0u8; 16];
            let _ = tzfmt::format_hours((i as i64) * 7 - 1000, &mut o);
            let _ = tzfmt::format_hours(i64::MIN, &mut o);
            let _ = tzfmt::format_hours(i64::MAX, &mut o);
        });
        guard!("openwith", i, bytes, {
            let _ = openwith::ext_is(sref, "exe");
            let _ = openwith::is_exe(sref);
            let _ = openwith::app_for(sref);
            let mut o = [0u8; openwith::SLOT_PATH_MAX];
            let _ = openwith::slot_path(sref, &mut o);
        });

        if fails > 6 {
            out.push_str("... stopping after 6 panics\n");
            print!("{}", out);
            std::process::exit(1);
        }
    }

    print!("{}", out);
    if fails == 0 {
        println!("browser-input-fuzz: {} rounds, no panic", rounds);
    } else {
        println!("browser-input-fuzz: {} panics in {} rounds", fails, rounds);
        std::process::exit(1);
    }
}
