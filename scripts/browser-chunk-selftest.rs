//! 宿主机用例：`Transfer-Encoding: chunked` 正文解码。
//!
//! 直接编译 `apps/src/http_chunk.rs`（浏览器用的同一份代码），用真实的报文
//! 形状喂它。旧实现连 `4\r\nWiki` 都会把数据首字节当大小行的一部分吃掉，
//! 所以这些用例对 HEAD 版本全部不通过；其中带 chunk 扩展的那几条还会从
//! 扩展名中间开始拷贝，整段正文变成别的字节。
//!
//! 编译方式见 scripts/browser-chunk-selftest.sh。

#[path = "../apps/src/http_chunk.rs"]
mod http_chunk;

use http_chunk::dechunk;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 在 `wire` 前面放一段 `prefix`（模拟响应头），后面放一段 `tail`
    /// （哨兵，必须原样不动），只解码 `wire` 这一段。
    fn case(&mut self, name: &str, prefix: &[u8], wire: &[u8], tail: &[u8], want: &[u8]) {
        let mut buf = Vec::new();
        buf.extend_from_slice(prefix);
        let start = buf.len();
        buf.extend_from_slice(wire);
        let tail_at = buf.len();
        buf.extend_from_slice(tail);

        let n = dechunk(&mut buf, start, wire.len());
        self.checks += 1;
        let got = &buf[start..start + n];
        let tail_ok = &buf[tail_at..] == tail;
        let prefix_ok = &buf[..start] == prefix;
        if got != want || !tail_ok || !prefix_ok {
            self.fails += 1;
            println!(
                "FAIL {}: got {:?} ({} bytes), want {:?}; prefix_ok={} tail_ok={}",
                name,
                String::from_utf8_lossy(got),
                n,
                String::from_utf8_lossy(want),
                prefix_ok,
                tail_ok
            );
        }
    }
}

fn main() {
    let mut t = Runner::new();

    /* 最普通的两段。旧实现在这里已经坏了：每段丢首字节。 */
    t.case(
        "plain-two-chunks",
        b"",
        b"4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n",
        b"",
        b"Wikipedia",
    );

    /* chunk 扩展：分号后面的整段不属于正文。 */
    t.case(
        "chunk-ext",
        b"",
        b"4;ext=1\r\nWiki\r\n5;foo=\"bar\"\r\npedia\r\n0;done\r\n\r\n",
        b"",
        b"Wikipedia",
    );

    /* 空扩展值（有些服务器会发 "3;\r\n"）。 */
    t.case("empty-ext", b"", b"3;\r\nabc\r\n0\r\n\r\n", b"", b"abc");

    /* 大写十六进制与两位大小。 */
    t.case(
        "uppercase-hex",
        b"",
        b"A\r\n0123456789\r\n0\r\n\r\n",
        b"",
        b"0123456789",
    );
    t.case(
        "hex-B",
        b"",
        b"B\r\nhello world\r\n0\r\n\r\n",
        b"",
        b"hello world",
    );

    /* 正文里本身带 CRLF，必须原样保留。 */
    t.case(
        "body-with-crlf",
        b"",
        b"4\r\nab\r\n\r\n0\r\n\r\n",
        b"",
        b"ab\r\n",
    );

    /* 40 个小块：压缩式前移要一直保持在同一个缓冲区里。 */
    {
        let mut wire: Vec<u8> = Vec::new();
        let mut want: Vec<u8> = Vec::new();
        for _ in 0..40 {
            wire.extend_from_slice(b"3\r\nabc\r\n");
            want.extend_from_slice(b"abc");
        }
        wire.extend_from_slice(b"0\r\n\r\n");
        t.case("forty-chunks", b"", &wire, b"", &want);
    }

    /* 正文不在缓冲区开头（响应头在前面），并且后面还有哨兵字节。 */
    t.case(
        "offset-start",
        b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
        b"4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n",
        b"TAIL",
        b"Wikipedia",
    );

    /* 只发 LF 的服务器：仍然要解出来。 */
    t.case("lf-only", b"", b"3\nabc\n0\n\n", b"", b"abc");

    /* 正文被截断：交出已经收到的部分，不继续搬后面的字节。 */
    t.case("truncated-body", b"", b"5\r\nabc", b"", b"abc");

    /* 只有终止块：空正文。 */
    t.case("only-terminator", b"", b"0\r\n\r\n", b"", b"");

    /* 根本不是 chunked 的正文：不能凭空搬出字节。 */
    t.case("not-chunked", b"", b"plain text", b"", b"");

    /* 荒唐的超大块：不能溢出，也不能读越界；剩下多少交多少。 */
    t.case(
        "huge-size",
        b"",
        b"FFFFFFFFFFFFFFFFFF\r\nabc",
        b"",
        b"abc",
    );
    t.case("big-but-fits", b"", b"FFFFFF\r\nabc", b"", b"abc");

    if t.fails != 0 {
        println!("[CHUNK-TEST] {} checks, {} failures", t.checks, t.fails);
        std::process::exit(1);
    }
    println!("[CHUNK-TEST] {} checks passed", t.checks);
}
