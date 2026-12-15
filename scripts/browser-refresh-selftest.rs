//! 宿主机用例：`<meta http-equiv=refresh>` / `Refresh:` 头解析
//! （`apps/src/html_redirect.rs`，浏览器用的同一份代码）。
//!
//! 这些断言锁住「PHP 的 200 + Refresh 跳转页」能真的跳走：延迟数字、`url=`
//! 的大小写与空格、单双引号、只有延迟没有目标、以及 meta 属性顺序颠倒。
//! 延迟非 0 的页面不跳（浏览器没有定时器，立刻跳会顶掉用户没读完的页）。
//!
//! 编译方式见 scripts/browser-refresh-selftest.sh。

#[path = "../apps/src/html_entity.rs"]
mod html_entity;
#[path = "../apps/src/html_redirect.rs"]
mod html_redirect;

use html_redirect::{meta_target, parse_refresh};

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

    fn refresh(&mut self, name: &str, value: &str, want: Option<(u32, &str)>) {
        let got = parse_refresh(value.as_bytes());
        let match_ok = match (got, want) {
            (Some((d, u)), Some((wd, wu))) => d == wd && u == wu.as_bytes(),
            (None, None) => true,
            _ => false,
        };
        let detail = format!(
            "输入 {:?} 得到 {:?}",
            value,
            got.map(|(d, u)| (d, String::from_utf8_lossy(u).into_owned()))
        );
        self.ok(name, match_ok, &detail);
    }

    fn meta(&mut self, name: &str, html: &str, want: Option<&str>) {
        let mut buf = [0u8; 256];
        let got = meta_target(html.as_bytes(), &mut buf).map(|n| &buf[..n]);
        let match_ok = match (got, want) {
            (Some(g), Some(w)) => g == w.as_bytes(),
            (None, None) => true,
            _ => false,
        };
        let detail = format!(
            "{:?} 得到 {:?}",
            html,
            got.map(|g| String::from_utf8_lossy(g).into_owned())
        );
        self.ok(name, match_ok, &detail);
    }
}

fn main() {
    let mut r = Runner::new();

    /* 1. 规范写法与常见变体。 */
    r.refresh("基本", "0; url=/next", Some((0, "/next")));
    r.refresh("大写 URL", "0;URL=/next", Some((0, "/next")));
    r.refresh("等号空格", "0; url = /a?b=1", Some((0, "/a?b=1")));
    r.refresh("带延迟", "5; url=/x", Some((5, "/x")));
    r.refresh("只有延迟", "3", Some((3, "")));
    r.refresh("小数秒", "0.5; url=/x", Some((1, "/x")));
    r.refresh("单引号", "0; url='/q'", Some((0, "/q")));
    r.refresh("双引号", "0; url=\"/q\"", Some((0, "/q")));
    r.refresh("分号结尾", "0;", Some((0, "")));
    r.refresh("前导空白", "  0 ; url=/lead", Some((0, "/lead")));
    r.refresh("尾随空白", "0; url=/trail   ", Some((0, "/trail")));

    /* 2. 不是 Refresh 值的输入必须拒收，而不是跳去一个空地址。 */
    r.refresh("没有延迟", "url=/x", None);
    r.refresh("空串", "", None);
    r.refresh("乱写", "abc", None);
    r.refresh("url 空", "0; url=", None);
    r.refresh("url 全空格", "0; url=   ", None);
    r.refresh("url 没有等号", "0; url /x", None);

    /* 3. meta refresh：属性顺序、大小写、引号都要认。 */
    r.meta(
        "标准 meta",
        "<html><head><meta http-equiv=\"refresh\" content=\"0; url=/next\"></head></html>",
        Some("/next"),
    );
    r.meta(
        "大写标签",
        "<HTML><HEAD><META HTTP-EQUIV=REFRESH CONTENT=\"0;URL=/up\"></HEAD>",
        Some("/up"),
    );
    r.meta(
        "属性倒序",
        "<meta content=\"0; url=/rev\" http-equiv=\"refresh\">",
        Some("/rev"),
    );
    r.meta(
        "单引号属性",
        "<meta http-equiv='refresh' content='0; url=page.php?id=7'>",
        Some("page.php?id=7"),
    );

    /* 4. 不该跳的：延迟非 0、只是 charset、名字不对。 */
    r.meta("延迟 3 不跳", "<meta http-equiv=\"refresh\" content=\"3; url=/later\">", None);
    r.meta("只有 charset", "<meta charset=\"utf-8\">", None);
    r.meta("name 不是 refresh", "<meta name=\"x\" content=\"0;url=/no\">", None);
    r.meta("空 url", "<meta http-equiv=\"refresh\" content=\"0; url=\">", None);

    /* 5. 前面有别的 meta、后面还有正文：只挑 refresh 那条。 */
    r.meta(
        "多个 meta",
        "<head><meta charset=gbk><meta name=keywords content=k>\
         <meta http-equiv=refresh content=\"0; url=/pick\"></head><body>hi</body>",
        Some("/pick"),
    );
    r.meta("没有 meta", "<html><body>plain</body></html>", None);
    r.meta("截断的标签", "<meta http-equiv=refresh content=\"0; url=/cut\"", None);

    /* 6. 属性值里的字符引用：`&amp;` 是 HTML 的转义，不是地址的一部分。
     *    PHP 的跳转页把带查询串的地址写进 content 时只能这么写，原样拿去
     *    请求就会多一个名叫 "amp;lang" 的参数（以前就是这样）。 */
    r.meta(
        "amp 解引用",
        "<meta http-equiv=\"refresh\" content=\"0; url=/p.php?id=3&amp;lang=zh\">",
        Some("/p.php?id=3&lang=zh"),
    );
    r.meta(
        "数字引用",
        "<meta http-equiv=\"refresh\" content=\"0; url=/s?next=1&#38;from=2\">",
        Some("/s?next=1&from=2"),
    );
    r.meta(
        "十六进制引用",
        "<meta http-equiv=\"refresh\" content=\"0; url=/s?a=1&#x26;b=2\">",
        Some("/s?a=1&b=2"),
    );
    r.meta(
        "单个 & 不猜",
        "<meta http-equiv=\"refresh\" content=\"0; url=/s?a=1&b=2\">",
        Some("/s?a=1&b=2"),
    );
    r.meta(
        "不是引用也不丢字符",
        "<meta http-equiv=\"refresh\" content=\"0; url=/s?x=AT&T\">",
        Some("/s?x=AT&T"),
    );
    /* 地址中间的折行是排版，不是地址的一部分。 */
    r.meta(
        "折行丢掉",
        "<meta http-equiv=\"refresh\" content=\"0; url=/long/\npath\u{9}x\">",
        Some("/long/pathx"),
    );

    println!("refresh: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}
