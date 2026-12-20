//! 宿主机用例：浏览器正文解压（`apps/src/inflate.rs`，浏览器用的同一份代码）。
//!
//! 上一轮的浏览器不带 `Accept-Encoding`，所以站点大多发明文，缺口被掩盖；但
//! 一旦站点（PHP 的 `zlib.output_compression`、nginx、CDN）无视客户端能力直
//! 接压，正文就是二进制，窗口里全是乱码。这些断言锁住解码器的契约：
//!
//!  - gzip 外壳（含 FNAME 这类可选头）能跳过并解出正文；
//!  - `Content-Encoding: deflate` 的两副面孔（zlib 外壳 / 裸 deflate）都认；
//!  - stored / 固定 Huffman / 动态 Huffman 三种块都对；
//!  - 截断、坏头、保留块类型、距离越界、输出装不下时返回 None，而不是写出
//!    半份正文或越界读。
//!
//! fixture 全部由 zlib 生成（DeflateStream / GZipStream，Optimal 与
//! NoCompression 各一组），十六进制内联在下面，运行时解码成字节。
//!
//! 编译方式见 scripts/browser-inflate-selftest.sh。

#[path = "../apps/src/inflate.rs"]
mod inflate;

use inflate::{decode_body, decode_body_fill, gunzip, gunzip_fill, inflate_fill, inflate_raw, is_encoded, zlib_inflate};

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

    /// 解出的字节数与内容都要对上。
    fn decodes(&mut self, name: &str, enc: &[u8], input: &[u8], want: &[u8]) {
        let mut out = vec![0u8; want.len() + 64];
        let n = decode_body(enc, input, &mut out);
        match n {
            Some(n) if out[..n] == *want => {
                self.ok(name, true, "");
            }
            Some(n) => {
                let got = String::from_utf8_lossy(&out[..n]).into_owned();
                let head: String = got.chars().take(40).collect();
                self.ok(
                    name,
                    false,
                    &format!("长度 {n}（期望 {}）开头 {:?}", want.len(), head),
                );
            }
            None => self.ok(name, false, "解码返回 None"),
        }
    }

    /// 坏流只认 None：解码器允许把已解出的前缀写进缓冲（浏览器只在 Some 时
    /// 使用正文），但绝不能返回一个"成功"的长度。
    fn rejects(&mut self, name: &str, enc: &[u8], input: &[u8], cap: usize) {
        let mut out = vec![0x5au8; cap];
        let n = decode_body(enc, input, &mut out);
        self.ok(name, n.is_none(), &format!("返回 {:?}（应 None）", n));
    }
}

fn hex(s: &str) -> Vec<u8> {
    let b = s.as_bytes();
    assert!(b.len() % 2 == 0, "hex 长度必须是偶数");
    let mut v = Vec::with_capacity(b.len() / 2);
    let mut i = 0;
    while i < b.len() {
        let hi = (b[i] as char).to_digit(16).expect("hex");
        let lo = (b[i + 1] as char).to_digit(16).expect("hex");
        v.push((hi * 16 + lo) as u8);
        i += 2;
    }
    v
}

/* gzip("Hello, gzip! 你好，压缩。\n")，32 字节明文。 */
const SHORT_GZ: &str = "1f8b080000000000000af348cdc9c9d75148afca2c505478b277c1d3a57bdfefe979dad7fd7ccfcac70d4d5c0037bbf42c20000000";

/* 同一份 1790 字节页面：裸 deflate / zlib 外壳 / gzip 加 FNAME。 */
const LONG_RAW: &str = "f3cb2f2b2d56f00f5648494dcb492c495528492d2ed15378dad7fd7ccfca676b173f9bd6fe6c6bf78bf5531f3734f98daa1d0d87d1f4309a2f46cb87d172326568d417361925b939763649f929957629f979a936fa60a68d3e581c00";
const LONG_ZLIB: &str = "789cf3cb2f2b2d56f00f5648494dcb492c495528492d2ed15378dad7fd7ccfca676b173f9bd6fe6c6bf78bf5531f3734f98daa1d0d87d1f4309a2f46cb87d172326568d417361925b939763649f929957629f979a936fa60a68d3e581c005afd97f0";
const LONG_FNAME_GZ: &str = "1f8b080800000000000a706167652e68746d6c00f3cb2f2b2d56f00f5648494dcb492c495528492d2ed15378dad7fd7ccfca676b173f9bd6fe6c6bf78bf5531f3734f98daa1d0d87d1f4309a2f46cb87d172326568d417361925b939763649f929957629f979a936fa60a68d3e581c004ca87382fe060000";
/* 前 60 字节（流被截断）。 */
const LONG_TRUNC: &str = "f3cb2f2b2d56f00f5648494dcb492c495528492d2ed15378dad7fd7ccfca676b173f9bd6fe6c6bf78bf5531f37";

