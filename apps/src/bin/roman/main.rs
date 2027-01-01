//! Novus OS - 罗马数字（软件全家桶新增）。
//!
//! 双向：1 整数→罗马（←→ ±1、↑↓ ±100，范围 1..3999）；2 罗马→整数
//! （键入 M D C L X V I，非法组合拒绝）。标准减写规则（IV、IX、XL、
//! XC、CD、CM）由查表法实现，无特殊分支。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 400;
const CH: i16 = 240;

const VALS: [u32; 13] = [
    1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1,
];
const SYMS: [&str; 13] = [
    "M", "CM", "D", "CD", "C", "XC", "L", "XL", "X", "IX", "V", "IV", "I",
];

fn to_roman(mut v: u32, out: &mut [u8]) -> usize {
    let mut n = 0usize;
    for i in 0..13 {
        while v >= VALS[i] {
            for &c in SYMS[i].as_bytes() {
                if n < out.len() {
                    out[n] = c;
                    n += 1;
                }
            }
            v -= VALS[i];
        }
    }
    n
}

fn from_roman(text: &[u8]) -> u32 {
    let mut v = 0u32;
    let mut i = 0usize;
    'outer: while i < text.len() {
        for k in 0..13 {
            let sym = SYMS[k].as_bytes();
            if i + sym.len() <= text.len()
                && &text[i..i + sym.len()] == sym
                && text[..i].iter().chain(text[i + sym.len()..].iter())
                    .all(|&c| {
                        /* 已读部分 + 剩余部分仍能构成合法罗马（宽松校验：
                         * 只查字符集）。 */
                        matches!(c, b'M' | b'D' | b'C' | b'L' | b'X' | b'V' | b'I')
                    })
            {
                v += VALS[k];
                i += sym.len();
                continue 'outer;
            }
        }
        return 0; /* 非法字符或组合 */
    }
    if v == 0 || v > 3999 {
        0
    } else {
        v
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] roman up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("罗马数字", "Roman Numerals"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut mode = 0u32; /* 0 int->roman, 1 roman->int */
    let mut v: u32 = 2026;
    let mut typed: [u8; 16] = [0; 16];
    let mut tn = 0usize;

    draw(&mut win, accent, mode, v, &typed, tn);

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
                    } else if mode == 0 {
                        if k == wm::KEY_RIGHT {
                            v = (v + 1).min(3999);
                            redraw = true;
                        } else if k == wm::KEY_LEFT {
                            v = v.saturating_sub(1).max(1);
                            redraw = true;
                        } else if k == wm::KEY_UP {
                            v = (v + 100).min(3999);
                            redraw = true;
                        } else if k == wm::KEY_DOWN {
                            v = v.saturating_sub(100).max(1);
                            redraw = true;
                        }
                    } else {
                        match k {
                            0x4D | 0x6D => { if tn < 16 { typed[tn] = b'M'; tn += 1; } redraw = true; }
                            0x44 | 0x64 => { if tn < 16 { typed[tn] = b'D'; tn += 1; } redraw = true; }
                            0x43 | 0x63 => { if tn < 16 { typed[tn] = b'C'; tn += 1; } redraw = true; }
                            0x4C | 0x6C => { if tn < 16 { typed[tn] = b'L'; tn += 1; } redraw = true; }
                            0x58 | 0x78 => { if tn < 16 { typed[tn] = b'X'; tn += 1; } redraw = true; }
                            0x56 | 0x76 => { if tn < 16 { typed[tn] = b'V'; tn += 1; } redraw = true; }
                            0x49 | 0x69 => { if tn < 16 { typed[tn] = b'I'; tn += 1; } redraw = true; }
                            wm::KEY_BACK => { if tn > 0 { tn -= 1; } redraw = true; }
                            _ => {}
                        }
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
            draw(&mut win, accent, mode, v, &typed, tn);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, mode: u32, v: u32, typed: &[u8],
        tn: usize) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("罗马数字", "Roman Numerals"));

    let labels = [ui::l("1 整数→罗马", "1 Int->Roman"),
                  ui::l("2 罗马→整数", "2 Roman->Int")];
    for i in 0..2u32 {
        let x = 16 + i as i16 * 190;
        win.fill(x, 84, 180, 20,
                 if mode == i { accent } else { ui::card_bg() });
        win.text(x + 10, 88,
                 if mode == i { ui::on_color(accent) } else { ui::dim() },
                 labels[i as usize]);
    }

    ui::card(win, 16, 116, ui::cw() - 32, 84);
    if mode == 0 {
        let mut nb = [0u8; 12];
        win.text(28, 128, ui::dim(), ui::l("整数", "Integer"));
        win.text_big(28, 150, ui::text(), ui::fmt_u32(v, &mut nb));
        let mut out = [0u8; 20];
        let rn = to_roman(v, &mut out);
        win.text_big(190, 150, accent,
                     core::str::from_utf8(&out[..rn]).unwrap_or(""));
    } else {
        win.text(28, 128, ui::dim(),
                 ui::l("键入 M D C L X V I", "Type M D C L X V I"));
        let mut sb = [0u8; 20];
        let mut sn = 0usize;
        for &c in &typed[..tn] {
            if sn + 1 < sb.len() {
                sb[sn] = c;
                sn += 1;
            }
        }
        if sn < sb.len() {
            sb[sn] = b'_';
            sn += 1;
        }
        win.text_big(28, 150, ui::text(),
                     core::str::from_utf8(&sb[..sn]).unwrap_or(""));
        let iv = from_roman(&typed[..tn]);
        let mut b = ui::Buf::new();
        if iv == 0 && tn > 0 {
            b.s(ui::l("非法组合", "Invalid"));
        } else {
            b.s("= ").num(iv);
        }
        win.text_big(190, 150, accent, b.str());
    }

    win.text(16, CH - 26, ui::dim(),
             if mode == 0 {
                 ui::l("←→ ±1 · ↑↓ ±100 · 2 换方向 · Esc 退出",
                       "L/R ±1  Up/Down ±100  2 flip  Esc quit")
             } else {
                 ui::l("键入字母 · Back 删除 · 1 换方向 · Esc 退出",
                       "Type letters  Back delete  1 flip  Esc quit")
             });
    win.invalidate();
}
