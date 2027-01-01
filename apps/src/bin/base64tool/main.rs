//! Novus OS - Base64 编解码（软件全家桶新增）。
//!
//! 文本 ↔ Base64 双向转换：1 编码 / 2 解码切换方向，解码忽略空白并
//! 校验非法字符；UTF-8 字节安全（输入按字节处理）。启动时用 RFC
//! 向量自检（"Man"->TWFu、"Ma"->TWE=、"hello" 双向往返），失败打
//! FAIL 横幅。纯整数逻辑，无 alloc。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 260;
const INPUT_MAX: usize = 96;
const OUT_MAX: usize = 160;

const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn b64_encode(data: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;
    while i + 3 <= data.len() {
        let v = ((data[i] as u32) << 16) | ((data[i + 1] as u32) << 8)
                | data[i + 2] as u32;
        if n + 4 > out.len() { break; }
        out[n] = TABLE[(v >> 18) as usize & 63];
        out[n + 1] = TABLE[(v >> 12) as usize & 63];
        out[n + 2] = TABLE[(v >> 6) as usize & 63];
        out[n + 3] = TABLE[v as usize & 63];
        n += 4;
        i += 3;
    }
    let rem = data.len() - i;
    if rem == 1 && n + 4 <= out.len() {
        let v = (data[i] as u32) << 16;
        out[n] = TABLE[(v >> 18) as usize & 63];
        out[n + 1] = TABLE[(v >> 12) as usize & 63];
        out[n + 2] = b'=';
        out[n + 3] = b'=';
        n += 4;
    } else if rem == 2 && n + 4 <= out.len() {
        let v = ((data[i] as u32) << 16) | ((data[i + 1] as u32) << 8);
        out[n] = TABLE[(v >> 18) as usize & 63];
        out[n + 1] = TABLE[(v >> 12) as usize & 63];
        out[n + 2] = TABLE[(v >> 6) as usize & 63];
        out[n + 3] = b'=';
        n += 4;
    }
    n
}

fn b64_val(c: u8) -> i8 {
    match c {
        b'A'..=b'Z' => (c - b'A') as i8,
        b'a'..=b'z' => (c - b'a' + 26) as i8,
        b'0'..=b'9' => (c - b'0' + 52) as i8,
        b'+' => 62,
        b'/' => 63,
        _ => -1,
    }
}

/// 解码：忽略空白；非法字符返回 0 长度（调用方据此报错）。
fn b64_decode(text: &[u8], out: &mut [u8]) -> usize {
    let mut acc: u32 = 0;
    let mut bits = 0u32;
    let mut n = 0usize;
    for &c in text {
        if c == b'=' || c == b' ' || c == b'\n' || c == b'\r' || c == b'\t' {
            continue;
        }
        let v = b64_val(c);
        if v < 0 {
            return 0;
        }
        acc = (acc << 6) | v as u32;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            if n >= out.len() {
                return 0;
            }
            out[n] = (acc >> bits) as u8;
            n += 1;
        }
    }
    n
}

fn vectors_ok() -> bool {
    let mut out = [0u8; 16];
    let n = b64_encode(b"Man", &mut out);
    if core::str::from_utf8(&out[..n]).unwrap_or("") != "TWFu" {
        return false;
    }
    let n = b64_encode(b"Ma", &mut out);
    if core::str::from_utf8(&out[..n]).unwrap_or("") != "TWE=" {
        return false;
    }
    let mut back = [0u8; 16];
    let m = b64_decode(b"aGVsbG8=", &mut back);
    m == 5 && &back[..m] == b"hello"
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] base64tool up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let ok = vectors_ok();
    if !ok {
        sys::write(b"[APP] base64tool selftest FAIL\n");
    }

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("Base64 工具", "Base64 Tool"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut input = [0u8; INPUT_MAX];
    let mut n = 0usize;
    let mut encode = true;

    draw(&mut win, accent, &input, n, encode, ok);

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
                    } else if k == b'1' as u32 {
                        encode = true;
                        redraw = true;
                    } else if k == b'2' as u32 {
                        encode = false;
                        redraw = true;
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
            draw(&mut win, accent, &input, n, encode, ok);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, input: &[u8], n: usize,
        encode: bool, ok: bool) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("Base64 工具", "Base64 Tool"));

    for i in 0..2u32 {
        let x = 16 + i as i16 * 110;
        win.fill(x, 84, 102, 20,
                 if encode == (i == 0) { accent } else { ui::card_bg() });
        let label = if i == 0 { ui::l("1 编码", "1 Encode") }
                    else { ui::l("2 解码", "2 Decode") };
        win.text(x + 10, 88,
                 if encode == (i == 0) { ui::on_color(accent) } else { ui::dim() },
                 label);
    }

    ui::card(win, 16, 116, ui::cw() - 32, 52);
    win.text(28, 124, ui::dim(), ui::l("输入", "Input"));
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
    win.text(28, 144, ui::text(),
             core::str::from_utf8(&shown[..sn]).unwrap_or(""));

    ui::card(win, 16, 180, ui::cw() - 32, 56);
    win.text(28, 188, ui::dim(),
             if encode { "Base64" } else { ui::l("解码结果", "Decoded") });
    let mut ob = [0u8; OUT_MAX];
    let on = if encode {
        b64_encode(&input[..n], &mut ob)
    } else {
        b64_decode(&input[..n], &mut ob)
    };
    if on == 0 && !encode && n > 0 {
        win.text(28, 212, ui::danger(),
                 ui::l("非法 Base64 输入", "Invalid Base64 input"));
    } else {
        win.text(28, 212, ui::text(),
                 core::str::from_utf8(&ob[..on]).unwrap_or(""));
    }

    win.text(16, 246, if ok { ui::dim() } else { ui::danger() },
             if ok {
                 ui::l("RFC 向量自检 PASS", "RFC vectors selftest PASS")
             } else {
                 ui::l("RFC 向量自检 FAIL", "RFC vectors selftest FAIL")
             });
    win.text(16, CH - 26, ui::dim(),
             ui::l("键入文本 · 1/2 方向 · Back 删除 · C 清空 · Esc 退出",
                   "Type text  1/2 direction  Back delete  C clear  Esc quit"));
    win.invalidate();
}
