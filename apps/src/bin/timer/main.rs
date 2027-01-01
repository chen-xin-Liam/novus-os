//! Novus OS - 倒计时器（软件全家桶新增）。
//!
//! 预设 1/3/5/10 分钟（按键 1/3/5/0），空格开始/暂停，R 归零，
//! Esc 退出。到零时全屏强调色闪烁三秒并在串口打 [APP] timer done
//! 取证行。计时基于调度器 100Hz 单调 tick，与秒表同源，无浮点。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 240;
const PRESETS: [u32; 4] = [1, 3, 5, 10];

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] timer up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("倒计时", "Timer"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut target: u64 = PRESETS[2] as u64 * 6000; /* 默认 5 分钟（tick） */
    let mut left: u64 = target;
    let mut running = false;
    let mut flash: u64 = 0;

    draw(&mut win, accent, left, target, running, flash);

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
                        if left > 0 {
                            running = !running;
                        }
                        redraw = true;
                    } else if k == b'R' as u32 as u32 || k == b'r' as u32 as u32 {
                        left = target;
                        running = false;
                        flash = 0;
                        redraw = true;
                    } else if k == b'1' as u32 as u32 || k == b'3' as u32 as u32
                           || k == b'5' as u32 as u32 || k == b'0' as u32 as u32 {
                        let mut m = if k == b'1' as u32 {
                            1u32
                        } else if k == b'3' as u32 {
                            3
                        } else if k == b'5' as u32 {
                            5
                        } else {
                            10
                        };
                        target = m as u64 * 6000;
                        left = target;
                        running = false;
                        flash = 0;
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
                running = false;
                flash = 300; /* 3 秒闪烁 */
                sys::write(b"[APP] timer done\n");
            }
        }
        if flash > 0 {
            flash -= 1;
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, left, target, running, flash);
        }
    }
}

fn fmt_time(ticks: u64, buf: &mut [u8]) -> &str {
    let secs = (ticks + 99) / 100; /* 向上取整秒 */
    let s = secs % 60;
    let mut m = secs / 60;
    let mut n = 0usize;
    let mut tmp = [0u8; 8];
    let mut tn = 0usize;

    if m == 0 {
        tmp[tn] = b'0';
        tn += 1;
    }
    while m > 0 && tn < tmp.len() {
        tmp[tn] = b'0' +  (m % 10) as u8;
        m /= 10;
        tn += 1;
    }
    while tn > 0 && n < buf.len() {
        buf[n] = tmp[tn - 1];
        n += 1;
        tn -= 1;
    }
    if n + 1 < buf.len() {
        buf[n] = b':';
        n += 1;
    }
    if n + 2 < buf.len() {
        buf[n] = b'0' +  (s / 10) as u8;
        n += 1;
        buf[n] = b'0' +  (s % 10) as u8;
        n += 1;
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn draw(win: &mut wm::Win, accent: u32, left: u64, target: u64,
        running: bool, flash: u64) {
    let mut tb = [0u8; 16];
    let mut pb = [0u8; 16];

    win.clear();
    let flashing = flash > 0 && flash % 60 < 30;
    let head = if flashing { ui::danger() } else { accent };
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, head);
    win.text_big(20, 20, ui::on_color(head),
                 if left == 0 { ui::l("时间到！", "Time's up!") }
                 else { ui::l("倒计时", "Timer") });

    ui::card(win, 16, 82, ui::cw() - 32, 84);
    win.text(28, 94, ui::dim(),
             if running { ui::l("运行中", "RUNNING") } else { ui::l("已暂停", "PAUSED") });
    win.text_big(28, 118, if left == 0 { ui::danger() } else { ui::text() },
                 fmt_time(left, &mut tb));
    if target > 0 {
        let mut b = ui::Buf::new();
        b.s(ui::l("目标 ", "Target: ")).s(fmt_time(target, &mut pb));
        win.text(200, 94, ui::dim(), b.str());
    }

    /* 预设行。 */
    for (i, m) in PRESETS.iter().enumerate() {
        let x = 16 + i as i16 * 90;
        let selected = target == *m as u64 * 6000;
        win.fill(x, 176, 82, 22, if selected { accent } else { ui::card_bg() });
        let mut b = ui::Buf::new();
        b.num(*m).s(" min");
        win.text(x + 10, 180,
                 if selected { ui::on_color(accent) } else { ui::dim() },
                 b.str());
    }

    win.text(16, CH - 26, ui::dim(),
             ui::l("1/3/5/0 预设 · 空格 开始/暂停 · R 归零 · Esc 退出",
                   "1/3/5/0 presets  Space start/pause  R reset  Esc quit"));
    win.invalidate();
}
