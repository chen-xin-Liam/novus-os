//! deflate / gzip / zlib 解码（浏览器正文用）。
//!
//! 上一轮补了 Cookie，动态页的会话能连起来了；但正文还有一道门：几乎所有
//! 正经站点（包括 PHP 的 `zlib.output_compression`、nginx 的 gzip、CDN）
//! 都会在客户端声明 `Accept-Encoding` 后把 HTML 压成 deflate/gzip。浏览器
//! 以前根本不发这个头，所以大多数站点给它发的是明文，问题被掩盖了；一旦
//! 站点无视客户端能力直接压（或者以后加了 `Accept-Encoding`），正文就是一
//! 段二进制：窗口里显示乱码，标题也读不出来，看起来像站点坏了。
//!
//! 这里按 RFC 1951（deflate）、RFC 1952（gzip 外壳）、RFC 1950（zlib 外壳）
//! 实现解码：固定/动态 Huffman 与 stored 三种块、长度/距离码表、代码长度码
//! 的 16/17/18 重复。解码器只写调用方给的缓冲，输出装不下、距离越界、码表
//! 不完整、流被截断一律返回 `None`，绝不越界读。失败时缓冲里可能留有已解出的\n//! 前缀，调用方必须只在返回 `Some` 时使用里面的内容（浏览器就是这么做的）。
//!
//! 纯字节逻辑，宿主机用例 scripts/browser-inflate-selftest.rs 编译的就是这份
//! 代码（fixture 由 zlib 生成，见该文件头）。

const LEN_BASE: [u16; 29] = [
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
    131, 163, 195, 227, 258,
];
const LEN_EXTRA: [u8; 29] = [
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
];
const DIST_BASE: [u16; 30] = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
    2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
];
const DIST_EXTRA: [u8; 30] = [
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13,
    13,
];
const CLEN_ORDER: [u8; 19] = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];

struct Bits<'a> {
    d: &'a [u8],
    pos: usize,
    bit: u32,
    nbits: u32,
}

impl<'a> Bits<'a> {
    fn new(d: &'a [u8]) -> Bits<'a> {
        Bits { d, pos: 0, bit: 0, nbits: 0 }
    }

    fn bit(&mut self) -> Option<u32> {
        if self.nbits == 0 {
            if self.pos >= self.d.len() {
                return None;
            }
            self.bit = self.d[self.pos] as u32;
            self.pos += 1;
            self.nbits = 8;
        }
        let v = self.bit & 1;
        self.bit >>= 1;
        self.nbits -= 1;
        Some(v)
    }

    fn bits(&mut self, n: u32) -> Option<u32> {
        let mut v = 0u32;
        for i in 0..n {
            v |= self.bit()? << i;
        }
        Some(v)
    }

    /// 丢掉当前字节里剩下的位（stored 块的长度字段按字节对齐）。
    fn align(&mut self) {
        self.nbits = 0;
    }
}

struct Huff {
    count: [u16; 16],
    symbol: [u16; 288],
}

impl Huff {
    fn new() -> Huff {
        Huff { count: [0; 16], symbol: [0; 288] }
    }

    /// 由码长表建规范 Huffman 表。空树（全 0）合法，返回 true 但解码必失败；
    /// 码长超过 15、符号数超界、树过满返回 false。
    fn build(&mut self, lens: &[u8]) -> bool {
        self.count = [0; 16];
        for &l in lens {
            if l as usize > 15 {
                return false;
            }
            self.count[l as usize] += 1;
        }
        let mut left: i32 = 1;
        for len in 1..16 {
            left <<= 1;
            left -= self.count[len] as i32;
            if left < 0 {
                return false; /* 过满：这棵树不可能是别人编出来的 */
            }
        }
        let mut offs = [0u16; 16];
        for len in 1..15 {
            offs[len + 1] = offs[len] + self.count[len];
        }
        for (sym, &l) in lens.iter().enumerate() {
            if l != 0 {
                let o = offs[l as usize] as usize;
                if o >= self.symbol.len() {
                    return false;
                }
                self.symbol[o] = sym as u16;
                offs[l as usize] += 1;
            }
        }
        true
    }

