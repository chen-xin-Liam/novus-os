//! Novus OS - 百分比计算（软件全家桶新增）。
//!
//! 三种模式（1/2/3）：X% of Y（Y 的百分之 X）、X is ?% of Y、
//! X±P%（增减）。←→ 调 X、↑↓ 调 Y（步进 1，Shift 10 倍暂缺），
//! 全部 i64 整数运算，无浮点。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 420;
const CH: i16 = 260;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] percent up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("百分比", "Percentage"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut mode = 0u32;
    let mut x: i64 = 20;
    let mut y: i64 = 500;

    draw(&mut win, accent, mode, x, y);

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
                    } else if k == b'3' as u32 {
                        mode = 2;
                        redraw = true;
                    } else if k == wm::KEY_RIGHT {
                        x += 1;
                        redraw = true;
                    } else if k == wm::KEY_LEFT {
                        x -= 1;
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        y += 1;
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        y -= 1;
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
            draw(&mut win, accent, mode, x, y);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, mode: u32, x: i64, y: i64) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("百分比", "Percentage"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("1/2/3 模式 · ←→ 调 X · ↑↓ 调 Y · Esc 退出",
                   "1/2/3 mode  L/R X  Up/Down Y  Esc quit"));

    let labels = [ui::l("1 X% of Y", "1 X% of Y"),
                  ui::l("2 X is ?% of Y", "2 X is ?% of Y"),
                  ui::l("3 Y ± X%", "3 Y +/- X%")];
    for i in 0..3u32 {
        let yy = 84 + i as i16 * 24;
        win.fill(16, yy, 150, 20,
                 if mode == i { accent } else { ui::card_bg() });
        win.text(26, yy + 4,
                 if mode == i { ui::on_color(accent) } else { ui::dim() },
                 labels[i as usize]);
    }

    ui::card(win, 16, 168, ui::cw() - 32, 60);
    let mut xb = [0u8; 12];
    let mut yb = [0u8; 12];
    let xs = ui::fmt_u32(x.unsigned_abs() as u32, &mut xb);
    let ys = ui::fmt_u32(y.unsigned_abs() as u32, &mut yb);
    let mut line = ui::Buf::new();
    if mode == 0 {
        line.s(xs).s("% of ").s(ys).s(" = ").num((x * y / 100) as u32);
    } else if mode == 1 {
        if y == 0 {
            line.s(ui::l("Y 为 0，无法计算", "Y is zero"));
        } else {
            line.s(xs).s(" / ").s(ys).s(" = ")
                .num(((x.abs() as i64 * 100 / y.abs()) as i32) as u32)
                .s("%");
        }
    } else {
        let r = y + y * x / 100;
        line.s(ys).s(if x >= 0 { " + " } else { " - " })
            .num(x.unsigned_abs() as u32).s("% = ").num(r.unsigned_abs() as u32);
    }
    win.text_big(28, 192, ui::text(), line.str());
    win.invalidate();
}
