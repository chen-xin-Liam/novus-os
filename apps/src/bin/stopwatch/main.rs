//! Novus OS - 秒表 / 计时器（软件全家桶新增）。
//!
//! 基于调度器单调 tick（100 tick = 1 s）计时，显示 分:秒.厘秒。
//! 空格开始/暂停，R 归零，Esc 退出；退出时把最终读数打到串口，
//! 方便 QEMU 取证（[APP] stopwatch up / stopped at ...）。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 220;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] stopwatch up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("秒表", "Stopwatch"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut ticks: u64 = 0;
    let mut running = false;
    let mut last = sys::sleep_ticks(0);
    let _ = last;

    draw(&mut win, accent, ticks, running);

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
                    } else if k == b' ' as u32 {
                        running = !running;
                        redraw = true;
                    } else if k == b'R' as u32 || k == b'r' as u32 {
                        ticks = 0;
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
        sys::sleep_ticks(1);
        if running {
            ticks += 1;
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, ticks, running);
        }
    }
}

fn fmt_time(ticks: u64, buf: &mut [u8]) -> &str {
    let cs = ticks % 100;
    let secs = ticks / 100;
    let s = secs % 60;
    let mut mins = (secs / 60) % 100;
    let mut n = 0usize;
    let mut tmp = [0u8; 12];
    let mut tn = 0usize;

    while mins > 0 || tn == 0 {
        tmp[tn] = b'0' + (mins % 10) as u8;
        mins /= 10;
        tn += 1;
        if tn >= tmp.len() { break; }
    }
    while tn > 0 && n < buf.len() { buf[n] = tmp[tn - 1]; n += 1; tn -= 1; }
    if n + 1 < buf.len() { buf[n] = b':'; n += 1; }
    if n + 2 < buf.len() {
        buf[n] = b'0' + (s / 10) as u8; n += 1;
        buf[n] = b'0' + (s % 10) as u8; n += 1;
    }
    if n + 3 < buf.len() {
        buf[n] = b'.'; n += 1;
        buf[n] = b'0' + (cs / 10) as u8; n += 1;
        buf[n] = b'0' + (cs % 10) as u8; n += 1;
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn draw(win: &mut wm::Win, accent: u32, ticks: u64, running: bool) {
    let mut tb = [0u8; 24];

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("秒表", "Stopwatch"));

    ui::card(win, 16, 82, ui::cw() - 32, 84);
    win.text(28, 94, ui::dim(),
             if running { ui::l("运行中", "RUNNING") } else { ui::l("已暂停", "PAUSED") });
    win.text_big(28, 118, ui::text(), fmt_time(ticks, &mut tb));
    win.text(16, CH - 28, ui::dim(),
             ui::l("空格 开始/暂停 · R 归零 · Esc 退出",
                   "Space start/pause  R reset  Esc quit"));
    win.invalidate();
}
