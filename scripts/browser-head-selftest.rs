//! 宿主机用例：HTTP 响应头分帧与字段读取（`apps/src/http_head.rs`，浏览器用的同一份代码）。
//!
//! 以前这三件事在浏览器里各写了一遍 `find(raw, b"\r\n\r\n")`，而且一条用例
//! 都没有：`Location:` 的冒号判定曾经整段读不到（页面停在 302 的残页上），
//! 是靠真访问一个会跳转的站点才发现的。这里把分帧收成一份并锁住：
//!
//!   * 头结束符接受 `CRLF CRLF`，也接受 RFC 9112 §2.2 允许收方接受的 `LF LF`
//!     （只发 LF 的 CGI/嵌入式服务器以前整条被判成「响应不是 HTTP」）；
//!   * 正文偏移必须落在空行之后，正文里再出现 `\r\n\r\n` 不能影响分帧；
//!   * 状态码取自状态行，缺原因短语、字段名大小写、值两侧空白都要对；
//!   * `chunked` 只认 `Transfer-Encoding` 那一行，不能被别的头里出现的
//!     同一个词骗到。
//!
//! 编译方式见 scripts/browser-head-selftest.sh。

#[path = "../apps/src/http_head.rs"]
mod http_head;

#[path = "../apps/src/charset.rs"]
mod charset;

use http_head::{head_end, redirect, split, value};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn ok(&mut self, name: &str, cond: bool, detail: &str) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("FAIL {name}: {detail}");
        }
    }

    fn split(&mut self, name: &str, raw: &[u8], want: Option<(i32, &[u8], bool)>) {
        let got = split(raw);
        let match_ok = match (got, want) {
            (Some((c, at, ch)), Some((wc, wbody, wch))) => {
                c == wc && ch == wch && raw[at..] == *wbody
            }
            (None, None) => true,
            _ => false,
        };
        let detail = format!(
            "{:?} 得到 {:?}",
            String::from_utf8_lossy(raw).into_owned(),
            got.map(|(c, at, ch)| (c, String::from_utf8_lossy(&raw[at..]).into_owned(), ch))
        );
        self.ok(name, match_ok, &detail);
    }

    fn value(&mut self, name: &str, raw: &[u8], field: &str, want: Option<&str>) {        let got = value(raw, field.as_bytes());
        let match_ok = match (got, want) {
            (Some(g), Some(w)) => g == w.as_bytes(),
            (None, None) => true,
            _ => false,
        };
        let detail = format!(
            "{} 取 {:?} 得到 {:?}",
            String::from_utf8_lossy(raw).into_owned(),
            field,
            got.map(|g| String::from_utf8_lossy(g).into_owned())
        );
        self.ok(name, match_ok, &detail);
    }

    fn redirect(&mut self, name: &str, raw: &[u8], want: Option<(i32, &str)>) {
        let got = redirect(raw);
        let match_ok = match (got, want) {
            (Some((c, l)), Some((wc, wl))) => c == wc && l == wl.as_bytes(),
            (None, None) => true,
            _ => false,
        };
        let detail = format!(
            "{} 得到 {:?}",
            String::from_utf8_lossy(raw).into_owned(),
            got.map(|(c, l)| (c, String::from_utf8_lossy(l).into_owned()))
        );
        self.ok(name, match_ok, &detail);
    }
}

const CRLF_OK: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 5\r\n\r\nhello";