/* 块序 fixed → dynamic → fixed：三块各出一个字面量 'A'/'B'/'C'。由
 * scripts/browser-inflate-mixed-gen.py 逐位拼出，并先过 zlib.decompress
 * （-15）确认是合法流；解码器若把中间动态块的两棵树继续用在第三块上，
 * 得到的不是错误而是错字（"ABB"），页面正文就此改字。 */
const MIXED_FIXED_DYN_FIXED: &str = "7204100007020000000040defc47e19c01";

/* NoCompression ⇒ stored 块。 */
const STORED: &str = "011f00e0ff73746f7265642d626c6f636b207061796c6f61642030313233343536373839";

/* 120 行不等文本压成 1024 字节，首块 BTYPE=10（动态 Huffman），明文 7908 字节。 */
const DYN: &str = "95d94d8e54570c05e039ab784bb8febbb6d94d215a2152378d000989119b60016c20c920c36c8724cb88527ecfeee91997cea83ed52d9ff3f1f9cbb15e1fb7c70fef6ec79b87cfb7e397dbd3d3ed78fbf0f8f9763c7cf8f4ebe3f3fbe3ebff1ffcfdfd8f9fdffe3ad6f1cf9fbffffbdb8f63bdfaf8fce520284c5758fc9e6628cd57daf59e16282d579a88ee7185e2da718d7bdca0b8753cec1edf507c5f7166bec71d8a7bc72deff180e2d1f1dcf77842f1ec6f5da4d060e4a8cd899fea4076ed4e57c1234c1e353dd5b247183e6a7d1aa58f307ed4fe8cca1f6100a9059a9540c208521bb42c838421a456b8b91412c690dae1dee5903088d4127d9544c624724b742d898c49e496e87efe0482bf812d31a8243226915b625849644c22b7c48892c898446e89c925913189dc12739744c624724bcc2c898c49e496484b8a226314b929d2f2b2289845698b44541805c3288d91484ba3601aa53512c5f92883aff23ccbcce551308f322f335b81140ca4cce3cc59220513292d92448aa46024a54992ec322998491993bacaa46026654caa9649c54cea98d428938a99d4316954261533a963d2ac4c2a6652c7a4e5f95f11fcb33826379749c54cea98dcbb4c2a6652c7a4af32a998491d932e655231933a26ddcba46226754c069549c34cda980c2b938699b4311951260d33696332b94c1a66d2c664ee326998491b9399e70903de306d92979449c34cdadc31cbcba461266d4e195a65d2309336d70c699934cca4b549a628931b33b9db243397c98d99dc6d92d9cae4c64cee36c99c65726326779b649132b93193bb4db2ec32b931937b4cea3a2f6bf0b41e93aa65726326f798542f931b33b9c7a45199dc98c93d26cdcaa463267d4c5a9649c74cfa98dc5c261d33e96372ef32e998491f93becaa463267d4cba9449c74cfa98742f938e99f4311974163e60e3332643cba463267d4c469449c74cfa984c2e9381998c3199bb4c066632c66466990ccc64b4495952260333196d529697c9c04c469b145a65323093d12685b44c066632daa45094c9c04c469b14a6b387048bc836296c6532309331652467994ccc644e1b2952261333995383cb2e938999cc31a9ab4c266632c7a46a994ccc648e49f5329998c91c9346653231933926cdca646226734c5a94c9c44ce698dc7cd6e3603f3e26f7be1a72b4227fd9919f25f9025bf2f5629e39071a5a6051be46a69f330d2db02b5f6333cead86165897afd119e760430b6cccd7f88c73b5a10596e66b84e639ddd0027bf33546f3dc6f6881d5f91aa5798e38b4c0f67cb5535dd792834e39b3e5e8ea31075d7366cea16bcf41079d178b0e5d930ebae9bc1875e85a75d05967761de56bd841979d997694af6d071d77a89d2a5ff30ebaefccc0a3722d3ce8c4331b8fca35f2a02bcfcc3caa4b5efd07";

