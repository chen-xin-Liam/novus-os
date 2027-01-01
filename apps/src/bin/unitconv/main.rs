//! Novus OS - 单位换算（软件全家桶新增）。
//!
//! 四类常用换算（长度/质量/温度/数据），全部用整数定点运算，不依赖
//! 浮点或 libc：1 长度、2 质量、3 温度、4 数据切换类别；← → 调整
//! 输入值（±1，按住连发）；↑ ↓ 选择目标单位；C 清零；Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 420;
const CH: i16 = 300;

const LEN: [&str; 4] = ["m", "km", "ft", "mi"];
const MAS: [&str; 4] = ["kg", "g", "lb", "oz"];
const TMP: [&str; 3] = ["C", "F", "K"];
const DAT: [&str; 4] = ["B", "KiB", "MiB", "GiB"];
const CATS: [&str; 4] = ["长度", "质量", "温度", "数据"];

/// Convert `v` (in thousandths of the category's base unit) from unit
/// `from` to unit `to`, returning thousandths of `to`.
fn convert(cat: u32, v: i64, from: u32, to: u32) -> i64 {
    if cat == 2 { /* temperature: base is millidegrees Celsius */
        let c = match from {
            0 => v,
            1 => (v - 32000) * 5 / 9,
            _ => v - 273150,
        };
        return match to {
            0 => c,
            1 => c * 9 / 5 + 32000,
            _ => c + 273150,
        };
    }
    /* Scale from `from` into the category's base unit (milli-base). */
    let base = match cat {
        0 => match from { /* base: millimetres */
            0 => v,
            1 => v * 1000000,
            2 => v * 304800 / 1000,
            _ => v * 1609344000 / 1000,
        },
        1 => match from { /* base: grams */
            0 => v * 1000,
            1 => v,
            2 => v * 453592 / 1000,
            _ => v * 28350 / 1000,
        },
        _ => match from { /* base: bytes */
            0 => v / 1000,
            1 => (v / 1000) * 1024,
            2 => (v / 1000) * 1048576,
            _ => (v / 1000) * 1073741824,
        },
    };
    match cat {
        0 => match to {
            0 => base,
            1 => base / 1000000,
            2 => base * 1000 / 304800,
            _ => base * 1000 / 1609344000,
        },
        1 => match to {
            0 => base / 1000,
            1 => base,
            2 => base * 1000 / 453592,
            _ => base * 1000 / 28350,
        },
        _ => match to {
            0 => base * 1000,
            1 => base * 1000 / 1024,
            2 => base * 1000 / 1048576,
            _ => base * 1000 / 1073741824,
        },
    }
}

fn units(cat: u32) -> &'static [&'static str] {
    match cat {
        0 => &LEN,
        1 => &MAS,
        2 => &TMP,
        _ => &DAT,
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] unitconv up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("单位换算", "Unit Converter"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut cat = 0u32;
    let mut to = 2u32;
    let mut input: i64 = 1000; /* 1.000 base unit */

    draw(&mut win, accent, cat, to, input);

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
                    } else if k >= b'1' as u32 && k <= b'4' as u32 {
                        let c = (k - b'1' as u32) as u32;
                        if c < 4 {
                            cat = c;
                            to = 1.min(units(cat).len() as u32 - 1);
                            redraw = true;
                        }
                    } else if k == wm::KEY_LEFT {
                        input = (input - 1000).max(-100000);
                        redraw = true;
                    } else if k == wm::KEY_RIGHT {
                        input = (input + 1000).min(100000);
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        let n = units(cat).len() as u32;
                        to = (to + n - 1) % n;
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        let n = units(cat).len() as u32;
                        to = (to + 1) % n;
                        redraw = true;
                    } else if k == b'C' as u32 || k == b'c' as u32 {
                        input = 0;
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
            draw(&mut win, accent, cat, to, input);
        }
        sys::sleep_ticks(1);
    }
}

fn fmt_fixed(v: i64, buf: &mut [u8]) -> &str {
    let neg = v < 0;
    let abs = if neg { -v } else { v };
    let whole = abs / 1000;
    let frac = abs % 1000;
    let mut n = 0usize;
    if neg && n < buf.len() { buf[n] = b'-'; n += 1; }
    let mut tmp = [0u8; 16];
    let mut tn = 0usize;
    if whole == 0 {
        tmp[tn] = b'0'; tn += 1;
    } else {
        let mut w = whole;
        while w > 0 && tn < tmp.len() {
            tmp[tn] = b'0' + (w % 10) as u8;
            w /= 10;
            tn += 1;
        }
    }
    while tn > 0 && n < buf.len() { buf[n] = tmp[tn - 1]; n += 1; tn -= 1; }
    if n + 4 < buf.len() {
        buf[n] = b'.'; n += 1;
        buf[n] = b'0' + (frac / 100) as u8; n += 1;
        buf[n] = b'0' + ((frac / 10) % 10) as u8; n += 1;
        buf[n] = b'0' + (frac % 10) as u8; n += 1;
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn draw(win: &mut wm::Win, accent: u32, cat: u32, to: u32, input: i64) {
    let u = units(cat);
    let out = convert(cat, input, 0, to);
    let mut ib = [0u8; 24];
    let mut ob = [0u8; 24];

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 76, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("单位换算", "Unit Converter"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("1-4 类别 · ← → 数值 · ↑ ↓ 目标 · C 清零 · Esc 退出",
                   "1-4 category  L/R value  U/D target  C clear  Esc quit"));

    for i in 0..4u32 {
        let x = 16 + i as i16 * 96;
        win.fill(x, 88, 88, 22,
                 if cat == i { accent } else { ui::card_bg() });
        win.text(x + 10, 92,
                 if cat == i { ui::on_color(accent) } else { ui::dim() },
                 CATS[i as usize]);
    }

    ui::card(win, 16, 122, ui::cw() - 32, 132);
    win.text(28, 134, ui::dim(), ui::l("输入", "Input"));
    let mut line = ui::Buf::new();
    line.s(fmt_fixed(input, &mut ib)).s(" ").s(u[0]);
    win.text_big(28, 158, ui::text(), line.str());

    win.text(28, 190, ui::dim(), ui::l("结果", "Result"));
    let mut line2 = ui::Buf::new();
    line2.s(fmt_fixed(out, &mut ob)).s(" ").s(u[to as usize]);
    win.text_big(28, 212, accent, line2.str());

    win.invalidate();
}
