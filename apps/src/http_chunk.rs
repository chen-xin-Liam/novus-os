//! `Transfer-Encoding: chunked` 正文解码（浏览器用）。
//!
//! 这里以前是浏览器里的一个本地函数，它把 chunk 大小行里的 CR/LF 当成了
//! "继续读大小"：`4\r\nWiki` 在读完 `4` 之后继续跳过 CR/LF，再把数据首字节
//! `W` 当成非十六进制字符停下，于是每个 chunk 的第一个字节被吃掉，
//! `Wikipedia` 只剩 `iki\r`。带 chunk 扩展的行（`4;ext=1\r\n`）更严重：
//! 它停在分号后面，直接从扩展名中间拷 `size` 字节，整篇正文都是别处的字节。
//! 翻译成用户能看到的现象：任何 `Transfer-Encoding: chunked` 的页面
//! （反向代理后面的动态页大多是）都会显示成乱码或只剩几个字。
//!
//! 现在按 RFC 9112 §7.1 解析：大小行读到 LF 结束（分号后的 chunk-ext 整段
//! 丢弃），拷贝 `size` 字节正文，再吃掉正文后的 CRLF（容忍只有 LF 的服务器）。
//! 数据被截断时返回已经解出的部分，而不是继续把后面的字节当正文。

fn hex_val(c: u8) -> Option<usize> {
    match c {
        b'0'..=b'9' => Some((c - b'0') as usize),
        b'a'..=b'f' => Some((c - b'a' + 10) as usize),
        b'A'..=b'F' => Some((c - b'A' + 10) as usize),
        _ => None,
    }
}

/// 就地解码 `buf[start..start + len]`：读偏移始终不小于写偏移，所以收缩式
/// 前移在同一个缓冲区里是安全的。返回从 `start` 开始的正文长度。
pub fn dechunk(buf: &mut [u8], start: usize, len: usize) -> usize {
    let mut r = start;
    let mut w = start;
    let end = start + len;

    while r < end {
        let mut size: usize = 0;
        let mut digits = 0usize;

        /* chunk-size [ chunk-ext ] CRLF */
        while r < end {
            let c = buf[r];
            if c == b'\r' {
                r += 1; /* 大小行内的 CR：交给后面的 LF 结束这一行 */
                continue;
            }
            if c == b'\n' {
                r += 1;
                break;
            }
            if c == b';' {
                /* 扩展字段整段到行尾，不属于正文。 */
                while r < end && buf[r] != b'\n' {
                    r += 1;
                }
                if r < end {
                    r += 1;
                }
                break;
            }
            match hex_val(c) {
                Some(v) => {
                    size = size.saturating_mul(16).saturating_add(v);
                    digits += 1;
                    r += 1;
                }
                None => {
                    /* 不是十六进制：这一行不是 chunk 大小。走到行尾再放弃，
                     * 免得把后面的字节当成正文搬上来。 */
                    while r < end && buf[r] != b'\n' {
                        r += 1;
                    }
                    if r < end {
                        r += 1;
                    }
                    digits = 0;
                    break;
                }
            }
        }
        if digits == 0 || size == 0 {
            break; /* 终止块（"0"）或格式不对：正文到此为止 */
        }
        let take = size.min(end - r);
        if take != 0 {
            buf.copy_within(r..r + take, w);
            w += take;
            r += take;
        }
        if take < size {
            break; /* 正文被截断，交出已经解出的部分 */
        }
        /* 正文后的 CRLF；也接受只有 LF 的服务器。 */
        if r < end && buf[r] == b'\r' {
            r += 1;
        }
        if r < end && buf[r] == b'\n' {
            r += 1;
        }
    }
    w - start
}