fn long_text() -> Vec<u8> {
    let mut s = String::new();
    for _ in 0..40 {
        s.push_str("Novus OS deflate test. 压缩正文测试。");
    }
    s.push_str("<html><body>done</body></html>");
    s.into_bytes()
}

fn dyn_text() -> Vec<u8> {
    let mut s = String::new();
    for i in 0..120 {
        s.push_str(&format!(
            "row {i}: alpha beta gamma delta epsilon zeta 数值 {i} 累计 {}\n",
            i * 37
        ));
    }
    s.into_bytes()
}

/// 逐位写 Huffman 码（deflate 的位流是 LSB 先行，码字本身要反过来送）。
struct BitWriter {
    bytes: Vec<u8>,
    cur: u8,
    n: u32,
}

impl BitWriter {
    fn new() -> BitWriter {
        BitWriter { bytes: Vec::new(), cur: 0, n: 0 }
    }

    fn bit(&mut self, b: u32) {
        if b != 0 {
            self.cur |= 1 << self.n;
        }
        self.n += 1;
        if self.n == 8 {
            self.bytes.push(self.cur);
            self.cur = 0;
            self.n = 0;
        }
    }

    fn bits(&mut self, v: u32, n: u32) {
        for i in 0..n {
            self.bit((v >> i) & 1);
        }
    }

    fn code(&mut self, c: u32, n: u32) {
        for i in (0..n).rev() {
            self.bit((c >> i) & 1);
        }
    }

    fn finish(mut self) -> Vec<u8> {
        if self.n > 0 {
            self.bytes.push(self.cur);
        }
        self.bytes
    }
}

