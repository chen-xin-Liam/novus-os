//! Novus OS - 调色板（软件全家桶新增）。
//!
//! R/G/B 三通道编辑器：Tab 切换通道，↑ ↓ ±8，← → ±1，显示 #RRGGBB
//! 与实时色块预览；同时显示系统强调色（ui::accent()）的 RGB 分解，
//! 方便与应用主题对色。纯 UI + 整数运算，无新增 syscall。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 300;

fn hex(v: u32, buf: &mut [u8]) -> &str {
    const D: &[u8; 16] = b"0123456789ABCDEF";
    buf[0] = D[((v >> 4) & 0xF) as usize];
    buf[1] = D[(v & 0xF) as usize];
    core::str::from_utf8(&buf[..2]).unwrap_or("00")
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] colorpick up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("调色板", "Color Picker"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut rgb: [u32; 3] = [64, 128, 192];
    let mut chan = 0usize;

    draw(&mut win, accent, rgb, chan);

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
                    } else if k == wm::KEY_TAB {
                        chan = (chan + 1) % 3;
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        rgb[chan] = (rgb[chan] + 8).min(255);
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        rgb[chan] = rgb[chan].saturating_sub(8);
                        redraw = true;
                    } else if k == wm::KEY_RIGHT {
                        rgb[chan] = (rgb[chan] + 1).min(255);
                        redraw = true;
                    } else if k == wm::KEY_LEFT {
                        rgb[chan] = rgb[chan].saturating_sub(1);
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
            draw(&mut win, accent, rgb, chan);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, rgb: [u32; 3], chan: usize) {
    let color = (rgb[0] << 16) | (rgb[1] << 8) | rgb[2];
    let mut rb = [0u8; 2];
    let names = [ui::l("红", "Red"), ui::l("绿", "Green"), ui::l("蓝", "Blue")];

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("调色板", "Color Picker"));

    /* 大色块预览。 */
    win.fill(16, 82, 120, 120, color);
    win.text(16, 210, ui::dim(), ui::l("预览", "Preview"));

    /* 十六进制与通道值。 */
    ui::card(win, 150, 82, ui::cw() - 166, 120);
    let mut line = ui::Buf::new();
    line.s("#").s(hex(rgb[0], &mut rb)).s(hex(rgb[1], &mut rb)).s(hex(rgb[2], &mut rb));
    win.text_big(162, 96, ui::text(), line.str());
    let mut y: i16 = 136;
    for i in 0..3u32 {
        let mut b = ui::Buf::new();
        b.s(names[i as usize]).s(": ").num(rgb[i as usize]);
        win.text(162, y, if chan == i as usize { accent } else { ui::dim() },
                 b.str());
        y += 20;
    }
    win.text(162, y, ui::dim(),
             ui::l("Tab 切通道 · ↑ ↓ ±8 · ← → ±1", "Tab channel  Up/Down ±8  Left/Right ±1"));

    /* 系统强调色分解。 */
    ui::card(win, 16, 232, ui::cw() - 32, 44);
    win.fill(28, 240, 28, 28, accent);
    let mut ab = ui::Buf::new();
    ab.s(ui::l("系统强调色 ", "Accent ")).s("#")
      .s(hex((accent >> 16) & 0xFF, &mut rb)).s(hex((accent >> 8) & 0xFF, &mut rb))
      .s(hex(accent & 0xFF, &mut rb));
    win.text(64, 246, ui::text(), ab.str());
    win.invalidate();
}
