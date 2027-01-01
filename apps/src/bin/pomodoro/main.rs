//! Novus OS - 番茄钟（软件全家桶新增）。
//!
//! 25 分钟专注 + 5 分钟休息自动循环：空格 开始/暂停，R 重置整轮，
//! Esc 退出。每个阶段结束打串口取证行（[APP] pomodoro work/break
//! done），第 4 轮后休息加长到 15 分钟。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 260;
const WORK: u64 = 25 * 6000;
const BREAK: u64 = 5 * 6000;
const LONG: u64 = 15 * 6000;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] pomodoro up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("番茄钟", "Pomodoro"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut left: u64 = WORK;
    let mut working = true;
    let mut round: u32 = 1;
    let mut running = false;
    let mut done_work: u32 = 0;

    draw(&mut win, accent, left, working, round, running, done_work);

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
                        left = WORK;
                        working = true;
                        round = 1;
                        running = false;
                        done_work = 0;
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
        if running && left > 0 {
            left -= 1;
            redraw = true;
            if left == 0 {
                if working {
                    done_work += 1;
                    sys::write(b"[APP] pomodoro work done\n");
                    let long = done_work % 4 == 0;
                    left = if long { LONG } else { BREAK };
                    working = false;
                } else {
                    sys::write(b"[APP] pomodoro break done\n");
                    left = WORK;
                    working = true;
                    round += 1;
                }
            }
        }
        if redraw {
            draw(&mut win, accent, left, working, round, running, done_work);
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, left: u64, working: bool,
        round: u32, running: bool, done_work: u32) {
    let secs = left / 100;
    let m = secs / 60;
    let s = secs % 60;
    let mut tb = [0u8; 10];
    let mut n = 0usize;
    if m < 10 { tb[n] = b'0'; n += 1; }
    n += ui::fmt_u32(m as u32, &mut tb[n..]).len();
    if n < tb.len() { tb[n] = b':'; n += 1; }
    if n + 2 <= tb.len() {
        tb[n] = b'0' + (s / 10) as u8;
        tb[n + 1] = b'0' + (s % 10) as u8;
        n += 2;
    }

    win.clear();
    let head = if working { accent } else { 0x43A047 };
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, head);
    win.text_big(20, 20, ui::on_color(head),
                 if working { ui::l("专注中", "FOCUS") }
                 else { ui::l("休息中", "BREAK") });

    ui::card(win, 16, 82, ui::cw() - 32, 76);
    win.text(28, 94, ui::dim(),
             if running { ui::l("运行中", "RUNNING") } else { ui::l("已暂停", "PAUSED") });
    win.text_big(28, 118, ui::text(), core::str::from_utf8(&tb[..n]).unwrap_or(""));
    let mut rb = ui::Buf::new();
    rb.s(ui::l("第 ", "Round ")).num(round).s(" 轮");
    win.text(220, 118, ui::dim(), rb.str());

    ui::card(win, 16, 172, ui::cw() - 32, 44);
    let mut b = ui::Buf::new();
    b.s(ui::l("已完成专注: ", "Completed focus: ")).num(done_work)
     .s(ui::l(" 段", " session(s)"));
    win.text(28, 182, ui::text(), b.str());
    win.text(28, 202, ui::dim(),
             ui::l("25 分专注 + 5 分休息，每 4 轮长休 15 分", "25/5, long break every 4th"));

    win.text(16, CH - 24, ui::dim(),
             ui::l("空格 开始/暂停 · R 重置 · Esc 退出",
                   "Space start/pause  R reset  Esc quit"));
    win.invalidate();
}