    fn decode(&self, br: &mut Bits) -> Option<u16> {
        let mut code: i32 = 0;
        let mut first: i32 = 0;
        let mut index: i32 = 0;

        for len in 1..16 {
            code |= br.bit()? as i32;
            let count = self.count[len] as i32;
            if code - first < count {
                return Some(self.symbol[(index + (code - first)) as usize]);
            }
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        None
    }
}

fn fixed_trees(lit: &mut Huff, dist: &mut Huff) {
    let mut ll = [0u8; 288];
    for (i, v) in ll.iter_mut().enumerate() {
        *v = if i < 144 {
            8
        } else if i < 256 {
            9
        } else if i < 280 {
            7
        } else {
            8
        };
    }
    lit.build(&ll);
    /* 固定距离树只有 30 个长度 5 的码，但解码器要能吞下 5 位全 1 的保留码，
     * 所以表里放 32 个；符号 30/31 在拷贝阶段被拒。 */
    let dd = [5u8; 32];
    dist.build(&dd);
}

/// 原始 deflate 流（不含 gzip/zlib 外壳）。`lenient` 时遇到输出装满就把已解出
/// 的部分交回去（第二个返回值 true 表示截断）；严格模式整份拒收。
fn inflate_core(input: &[u8], out: &mut [u8], lenient: bool) -> Option<(usize, bool)> {
    let mut br = Bits::new(input);
    let mut lit = Huff::new();
    let mut dist = Huff::new();
    let mut clen = Huff::new();
    let mut lens = [0u8; 288 + 32];
    let mut have_fixed = false;
    let mut out_n = 0usize;

    loop {
        let last = br.bit()?;
        let typ = br.bits(2)?;

        /* `have_fixed` means "lit/dist currently hold the fixed tables", not
         * "a fixed block was seen once": a dynamic block overwrites both, so
         * it clears the flag and the next fixed block rebuilds them. */
        if typ == 1 && !have_fixed {
            fixed_trees(&mut lit, &mut dist);
            have_fixed = true;
        }

        match typ {
            0 => {
                br.align();
                let len = br.bits(16)? as usize;
                let nlen = br.bits(16)? as usize;
                if len != (!nlen & 0xffff) {
                    return None;
                }
                for _ in 0..len {
                    let b = br.bits(8)? as u8;
                    if out_n >= out.len() {
                        /* 调用方的缓冲就是页面上限：多出来的正文没人能显示，
                         * 截断在这里比整页失败有用。严格模式仍整份拒收。 */
                        if lenient {
                            return Some((out_n, true));
                        }
                        return None;
                    }
                    out[out_n] = b;
                    out_n += 1;
                }
            }
            1 | 2 => {
                if typ == 2 {
                    let hlit = br.bits(5)? as usize + 257;
                    let hdist = br.bits(5)? as usize + 1;
                    let hclen = br.bits(4)? as usize + 4;
                    if hlit > 288 || hdist > 32 || hlit + hdist > lens.len() {
                        return None;
                    }
                    let mut cl = [0u8; 19];
                    for i in 0..hclen {
                        cl[CLEN_ORDER[i] as usize] = br.bits(3)? as u8;
                    }
                    for i in hclen..19 {
                        cl[CLEN_ORDER[i] as usize] = 0;
                    }
                    if !clen.build(&cl) {
                        return None;
                    }
                    let total = hlit + hdist;
                    let mut i = 0usize;
                    while i < total {
                        let sym = clen.decode(&mut br)?;
                        match sym {
                            0..=15 => {
                                lens[i] = sym as u8;
                                i += 1;
                            }
                            16 => {
                                if i == 0 {
                                    return None;
                                }
                                let prev = lens[i - 1];
                                if prev == 0 {
                                    return None;
                                }
                                let r = 3 + br.bits(2)? as usize;
                                if i + r > total {
                                    return None;
                                }
                                for _ in 0..r {
                                    lens[i] = prev;
                                    i += 1;
                                }
                            }
                            17 => {
                                let r = 3 + br.bits(3)? as usize;
                                if i + r > total {
                                    return None;
                                }
                                for _ in 0..r {
                                    lens[i] = 0;
                                    i += 1;
                                }
                            }
                            18 => {
                                let r = 11 + br.bits(7)? as usize;
                                if i + r > total {
                                    return None;
                                }
                                for _ in 0..r {
                                    lens[i] = 0;
                                    i += 1;
                                }
                            }
                            _ => return None,
                        }
                    }
                    if !lit.build(&lens[..hlit]) || !dist.build(&lens[hlit..total]) {
                        return None;
                    }
                    /* The two tables are now this block's, not the fixed pair.
                     * Without this the next fixed block reuses these trees -
                     * `have_fixed` still said "fixed" - and decodes with the
                     * wrong code lengths: no error, just different symbols, so
                     * the page comes out with corrupted text (a real stream
                     * ordered fixed / dynamic / fixed produced "ABB" for
                     * "ABC"). */
                    have_fixed = false;
                }
                loop {
                    let sym = lit.decode(&mut br)?;
                    if sym < 256 {
                        if out_n >= out.len() {
                            if lenient {
                                return Some((out_n, true));
                            }
                            return None;
                        }
                        out[out_n] = sym as u8;
                        out_n += 1;
                        continue;
                    }
                    if sym == 256 {
                        break;
                    }
                    let li = (sym - 257) as usize;
                    if li >= 29 {
                        return None;
                    }
                    let len = LEN_BASE[li] as usize + br.bits(LEN_EXTRA[li] as u32)? as usize;
                    let dsym = dist.decode(&mut br)? as usize;
                    if dsym >= 30 {
                        return None;
                    }
                    let d = DIST_BASE[dsym] as usize + br.bits(DIST_EXTRA[dsym] as u32)? as usize;
                    if d == 0 || d > out_n {
                        return None;
                    }
                    if out_n + len > out.len() {
                        if !lenient {
                            return None;
                        }
                        let fit = out.len() - out_n;
                        for _ in 0..fit {
                            out[out_n] = out[out_n - d];
                            out_n += 1;
                        }
                        return Some((out_n, true));
                    }
                    for _ in 0..len {
                        out[out_n] = out[out_n - d];
                        out_n += 1;
                    }
                }
            }
            _ => return None,
        }
        if last == 1 {
            return Some((out_n, false));
        }
    }
}

fn skip_cstr(d: &[u8], p: &mut usize) -> Option<()> {
    while *p < d.len() {
        if d[*p] == 0 {
            *p += 1;
            return Some(());
        }
        *p += 1;
    }
    None
}

/// 原始 deflate 流。成功返回写出的字节数；越界/坏流返回 `None`。
pub fn inflate_raw(input: &[u8], out: &mut [u8]) -> Option<usize> {
    inflate_core(input, out, false).map(|(n, _)| n)
}

/// 原始 deflate 流，允许在输出装满时截断：返回 (字节数, 是否截断)。
pub fn inflate_fill(input: &[u8], out: &mut [u8]) -> Option<(usize, bool)> {
    inflate_core(input, out, true)
}

fn gunzip_core(input: &[u8], out: &mut [u8], lenient: bool) -> Option<(usize, bool)> {
    if input.len() < 18 || input[0] != 0x1f || input[1] != 0x8b || input[2] != 8 {
        return None;
    }
    let flg = input[3];
    let mut p = 10usize;
    if flg & 4 != 0 {
        if p + 2 > input.len() {
            return None;
        }
        let xlen = input[p] as usize | ((input[p + 1] as usize) << 8);
        p += 2 + xlen;
    }
    if flg & 8 != 0 {
        skip_cstr(input, &mut p)?;
    }
    if flg & 16 != 0 {
        skip_cstr(input, &mut p)?;
    }
    if flg & 2 != 0 {
        p += 2;
    }
    if p >= input.len() {
        return None;
    }
    inflate_core(&input[p..], out, lenient)
}

/// gzip 外壳（RFC 1952）：magic/method/flags，跳过 FEXTRA/FNAME/FCOMMENT/FHCRC。
pub fn gunzip(input: &[u8], out: &mut [u8]) -> Option<usize> {
    gunzip_core(input, out, false).map(|(n, _)| n)
}

/// gzip 外壳，允许在输出装满时截断。
pub fn gunzip_fill(input: &[u8], out: &mut [u8]) -> Option<(usize, bool)> {
    gunzip_core(input, out, true)
}

fn zlib_core(input: &[u8], out: &mut [u8], lenient: bool) -> Option<(usize, bool)> {
    if input.len() < 6 {
        return None;
    }
    let cmf = input[0];
    let flg = input[1];
    if cmf & 0x0f != 8 || ((cmf as u16) << 8 | flg as u16) % 31 != 0 {
        return None;
    }
    if flg & 0x20 != 0 {
        return None; /* 预置字典：浏览器页面不用 */
    }
    inflate_core(&input[2..], out, lenient)
}

/// zlib 外壳（RFC 1950）：两字节头 + deflate。`Content-Encoding: deflate`
/// 在不同服务器上两种都出现过，所以两条路都要试。
pub fn zlib_inflate(input: &[u8], out: &mut [u8]) -> Option<usize> {
    zlib_core(input, out, false).map(|(n, _)| n)
}

fn ci_eq(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| x.to_ascii_lowercase() == *y)
}

fn trim_ws(enc: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut b = enc.len();
    while a < b && (enc[a] == b' ' || enc[a] == b'\t') {
        a += 1;
    }
    while b > a && (enc[b - 1] == b' ' || enc[b - 1] == b'\t' || enc[b - 1] == b'\r') {
        b -= 1;
    }
    &enc[a..b]
}

/// `Content-Encoding` 是否是本模块认得（也就会去解）的编码。浏览器用它区分
/// 「没压缩」和「说压了但解不开」——后者要报错，不能把二进制当正文画出来。
pub fn is_encoded(enc: &[u8]) -> bool {
    let e = trim_ws(enc);
    ci_eq(e, b"gzip") || ci_eq(e, b"x-gzip") || ci_eq(e, b"deflate")
}

fn decode_body_core(enc: &[u8], input: &[u8], out: &mut [u8], lenient: bool) -> Option<(usize, bool)> {
    let enc = trim_ws(enc);
    if ci_eq(enc, b"gzip") || ci_eq(enc, b"x-gzip") {
        gunzip_core(input, out, lenient)
    } else if ci_eq(enc, b"deflate") {
        zlib_core(input, out, lenient).or_else(|| inflate_core(input, out, lenient))
    } else {
        None
    }
}

/// 按 `Content-Encoding` 头的值解压正文。`gzip` 走 gzip 外壳，`deflate`
/// 先按 zlib 试、再按裸 deflate 试。头里是 identity/未知/空时返回 `None`，
/// 调用方应当原样使用正文。
pub fn decode_body(enc: &[u8], input: &[u8], out: &mut [u8]) -> Option<usize> {
    decode_body_core(enc, input, out, false).map(|(n, _)| n)
}

/// 同 `decode_body`，但输出装满时截断而不是整份失败，返回 (字节数, 是否截断)。
/// 浏览器只看得到 16 KB 正文，压缩页解出来常常更长。
pub fn decode_body_fill(enc: &[u8], input: &[u8], out: &mut [u8]) -> Option<(usize, bool)> {
    decode_body_core(enc, input, out, true)
}