//! 宿主机用例：相对地址解析的对照表（RFC 3986 §5）。
//!
//! 表在 `scripts/browser-url-cases.tsv`，期望列由 `scripts/browser-url-oracle.py`
//! 用 Python 的 `urllib.parse.urljoin` 现算，覆盖 17 个基地址 × 73 个引用
//! 形状（含 RFC 3986 §5.4.1/§5.4.2 的全部正常与异常示例）。
//!
//! 编译方式见 `scripts/browser-url-oracle-selftest.sh`。

#[path = "../apps/src/html_entity.rs"]
mod html_entity;

#[path = "../apps/src/url.rs"]
mod url;

use url::{ascii_url, ensure_scheme, looks_like_address, resolve_url, URL_MAX};

fn main() {
    let mut checks = 0u32;
    let mut fails = 0u32;

    for line in include_str!("browser-url-cases.tsv").lines() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let mut it = line.split('\t');
        let (base, rf, want) = match (it.next(), it.next(), it.next()) {
            (Some(a), Some(b), Some(c)) => (a, b, c),
            _ => {
                println!("BAD ROW: {}", line);
                fails += 1;
                continue;
            }
        };
        let mut buf = [0u8; URL_MAX];
        let got = resolve_url(base, rf, &mut buf)
            .map(|n| String::from_utf8_lossy(&buf[..n]).into_owned());
        checks += 1;
        if got.as_deref() != Some(want) {
            fails += 1;
            println!(
                "FAIL resolve({:?}, {:?}) = {:?}, want {:?}",
                base, rf, got, want
            );
        }
    }

    // 这两条不是 urljoin 能表达的：本浏览器只取 http(s)，别的 scheme 必须拒绝，
    // 而不是像 urljoin 那样原样透传。
    let mut buf = [0u8; URL_MAX];
    checks += 2;
    if resolve_url("http://a/b", "mailto:x@y", &mut buf).is_some() {
        fails += 1;
        println!("FAIL mailto: must be refused, not resolved");
    }
    if resolve_url("http://a/b", "javascript:void(0)", &mut buf).is_some() {
        fails += 1;
        println!("FAIL javascript: must be refused, not resolved");
    }

    // ---- 与 urljoin 故意不同的几处 ---------------------------------------
    // 这些形状没有进对照表（oracle 会跳过它们），因为它们各有明确的设计决定，
    // 逐条把当前结论钉住：改动其中任何一条都要先改这里的期望值。
    let deviating = [
        // RFC 3986 5.2.4 不折叠空段；urljoin 会。
        ("http://a/b/c/d;p?q", "a//b", "http://a/b/c/a//b"),
        ("http://a/b/c/d;p?q", "..//x", "http://a/b//x"),
        // 反斜杠是 special scheme 的分隔符（WHATWG）。
        ("http://a/b/c/d;p?q", "\\x.html", "http://a/x.html"),
        ("http://a/b/c/d;p?q", "a\\b.html", "http://a/b/c/a/b.html"),
        // 只有 authority 没有路径时，查询串挂在补出来的 "/" 上。
        ("http://a", "?y", "http://a/?y"),
        // 基地址自己的点段也折叠。
        ("http://a:81/x/../y/", "#s", "http://a:81/y/#s"),
        // scheme 大小写保持用户输入（split_url 比较时不区分）。
        ("http://a/b/c/d;p?q", "HTTP://other.example/Y", "HTTP://other.example/Y"),
        // 片段不属于要取的内容：基地址的片段不跟着走。
        ("http://a/b/c/d;p?q#frag", "", "http://a/b/c/d;p?q"),
    ];
    for (base, rf, want) in deviating {
        let mut b = [0u8; URL_MAX];
        let got = resolve_url(base, rf, &mut b)
            .map(|n| String::from_utf8_lossy(&b[..n]).into_owned());
        checks += 1;
        if got.as_deref() != Some(want) {
            fails += 1;
            println!(
                "FAIL deviation resolve({:?}, {:?}) = {:?}, want {:?}",
                base, rf, got, want
            );
        }
    }

    // ---- 非 ASCII（IDN）主机名 -------------------------------------------
    // 地址栏把「地址还是搜索词」分开判定的那一层，urljoin 管不到：一个中文域名
    // 以前落在 ASCII TLD 规则之外，整条地址被送去搜索引擎，于是浏览器明明会用
    // punycode 发请求，却永远没有机会发。这里逐条验证「判定 → 补 scheme →
    // punycode」整条链。
    let idn = [
        ("例子.中国", "http://xn--fsqu00a.xn--fiqs8s"),
        ("www.例子.中国", "http://www.xn--fsqu00a.xn--fiqs8s"),
        ("ünicode.de", "http://xn--nicode-2ya.de"),
        ("例子.中国/路径", "http://xn--fsqu00a.xn--fiqs8s/路径"),
    ];
    for (typed, want) in idn {
        checks += 1;
        if !looks_like_address(typed.as_bytes()) {
            fails += 1;
            println!("FAIL IDN {:?} is not recognised as an address", typed);
            continue;
        }
        let mut b = [0u8; URL_MAX];
        b[..typed.len()].copy_from_slice(typed.as_bytes());
        let (n, _kind) = ensure_scheme(&mut b, typed.len());
        let got = match ascii_url(&mut b, n) {
            Some(k) => String::from_utf8_lossy(&b[..k]).into_owned(),
            None => "<not encodable>".to_string(),
        };
        checks += 1;
        if got != want {
            fails += 1;
            println!("FAIL IDN {:?} -> {:?}, want {:?}", typed, got, want);
        }
    }
    // 没有点的词、带空格的词组仍然必须是搜索词：这是把它们当地址的边界。
    for phrase in ["怎样修电脑", "维基 百科", "example"] {
        checks += 1;
        if looks_like_address(phrase.as_bytes()) {
            fails += 1;
            println!("FAIL phrase {:?} must stay a search", phrase);
        }
    }

    println!("browser-url-oracle-selftest: {} cases, {} failures", checks, fails);
    if fails != 0 {
        std::process::exit(1);
    }
}
