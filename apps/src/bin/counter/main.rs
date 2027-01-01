//! Novus OS - 计数器（软件全家桶新增）。
//!
//! 大字计数板：↑/右 +1，↓/左 -1，Back ±10（方向跟随最后一步），
//! R 归零，Esc 退出。负数允许，越界饱和到 ±99999999。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 340;
const CH: i16 = 220;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] counter up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("计数器", "Counter"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut v: i64 = 0;
    let mut step: i64 = 1;

    draw(&mut win, accent, v);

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
                    } else if k == wm::KEY_UP || k == wm::KEY_RIGHT {
                        v = (v + step).min(99_999_999);
                        redraw = true;
                    } else if k == wm::KEY_DOWN || k == wm::KEY_LEFT {
                        v = (v - step).max(-99_999_999);
                        redraw = true;
                    } else if k == wm::KEY_BACK {
                        v += step * 9; /* 连同单击共 ±10 */
                        redraw = true;
                    } else if k == b'R' as u32 || k == b'r' as u32 {
                        v = 0;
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
            draw(&mut win, accent, v);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, v: i64) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("计数器", "Counter"));

    ui::card(win, 16, 84, ui::cw() - 32, 76);
    let neg = v < 0;
    let mag = if neg { -v } else { v };
    let mut b = ui::Buf::new();
    if neg {
        b.s("-");
    }
    b.num(mag as u32);
    win.text_big(28, 116, if v < 0 { ui::danger() } else { ui::text() },
                 b.str());

    win.text(16, CH - 26, ui::dim(),
             ui::l("↑↓←→ ±1 · Back ±10 · R 归零 · Esc 退出",
                   "Arrows ±1  Back ±10  R reset  Esc quit"));
    win.invalidate();
}