fn main() {
    let mut r = Runner::new();
    let long = long_text();
    let dyna = dyn_text();

    /* 1. gzip 外壳（无可选头）：正文一字不差。 */
    r.decodes("gzip short", b"gzip", &hex(SHORT_GZ), "Hello, gzip! 你好，压缩。\n".as_bytes());

    /* 2. gzip 带 FNAME，文件名段的零字节不能被当成正文开头。 */
    r.decodes("gzip FNAME", b"gzip", &hex(LONG_FNAME_GZ), &long);

    /* 3. `Content-Encoding: deflate` 的 zlib 面貌（78 9C + adler32）。 */
    r.decodes("deflate zlib", b"deflate", &hex(LONG_ZLIB), &long);

    /* 4. 同一张页面被服务器按裸 deflate 发（规范外但很常见）。 */
    r.decodes("deflate raw", b"deflate", &hex(LONG_RAW), &long);

    /* 5. 动态 Huffman（BTYPE=10）整块 7908 字节。 */
    r.decodes("deflate dynamic", b"deflate", &hex(DYN), &dyna);
    r.ok("dynamic 长度", dyna.len() == 7908, &format!("{}", dyna.len()));

    /* 5b. 固定 / 动态 / 固定 三种块交替：第三块必须用固定树。表是"上一次
     *     装的是哪一套"的缓存，动态块换了表却不失效，第三块就会用错表 -
     *     而且 zlib 风格的解码器在这种情况下往往照样返回成功。 */
    r.decodes(
        "fixed-dynamic-fixed",
        b"deflate",
        &hex(MIXED_FIXED_DYN_FIXED),
        b"ABC",
    );

    /* 6. stored 块（BTYPE=00）走字节对齐的直拷路径。 */
    r.decodes(
        "deflate stored",
        b"deflate",
        &hex(STORED),
        b"stored-block payload 0123456789",
    );

    /* 7. 头里的大小写与空白不影响判定。 */
    r.decodes("GZIP upper", b"GZIP", &hex(SHORT_GZ), "Hello, gzip! 你好，压缩。\n".as_bytes());
    r.decodes("gzip padded", b" gzip\t", &hex(SHORT_GZ), "Hello, gzip! 你好，压缩。\n".as_bytes());

    /* 8. 输出缓冲差一个字节就整份拒收（不能返回截断的长度）。 */
    r.rejects("out 差一字节", b"deflate", &hex(LONG_RAW), long.len() - 1);
    r.rejects("dynamic 差一字节", b"deflate", &hex(DYN), dyna.len() - 1);

    /* 9. 流被截断：不能把已解出的前缀当成功。 */
    r.rejects("truncated", b"deflate", &hex(LONG_TRUNC), 4096);
    let mut cut = hex(LONG_FNAME_GZ);
    cut.truncate(14);
    r.rejects("gzip 只剩头", b"gzip", &cut, 4096);

    /* 10. 坏外壳：gzip magic 错、gzip 太短、zlib 校验和不符。 */
    let mut bad_magic = hex(SHORT_GZ);
    bad_magic[0] = 0x1e;
    r.rejects("gzip magic", b"gzip", &bad_magic, 4096);
    r.rejects("gzip 5 字节", b"gzip", &hex(PROBE_SHORT), 4096);
    let mut bad_zlib = hex(LONG_ZLIB);
    bad_zlib[1] = 0x9d;
    r.rejects("zlib fcheck", b"deflate", &bad_zlib, 4096);
    let mut fdict = hex(LONG_ZLIB);
    fdict[1] = 0xbb; /* 0x78bb：FLEVEL 变化 + FDICT 置位，校验和仍过 */
    r.rejects("zlib FDICT", b"deflate", &fdict, 4096);

    /* 11. 保留块类型（BTYPE=11）。 */
    r.rejects("btype 3", b"deflate", &[0x07], 64);

    /* 12. 距离越界：固定 Huffman 块一上来就发「长度 3、距离 1」，此时还没有
     *     任何输出，必须拒收而不是读 out[负下标]。 */
    let mut bw = BitWriter::new();
    bw.bits(1, 1); /* BFINAL */
    bw.bits(1, 2); /* BTYPE=01 固定 Huffman */
    bw.code(1, 7); /* 符号 257 = 长度 3（固定树 7 位码，码值 1） */
    bw.code(0, 5); /* 距离码 0 = 距离 1 */
    let far = bw.finish();
    r.rejects("dist 越界", b"deflate", &far, 64);

    /* 13. 未知编码不碰缓冲（调用方保留原文）。 */
    r.rejects("br", b"br", &hex(SHORT_GZ), 4096);
    r.rejects("identity", b"identity", &hex(SHORT_GZ), 4096);

    /* 14. 直接调三个入口，保证浏览器以外也能按需使用。 */
    let mut out = [0u8; 64];
    r.ok("gunzip 直调", gunzip(&hex(SHORT_GZ), &mut out) == Some(32), "");
    r.ok("zlib 直调", zlib_inflate(&hex(LONG_ZLIB), &mut vec![0u8; 2048]) == Some(long.len()), "");
    r.ok(
        "inflate_raw 直调",
        inflate_raw(&hex(STORED), &mut out) == Some(31),
        "",
    );

    /* 15. 截断模式：浏览器只留 16 KB 正文，压缩页解出来更长时要把能显示的交
     *     回来（第二个返回值为 true），而不是整页"解压失败"。 */
    let mut small = vec![0u8; 1000];
    match decode_body_fill(b"deflate", &hex(LONG_RAW), &mut small) {
        Some((n, true)) => {
            r.ok("fill 截断长度", n == 1000, &format!("{n}"));
            r.ok("fill 截断内容", small[..n] == long[..n], "前缀不一致");
        }
        other => r.ok("fill 截断", false, &format!("{other:?}")),
    }
    let mut exact = vec![0u8; long.len()];
    r.ok(
        "fill 刚好装下",
        decode_body_fill(b"deflate", &hex(LONG_RAW), &mut exact) == Some((long.len(), false)),
        "",
    );
    let mut s64 = [0u8; 64];
    r.ok(
        "gunzip_fill",
        gunzip_fill(&hex(SHORT_GZ), &mut s64) == Some((32, false)),
        "",
    );
    r.ok(
        "inflate_fill stored",
        inflate_fill(&hex(STORED), &mut s64) == Some((31, false)),
        "",
    );

    /* 16. 编码判定：认得的两副面孔才算，其它交给调用方原样显示。 */
    r.ok("is_encoded gzip", is_encoded(b"gzip"), "");
    r.ok("is_encoded x-gzip", is_encoded(b" x-gzip "), "");
    r.ok("is_encoded deflate", is_encoded(b"deflate"), "");
    r.ok("is_encoded br", !is_encoded(b"br"), "");
    r.ok("is_encoded empty", !is_encoded(b""), "");

    println!("inflate: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}

/* gzip 太短（只有 magic 和 method，共 5 字节）。 */
const PROBE_SHORT: &str = "1f8b080000";
