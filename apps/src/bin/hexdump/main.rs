//! Novus OS - 十六进制工具（软件全家桶新增）。
//!
//! 键入 ASCII 文本，实时按 16 字节/行显示十六进制与右侧 ASCII 列
//! （不可打印字符显示点）。Back 删除、C 清空、Esc 退出。支持
//! UTF-8：十六进制按字节、ASCII 列按可打印判定。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 520;
const CH: i16 = 330;
const INPUT_MAX: usize = 64;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] hexdump up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("十六进制工具", "Hexdump"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut input = [0u8; INPUT_MAX];
    let mut n = 0usize;

    draw(&mut win, accent, &input, n);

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
                    } else if (0x20..=0x7E).contains(&k) && n < INPUT_MAX {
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
            draw(&mut win, accent, &input, n);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, input: &[u8], n: usize) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent),
                 ui::l("十六进制工具", "Hexdump"));
    let mut sb = ui::Buf::new();
    sb.s(ui::l("字节数 ", "Bytes ")).num(n as u32);
    win.text(240, 28, ui::on_color(accent), sb.str());

    ui::card(win, 16, 78, ui::cw() - 32, 56);
    win.text(28, 86, ui::dim(), ui::l("输入", "Input"));
    win.text(28, 106, ui::text(),
             core::str::from_utf8(&input[..n]).unwrap_or(""));

    /* 十六进制区：16 字节/行。 */
    ui::card(win, 16, 148, ui::cw() - 32, 130);
    win.text(28, 156, ui::dim(),
             "Offset  00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F  |ASCII|");
    let mut y: i16 = 176;
    let mut base = 0usize;
    while base < n.max(1) && y < 268 {
        let mut line = ui::Buf::new();
        let mut hex = [0u8; 2];
        const D: &[u8; 16] = b"0123456789ABCDEF";
        /* 行号。 */
        line.s(hex_digit((base >> 12) as u32, D)).s(hex_digit((base >> 8) as u32, D))
            .s(hex_digit((base >> 4) as u32, D)).s(hex_digit(base as u32, D))
            .s("  ");
        let mut ascii_n = 0usize;
        for k in 0..16usize {
            if base + k < n {
                let b = input[base + k];
                line.s(hex_digit((b >> 4) as u32, D)).s(hex_digit((b & 0xF) as u32, D)).s(" ");
                if b >= 0x20 && b < 0x7F {
                    ascii_n = k; /* 记录最后可打印位置 */
                }
            } else {
                line.s("   ");
            }
        }
        line.s(" ");
        for k in 0..16usize {
            if base + k < n {
                let b = input[base + k];
                if b >= 0x20 && b < 0x7F {
                    line.s(core::str::from_utf8(&[b]).unwrap_or("."));
                } else {
                    line.s(".");
                }
            }
        }
        let _ = ascii_n;
        win.text(24, y, ui::text(), line.str());
        y += 16;
        base += 16;
    }

    win.text(16, CH - 22, ui::dim(),
             ui::l("键入文本 · Back 删除 · C 清空 · Esc 退出",
                   "Type text  Back delete  C clear  Esc quit"));
    win.invalidate();
}

fn hex_digit(v: u32, d: &[u8; 16]) -> &'static str {
    const H: &str = "0123456789ABCDEF";
    match (v & 0xF) as usize {
        0 => "0", 1 => "1", 2 => "2", 3 => "3", 4 => "4", 5 => "5", 6 => "6",
        7 => "7", 8 => "8", 9 => "9", 10 => "A", 11 => "B", 12 => "C",
        13 => "D", 14 => "E", _ => "F",
    }
}
