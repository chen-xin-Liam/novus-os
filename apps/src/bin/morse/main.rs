//! Novus OS - 摩斯码（软件全家桶新增）。
//!
//! 文本 → 摩斯码（A-Z、0-9），点划用 · 和 − 渲染；解码方向（2）把
//! 点划串还原为字母。键入字母数字，Back 删除，C 清空，Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 300;
const INPUT_MAX: usize = 48;

/* A-Z、0-9 的摩斯表。 */
const MORSE: [&str; 36] = [
    ".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..", ".---",
    "-.-", ".-..", "--", "-.", "---", ".--.", "--.-", ".-.", "...", "-",
    "..-", "...-", ".--", "-..-", "-.--", "--..",
    "-----", ".----", "..---", "...--", "....-", ".....", "-....", "--...",
    "---..", "----.",
];

fn encode_char(c: u8) -> &'static str {
    match c {
        b'A'..=b'Z' => MORSE[(c - b'A') as usize],
        b'0'..=b'9' => MORSE[26 + (c - b'0') as usize],
        _ => "",
    }
}

fn decode_token(tok: &[u8]) -> u8 {
    for (i, m) in MORSE.iter().enumerate() {
        if m.as_bytes() == tok {
            if i < 26 {
                return b'A' + i as u8;
            }
            return b'0' + (i - 26) as u8;
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] morse up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("摩斯码", "Morse Code"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut input = [0u8; INPUT_MAX];
    let mut n = 0usize;
    let mut mode = 0u32; /* 0 编码 1 解码 */

    draw(&mut win, accent, &input, n, mode);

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
                        mode = 0;
                        redraw = true;
                    } else if k == b'2' as u32 {
                        mode = 1;
                        redraw = true;
                    } else if k == wm::KEY_BACK {
                        if n > 0 {
                            n -= 1;
                            input[n] = 0;
                        }
                        redraw = true;
                    } else if k == b'C' as u32 || k == b'c' as u32 {
                        input = [0; INPUT_MAX];
                        n = 0;
                        redraw = true;
                    } else if (0x20..=0x7E).contains(&k) && n + 1 < INPUT_MAX {
                        input[n] = k as u8;
                        n += 1;
                        input[n] = 0;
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
            draw(&mut win, accent, &input, n, mode);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, input: &[u8], n: usize, mode: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("摩斯码", "Morse Code"));
    win.text(20, 46, ui::on_color(accent),
             ui::l("1 编码（文本→码） · 2 解码（码→文本）",
                   "1 encode  2 decode"));

    ui::card(win, 16, 78, ui::cw() - 32, 52);
    win.text(28, 86, ui::dim(), ui::l("输入", "Input"));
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
    win.text(28, 106, ui::text(),
             core::str::from_utf8(&shown[..sn]).unwrap_or(""));

    ui::card(win, 16, 144, ui::cw() - 32, 108);
    win.text(28, 152, ui::dim(),
             if mode == 0 { "Morse" } else { ui::l("解码结果", "Decoded") });
    if mode == 0 {
        /* 编码：字母/数字 → · −，空格分词。 */
        let mut y: i16 = 174;
        let mut x: i16 = 28;
        for &c in &input[..n] {
            let up = c.to_ascii_uppercase();
            let m = encode_char(up);
            if c == b' ' {
                x += 8;
                continue;
            }
            if m.is_empty() {
                continue;
            }
            /* 用字符缓冲拼一条，超宽换行。 */
            let mut line = ui::Buf::new();
            for &d in m.as_bytes() {
                if x + 6 > ui::cw() - 40 {
                    win.text(28, y, ui::text(), line.str());
                    y += 18;
                    x = 28;
                    line = ui::Buf::new();
                }
                line.s(if d == b'.' { "\u{00b7}" } else { "\u{2212}" }).s(" ");
                x += 12;
            }
            line.s("   ");
            win.text(28, y, ui::text(), line.str());
            x += 40;
            if y > 210 {
                break;
            }
        }
    } else {
        /* 解码：以空格分 token，/ 分词。 */
        let mut out = ui::Buf::new();
        let mut tok: [u8; 8] = [0; 8];
        let mut tn = 0usize;
        for &c in &input[..n] {
            if c == b' ' || c == b'/' {
                if tn > 0 {
                    let ch = decode_token(&tok[..tn]);
                    if ch != 0 {
                        out.s(core::str::from_utf8(&[ch]).unwrap_or(""));
                    } else {
                        out.s("?");
                    }
                    tn = 0;
                }
                if c == b'/' {
                    out.s(" ");
                }
            } else if tn < 8 {
                tok[tn] = c;
                tn += 1;
            }
        }
        if tn > 0 {
            let ch = decode_token(&tok[..tn]);
            out.s(core::str::from_utf8(&[if ch != 0 { ch } else { b'?' }])
                .unwrap_or(""));
        }
        win.text(28, 176, ui::text(), out.str());
    }

    win.text(16, CH - 22, ui::dim(),
             ui::l("键入文本 · 1/2 方向 · Back 删除 · C 清空 · Esc 退出",
                   "Type text  1/2 direction  Back delete  C clear  Esc quit"));
    win.invalidate();
}
