//! Novus OS - 哈希计算器（软件全家桶新增）。
//!
//! 自带 SHA-256 的纯 Rust no_std 实现（无外部 crate），输入任意文本
//! 实时计算摘要并显示十六进制；启动时对 FIPS 标准向量自检：
//!   ""  -> e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
//!   abc -> ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
//! 自检失败会打 FAIL 横幅（诚实机制，不是装饰）。键盘：字符直接输入，
//! Back 删除，C 清空，Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 260;
const INPUT_MAX: usize = 96;

const K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

fn sha256(msg: &[u8], out: &mut [u8; 32]) {
    let mut h: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    /* 填充：消息 + 0x80 + 零 + 8 字节大端位长（输入 ≤ 96 字节，
     * 恰好一个 64 字节块装不下时用两块，上限 119 字节）。 */
    let mut blk = [0u8; 128];
    blk[..msg.len()].copy_from_slice(msg);
    blk[msg.len()] = 0x80;
    let blen = if msg.len() + 9 <= 64 { 64 } else { 128 };
    let bits = (msg.len() as u64) * 8;
    blk[blen - 8..blen].copy_from_slice(&bits.to_be_bytes());

    let mut w = [0u32; 64];
    for block in 0..blen / 64 {
        let base = block * 64;
        for t in 0..16u32 {
            w[t as usize] = u32::from_be_bytes([
                blk[base + t as usize * 4],
                blk[base + t as usize * 4 + 1],
                blk[base + t as usize * 4 + 2],
                blk[base + t as usize * 4 + 3],
            ]);
        }
        for t in 16..64usize {
            let s0 = w[t - 15].rotate_right(7) ^ w[t - 15].rotate_right(18)
                     ^ (w[t - 15] >> 3);
            let s1 = w[t - 2].rotate_right(17) ^ w[t - 2].rotate_right(19)
                     ^ (w[t - 2] >> 10);
            w[t] = w[t - 16]
                .wrapping_add(s0)
                .wrapping_add(w[t - 7])
                .wrapping_add(s1);
        }
        let (mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh) =
            (h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
        for t in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(K[t])
                .wrapping_add(w[t]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
        h[5] = h[5].wrapping_add(f);
        h[6] = h[6].wrapping_add(g);
        h[7] = h[7].wrapping_add(hh);
    }
    for i in 0..8 {
        out[i * 4..i * 4 + 4].copy_from_slice(&h[i].to_be_bytes());
    }
}

fn hex32<'a>(bytes: &[u8], buf: &'a mut [u8]) -> &'a str {
    const D: &[u8; 16] = b"0123456789abcdef";
    let mut n = 0usize;
    for &b in bytes {
        if n + 2 > buf.len() {
            break;
        }
        buf[n] = D[(b >> 4) as usize];
        buf[n + 1] = D[(b & 0xF) as usize];
        n += 2;
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn vectors_ok() -> bool {
    let mut d = [0u8; 32];
    sha256(b"", &mut d);
    if hex32(&d, &mut [0u8; 64])
        != "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
    {
        return false;
    }
    sha256(b"abc", &mut d);
    hex32(&d, &mut [0u8; 64])
        == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] hashtool up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let ok = vectors_ok();
    if !ok {
        sys::write(b"[APP] hashtool SHA-256 selftest FAIL\n");
    }

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("哈希计算器", "Hash Tool"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut input = [0u8; INPUT_MAX];
    let mut n = 0usize;

    draw(&mut win, accent, &input, n, ok);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    } else if k == wm::KEY_BACK {
                        if n > 0 {
                            let mut i = n - 1;
                            while i > 0 && input[i] & 0xC0 == 0x80 {
                                i -= 1;
                            }
                            n = i;
                            input[n] = 0;
                        }
                        redraw = true;
                    } else if k == b'C' as u32 || k == b'c' as u32 {
                        input = [0; INPUT_MAX];
                        n = 0;
                        redraw = true;
                    } else if (0x20..=0x7E).contains(&k) {
                        if n < INPUT_MAX {
                            input[n] = k as u8;
                            n += 1;
                            input[n] = 0;
                        }
                        redraw = true;
                    }
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &input, n, ok);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, input: &[u8], n: usize, ok: bool) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("哈希计算器 SHA-256", "Hash Tool SHA-256"));

    ui::card(win, 16, 84, ui::cw() - 32, 56);
    win.text(28, 92, ui::dim(), ui::l("输入", "Input"));
    let mut shown = [0u8; INPUT_MAX + 2];
    let mut sn = 0usize;
    for &c in &input[..n] {
        if sn + 1 < shown.len() {
            shown[sn] = c;
            sn += 1;
        }
    }
    if sn < shown.len() {
        shown[sn] = b'_';
        sn += 1;
    }
    win.text(28, 116, ui::text(),
             core::str::from_utf8(&shown[..sn]).unwrap_or(""));

    ui::card(win, 16, 152, ui::cw() - 32, 60);
    win.text(28, 160, ui::dim(), "SHA-256");
    let mut d = [0u8; 32];
    sha256(&input[..n], &mut d);
    let mut hb = [0u8; 64];
    win.text(28, 184, ui::text(), hex32(&d, &mut hb));

    win.text(16, 232, if ok { ui::dim() } else { ui::danger() },
             if ok {
                 ui::l("FIPS 标准向量自检 PASS", "FIPS vectors selftest PASS")
             } else {
                 ui::l("FIPS 标准向量自检 FAIL", "FIPS vectors selftest FAIL")
             });
    win.text(16, CH - 26, ui::dim(),
             ui::l("键入文本 · Back 删除 · C 清空 · Esc 退出",
                   "Type text  Back delete  C clear  Esc quit"));
    win.invalidate();
}