fn main() {
    let mut r = Runner::new();

    /* 1. 每个真实服务器都发的 CRLF 头。 */
    r.split("CRLF 基本", CRLF_OK, Some((200, b"hello", false)));
    r.split(
        "CRLF 无正文",
        b"HTTP/1.1 204 No Content\r\nServer: x\r\n\r\n",
        Some((204, b"", false)),
    );
    r.split(
        "CRLF 无原因短语",
        b"HTTP/1.1 200\r\n\r\nbody",
        Some((200, b"body", false)),
    );
    r.split(
        "HTTP/1.0",
        b"HTTP/1.0 301 Moved\r\nLocation: /n\r\n\r\n",
        Some((301, b"", false)),
    );

    /* 2. 只发 LF 的响应：旧实现（只找 \r\n\r\n）在这里返回 None，页面变成
     *    「响应不是 HTTP」。RFC 9112 §2.2 允许收方接受单个 LF。 */
    r.split(
        "LF 基本",
        b"HTTP/1.0 200 OK\nContent-Type: text/html\n\nhello",
        Some((200, b"hello", false)),
    );
    r.split(
        "LF 无正文",
        b"HTTP/1.1 204 No Content\n\n",
        Some((204, b"", false)),
    );
    r.split(
        "LF 混合（头行 CRLF、结束符 LF LF）",
        b"HTTP/1.1 200 OK\r\nA: 1\n\nbody",
        Some((200, b"body", false)),
    );
    r.split(
        "只有状态行 + LF",
        b"HTTP/1.1 200 OK\n\nx",
        Some((200, b"x", false)),
    );

    /* 3. 正文里再出现 CRLFCRLF 不影响分帧：正文偏移只看第一个空行。 */
    r.split(
        "正文里含空行",
        b"HTTP/1.1 200 OK\r\n\r\na\r\n\r\nb",
        Some((200, b"a\r\n\r\nb", false)),
    );

    /* 4. 说明不是 HTTP 的输入必须拒收，而不是当成一页怪字节渲染。 */
    r.split("没有空行", b"HTTP/1.1 200 OK\r\nA: 1", None);
    r.split("不是 HTTP", b"SSH-2.0-OpenSSH_9.0\r\n\r\n", None);
    r.split("纯正文", b"hello world", None);
    r.split("空输入", b"", None);
    r.split("两字节", b"\r\n", None);

    /* 5. 状态码必须是三位数字。 */
    r.split("两位状态码", b"HTTP/1.1 40 Oops\r\n\r\n", None);
    r.split("四位状态码", b"HTTP/1.1 1000 Weird\r\n\r\n", None);
    r.split("没有状态码", b"HTTP/1.1 OK\r\n\r\n", None);

    /* 6. 字段取值：大小写不敏感、裁掉两侧空白（含行尾 CR）、名字带冒号。 */
    r.value("取值基本", CRLF_OK, "content-type:", Some("text/html"));
    r.value("取值大小写", CRLF_OK, "CONTENT-LENGTH:", Some("5"));
    r.value(
        "取值两侧空白",
        b"HTTP/1.1 200 OK\r\nLocation:   /next  \t\r\n\r\n",
        "location:",
        Some("/next"),
    );
    r.value(
        "取值 LF 头",
        b"HTTP/1.0 302 Found\nlocation: /lf\n\n",
        "location:",
        Some("/lf"),
    );
    r.value(
        "同名头只取第一条",
        b"HTTP/1.1 200 OK\r\nX-A: 1\r\nX-A: 2\r\n\r\n",
        "x-a:",
        Some("1"),
    );
    r.value("没有该字段", CRLF_OK, "location:", None);
    r.value("空值", b"HTTP/1.1 200 OK\r\nX-Empty:\r\n\r\n", "x-empty:", Some(""));
    r.value(
        "名字前缀不是同一个字段",
        b"HTTP/1.1 200 OK\r\nX-Content-Type-Options: nosniff\r\n\r\n",
        "content-type:",
        None,
    );
    r.value("不是 HTTP 时取值", b"nothing here", "location:", None);

    /* 7. chunked 判定。 */
    r.split(
        "chunked 小写",
        b"HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n4\r\nWiki\r\n0\r\n\r\n",
        Some((200, b"4\r\nWiki\r\n0\r\n\r\n", true)),
    );
    r.split(
        "chunked 大写、带参数",
        b"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, Chunked\r\n\r\n",
        Some((200, b"", true)),
    );
    r.split(
        "别的头里出现 chunked",
        b"HTTP/1.1 200 OK\r\nX-Note: chunked\r\n\r\nbody",
        Some((200, b"body", false)),
    );
    r.split(
        "LF 头里 chunked",
        b"HTTP/1.0 200 OK\ntransfer-encoding: chunked\n\n3\r\nabc\r\n0\r\n\r\n",
        Some((200, b"3\r\nabc\r\n0\r\n\r\n", true)),
    );

    /* 8. head_end 只交回头本身：不含结束符，也不含它前面的 CR。 */
    let (h, b) = head_end(CRLF_OK).unwrap();
    r.ok(
        "head_end 切在最后一个头的行尾",
        &CRLF_OK[..h] == b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 5"
            && b == h + 4,
        &format!("head_end={h} body_at={b}"),
    );
    r.ok(
        "head_end 不含行尾 CR",
        CRLF_OK[h - 1] != b'\r',
        &format!("head_end 前一个字节 {:?}", CRLF_OK[h - 1] as char),
    );
    let (h2, b2) = head_end(b"HTTP/1.0 200 OK\nA: 1\n\nbody").unwrap();
    r.ok(
        "LF 头 head_end",
        &b"HTTP/1.0 200 OK\nA: 1"[..] == &b"HTTP/1.0 200 OK\nA: 1\n\nbody"[..h2] && b2 == h2 + 2,
        &format!("head_end={h2} body_at={b2}"),
    );

    /* 9. GB2312 判定只该看头：整条响应当「头」交给 declared() 时，正文可见
     *    文字里提到的 charset=utf-8 会先被扫到，于是同一个 GB 页不再转码
     *    （旧行为）。只看头时正文里的说法不参与判定，meta gb2312 生效。 */
    let mut body_gbk: Vec<u8> = Vec::new();
    body_gbk.extend_from_slice(
        "<html><body><p>charset=utf-8 要写在头里</p><meta charset=gb2312>".as_bytes(),
    );
    body_gbk.extend_from_slice(&[0xC4u8, 0xE3]); /* GB2312 的「你」 */
    let mut whole: Vec<u8> = Vec::new();
    whole.extend_from_slice(b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");
    whole.extend_from_slice(&body_gbk);
    let (hw, _) = head_end(&whole).unwrap();
    r.ok(
        "GB 页：只看头时按 meta 判定为 GB",
        charset::declared(&whole[..hw], &body_gbk),
        "头里没有 charset，正文 meta=gb2312 应当生效",
    );
    r.ok(
        "GB 页：整条响应当头时被正文里的字样带偏（旧行为）",
        !charset::declared(&whole, &body_gbk),
        "旧调用把整条响应当 head，正文里的 charset=utf-8 先命中",
    );
    let mut utf8_body: Vec<u8> = Vec::new();
    utf8_body.extend_from_slice(b"<meta charset=gb2312>");
    utf8_body.extend_from_slice("这是 UTF-8 正文".as_bytes());
    let mut whole2: Vec<u8> = Vec::new();
    whole2.extend_from_slice(b"HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n");
    whole2.extend_from_slice(&utf8_body);
    let (hw2, _) = head_end(&whole2).unwrap();
    r.ok(
        "头里写明 utf-8 时 meta 不能推翻它",
        !charset::declared(&whole2[..hw2], &utf8_body),
        "Content-Type 的 charset 优先于正文 meta",
    );

    /* 10. 子资源（样式表 / 脚本）的 3xx：文档加载器一直跟着 Location 走，
     *     但样式表加载器在第一个非 200 上就放弃了——跳转残页
     *     （"Moved Permanently"）被当 CSS 解析，于是经 CDN 或 http→https
     *     前置转发的站点整页没有样式，状态栏还写着加载成功。`redirect()` 是
     *     「这条响应能不能跟着 Location 走」的唯一判定，两个加载器共用。 */
    r.redirect(
        "302 + Location",
        b"HTTP/1.1 302 Found\r\nLocation: /real.css\r\n\r\n",
        Some((302, "/real.css")),
    );
    r.redirect(
        "301 字段名小写 + 相对目标",
        b"HTTP/1.1 301 Moved\r\nlocation: real.css\r\n\r\n",
        Some((301, "real.css")),
    );
    r.redirect(
        "303 See Other",
        b"HTTP/1.1 303 See Other\r\nLocation: /x\r\n\r\n",
        Some((303, "/x")),
    );
    r.redirect(
        "307 跳到别的站",
        b"HTTP/1.1 307 Temporary Redirect\r\nLocation: https://cdn.example/s.css\r\n\r\n",
        Some((307, "https://cdn.example/s.css")),
    );
    r.redirect(
        "308 Permanent Redirect",
        b"HTTP/1.1 308 Permanent Redirect\r\nLocation: /p.css\r\n\r\n",
        Some((308, "/p.css")),
    );
    r.redirect(
        "只发 LF 的 302",
        b"HTTP/1.0 302 Found\nLocation: /a.css\n\n",
        Some((302, "/a.css")),
    );
    r.redirect(
        "Location 值两侧空白被裁",
        b"HTTP/1.1 302 Found\r\nLocation:   /spaced.css  \r\n\r\n",
        Some((302, "/spaced.css")),
    );
    /* 不能跟着走的：200 是正文本身；304 没有正文也没有目标；300 让客户端
     * 自己从正文里挑；302 没写 Location 就是没有目标。跟着它们只会把同一个
     * 地址再请求一遍，或者抓到服务器没指名的东西。 */
    r.redirect("200 不是重定向", CRLF_OK, None);
    r.redirect("304 无目标", b"HTTP/1.1 304 Not Modified\r\n\r\n", None);
    r.redirect(
        "300 多目标不跟",
        b"HTTP/1.1 300 Multiple Choices\r\nLocation: /a\r\n\r\n",
        None,
    );
    r.redirect("302 没有 Location", b"HTTP/1.1 302 Found\r\n\r\n", None);
    r.redirect(
        "302 空 Location",
        b"HTTP/1.1 302 Found\r\nLocation: \r\n\r\n",
        None,
    );
    /* 文档加载器过去不看这张表，自己再判一次 `300 <= c < 400`：于是带
     * `Location` 的 304（缓存重新验证，浏览器没有缓存可复用）、305（已废弃的
     * Use Proxy）和任何非标准 3xx 都被当成「去这儿取正文」，把用户送到服务器
     * 从未指名的地址。表里这几种不跟，文档路径跟着表走。 */
    r.redirect(
        "304 带 Location 也不跟",
        b"HTTP/1.1 304 Not Modified\r\nLocation: /cached.html\r\n\r\n",
        None,
    );
    r.redirect(
        "305 Use Proxy 不跟",
        b"HTTP/1.1 305 Use Proxy\r\nLocation: http://proxy.example/\r\n\r\n",
        None,
    );
    r.redirect(
        "非标准 309 不跟",
        b"HTTP/1.1 309 Nope\r\nLocation: /x\r\n\r\n",
        None,
    );
    r.redirect(
        "301 空 Location 不跟",
        b"HTTP/1.1 301 Moved\r\nLocation:\r\n\r\n",
        None,
    );

    /* 9. 1xx 中间响应（`103 Early Hints`、`100 Continue`、`102 Processing`）
     *    必须跳过，最终响应才是有答案的那一条。
     *
     *    以前的 `split()` 只看第一个头块：CDN 或反代先发一条
     *    `103 Early Hints`（Cloudflare 对几乎所有 HTML 页面都发），浏览器就把
     *    103 当成响应，把真正的 `200` 状态行和它的头当成正文渲染，页面变成
     *    一堆 `HTTP/1.1 200 OK` 和 `Link:` 行。`101 Switching Protocols` 是
     *    终态（连接交给别的协议），不能跳过。 */
    r.split(
        "103 + 200",
        b"HTTP/1.1 103 Early Hints\r\nLink: </s.css>; rel=preload\r\n\r\nHTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\nhello",
        Some((200, b"hello", false)),
    );
    r.split(
        "100 + 200",
        b"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n\r\nok",
        Some((200, b"ok", false)),
    );
    r.split(
        "102 + 200",
        b"HTTP/1.1 102 Processing\r\n\r\nHTTP/1.1 200 OK\r\n\r\nok",
        Some((200, b"ok", false)),
    );
    r.split(
        "两条 103 + 200",
        b"HTTP/1.1 103 Early Hints\r\nLink: </a.css>\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </b.css>\r\n\r\nHTTP/1.1 200 OK\r\n\r\nboth",
        Some((200, b"both", false)),
    );
    r.split(
        "103 + chunked 200",
        b"HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
        Some((200, b"5\r\nhello\r\n0\r\n\r\n", true)),
    );
    r.split(
        "101 是终态",
        b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n",
        Some((101, b"", false)),
    );
    r.split(
        "只有 103",
        b"HTTP/1.1 103 Early Hints\r\nLink: </s.css>\r\n\r\n",
        None,
    );
    r.split(
        "103 之后不是 HTTP",
        b"HTTP/1.1 103 Early Hints\r\n\r\nSSH-2.0-OpenSSH_9.0\r\n\r\n",
        None,
    );
    r.value(
        "103 之后的 Location",
        b"HTTP/1.1 103 Early Hints\r\nLocation: /wrong\r\n\r\nHTTP/1.1 302 Found\r\nLocation: /right\r\n\r\n",
        "location:",
        Some("/right"),
    );
    r.value(
        "103 之后的 Content-Type",
        b"HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Type: text/html; charset=gbk\r\n\r\nx",
        "content-type:",
        Some("text/html; charset=gbk"),
    );
    r.redirect(
        "103 + 302 跟着 302",
        b"HTTP/1.1 103 Early Hints\r\nLink: </s.css>\r\n\r\nHTTP/1.1 302 Found\r\nLocation: /next\r\n\r\n",
        Some((302, "/next")),
    );

    println!("http-head: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
