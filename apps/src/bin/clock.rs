//! Novus OS - 时钟。
//!
//! 四页：数字时钟（RTC 本地时间）、秒表（tick 计时，10ms 精度）、
//! 倒计时计时器、世界时钟（以系统时区为基准推算几个城市）。
//! 无 alloc，全部静态状态。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 360;

const TAB_CLOCK: u8 = 0;
const TAB_SW: u8 = 1;
const TAB_TIMER: u8 = 2;
const TAB_WORLD: u8 = 3;

const TABS: [(&str, u8); 4] = [
    ("时钟", TAB_CLOCK), ("秒表", TAB_SW), ("计时器", TAB_TIMER), ("世界时钟", TAB_WORLD),
];

const CITYS: [(&str, i64); 6] = [
    ("UTC", 0),
    ("伦敦", 0),
    ("纽约", -5),
    ("东京", 9),
    ("悉尼", 11),
    ("柏林", 1),
];

const WEEKDAYS: [&str; 7] = ["星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"];

struct State {
    tab: u8,
    /* 秒表 */
    sw_running: bool,
    sw_ticks: u64,
    /* 计时器 */
    timer_set_ticks: u64,
    timer_left_ticks: i64,
    timer_running: bool,
    timer_done: bool,
}

impl State {
    fn new() -> State {
        State {
            tab: TAB_CLOCK, sw_running: false, sw_ticks: 0,
            timer_set_ticks: 300 * 100, timer_left_ticks: 300 * 100,
            timer_running: false, timer_done: false,
        }
    }
}

/* tick 数 -> "MM:SS.hh" 或 "HH:MM:SS"。 */
fn fmt_ticks(t: u64, show_hms: bool, buf: &mut [u8]) -> &str {
    let mut n = 0;
    let mut put = |v: u64, pad: bool, sep: u8, buf: &mut [u8], n: &mut usize| {
        let d0 = b'0' + (v % 10) as u8;
        let d1 = b'0' + ((v / 10) % 10) as u8;
        if pad && *n < buf.len() {
            buf[*n] = d1; *n += 1;
        }
        if *n < buf.len() {
            buf[*n] = d0; *n += 1;
        }
        if sep != 0 && *n < buf.len() {
            buf[*n] = sep; *n += 1;
        }
    };
    if show_hms {
        put(t / 360000 % 100, true, 0, buf, &mut n);
        put(t / 6000 % 60, true, b':', buf, &mut n);
        put(t / 100 % 60, true, 0, buf, &mut n);
    } else {
        put(t / 6000 % 60, true, 0, buf, &mut n);
        put(t / 100 % 60, true, b':', buf, &mut n);
        put(t % 100, true, 0, buf, &mut n);
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("0")
}

/* 时分秒 -> "HH:MM:SS"。 */
fn fmt_hms(h: u8, m: u8, s: u8, buf: &mut [u8]) -> &str {
    buf[0] = b'0' + h / 10; buf[1] = b'0' + h % 10;
    buf[2] = b':';
    buf[3] = b'0' + m / 10; buf[4] = b'0' + m % 10;
    buf[5] = b':';
    buf[6] = b'0' + s / 10; buf[7] = b'0' + s % 10;
    core::str::from_utf8(&buf[..8]).unwrap_or("00:00:00")
}

fn tab_rect(i: usize) -> (i16, i16, i16, i16) {
    (14 + (i as i16) * 108, 56, 100, 26)
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("时钟", "Clock"),
             ui::l("RTC 本地时间", "RTC local time"));
    for (i, (name, kind)) in TABS.iter().enumerate() {
        let (x, y, w, h) = tab_rect(i);
        if st.tab == *kind {
            ui::button(win, x, y, w, h, name, accent);
        } else {
            ui::ghost(win, x, y, w, h, name);
        }
    }
    let cx = ui::content_x();
    match st.tab {
        TAB_CLOCK => {
            if let Some(t) = sys::localtime() {
                let mut hb = [0u8; 10];
                let hh = fmt_hms(t.hour, t.minute, t.second, &mut hb);
                win.text_big(cx, 130, ui::text(), hh);
                let wd = WEEKDAYS.get((t.weekday % 7) as usize).copied().unwrap_or("");
                let mut buf = [0u8; 64];
                let mut n = 0;
                for &c in ui::l("日期 ", "Date ").as_bytes() {
                    if n < buf.len() { buf[n] = c; n += 1; }
                }
                let mut nb = [0u8; 12];
                let nums = ui::fmt_u32(
                    (t.year as u32) * 10000 + (t.month as u32) * 100 + t.day as u32,
                    &mut nb,
                );
                for &c in nums.as_bytes() { if n < buf.len() { buf[n] = c; n += 1; } }
                win.text(cx, 170, ui::dim(), core::str::from_utf8(&buf[..n]).unwrap_or(""));
                win.text(cx + 120, 170, ui::dim(), wd);
            } else {
                win.text(cx, 130, ui::danger(), ui::l("RTC 不可用", "RTC unavailable"));
            }
        }
        TAB_SW => {
            let mut sb = [0u8; 16];
            let s = fmt_ticks(st.sw_ticks, false, &mut sb);
            win.text_big(cx, 130, ui::text(), s);
            let (bx, by, bw, bh) = (cx, 200, 96, 30);
            if st.sw_running {
                ui::button(win, bx, by, bw, bh, ui::l("停止", "Stop"), ui::danger());
            } else {
                ui::button(win, bx, by, bw, bh, ui::l("开始", "Start"), accent);
            }
            ui::ghost(win, bx + bw + 10, by, bw, bh, ui::l("清零", "Reset"));
        }
        TAB_TIMER => {
            let mut sb = [0u8; 16];
            let left = if st.timer_left_ticks < 0 { 0 } else { st.timer_left_ticks as u64 };
            let s = fmt_ticks(left, false, &mut sb);
            win.text_big(cx, 130,
                         if st.timer_done { ui::danger() } else { ui::text() }, s);
            if st.timer_done {
                win.text(cx, 168, ui::danger(), ui::l("时间到！", "Time is up!"));
            }
            let (bx, by, bw, bh) = (cx, 200, 96, 30);
            if st.timer_running {
                ui::button(win, bx, by, bw, bh, ui::l("暂停", "Pause"), ui::danger());
            } else {
                ui::button(win, bx, by, bw, bh, ui::l("开始", "Start"), accent);
            }
            ui::ghost(win, bx + bw + 10, by, bw, bh, ui::l("重置", "Reset"));
            /* 预设。 */
            const PRESETS: [(&str, u64); 4] = [
                ("1 分", 60), ("3 分", 180), ("5 分", 300), ("10 分", 600),
            ];
            for (i, (name, secs)) in PRESETS.iter().enumerate() {
                ui::ghost(win, cx + (i as i16) * 104, 246, 96, 28, name);
            }
        }
        _ => {
            let local = sys::localtime();
            let tz = sys::tz_hours().unwrap_or(8);
            let mut y = 120;
            for (name, off) in CITYS.iter() {
                let mut hb = [0u8; 10];
                let s = match &local {
                    Some(t) => {
                        /* UTC 分钟数 = 本地 - 时区，再叠加城市偏移。 */
                        let mut lm = t.hour as i64 * 3600 + t.minute as i64 * 60;
                        lm += (off - tz) * 3600;
                        let mut day_off = 0i64;
                        while lm < 0 { lm += 86400; day_off -= 1; }
                        while lm >= 86400 { lm -= 86400; day_off += 1; }
                        let h = (lm / 3600) as u8;
                        let _ = t.year;
                        let m = ((lm % 3600) / 60) as u8;
                        let base = fmt_hms(h, m, t.second, &mut hb);
                        if day_off == 0 {
                            base
                        } else if day_off > 0 {
                            "+1天"
                        } else {
                            "-1天"
                        }
                    }
                    None => "--:--:--",
                };
                win.text(cx, y, ui::text(), name);
                win.text(cx + 120, y, ui::dim(), s);
                y += 26;
            }
        }
    }
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] clock up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("时钟", "Clock"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut st = State::new();
    let mut last_second = 0xFF;
    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    let mut handled = false;
                    for (i, (_, kind)) in TABS.iter().enumerate() {
                        if ui::inside(tab_rect(i), mx, my) {
                            st.tab = *kind;
                            handled = true;
                        }
                    }
                    match st.tab {
                        TAB_SW => {
                            if ui::inside((ui::content_x(), 200, 96, 30), mx, my) {
                                st.sw_running = !st.sw_running;
                                handled = true;
                            } else if ui::inside((ui::content_x() + 106, 200, 96, 30), mx, my) {
                                st.sw_ticks = 0;
                                st.sw_running = false;
                                handled = true;
                            }
                        }
                        TAB_TIMER => {
                            if ui::inside((ui::content_x(), 200, 96, 30), mx, my) {
                                if st.timer_running {
                                    st.timer_running = false;
                                } else if st.timer_left_ticks > 0 {
                                    st.timer_running = true;
                                    st.timer_done = false;
                                }
                                handled = true;
                            } else if ui::inside((ui::content_x() + 106, 200, 96, 30), mx, my) {
                                st.timer_running = false;
                                st.timer_done = false;
                                st.timer_left_ticks = st.timer_set_ticks as i64;
                                handled = true;
                            } else {
                                const PRESETS: [u64; 4] = [60, 180, 300, 600];
                                for (i, secs) in PRESETS.iter().enumerate() {
                                    if ui::inside((ui::content_x() + (i as i16) * 104, 246, 96, 28),
                                                  mx, my) {
                                        st.timer_set_ticks = secs * 100;
                                        st.timer_left_ticks = (*secs * 100) as i64;
                                        st.timer_running = false;
                                        st.timer_done = false;
                                        handled = true;
                                    }
                                }
                            }
                        }
                        _ => {}
                    }
                    if handled {
                        redraw = true;
                    }
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => {
                    win.destroy();
                    sys::exit(0);
                }
                _ => {}
            }
        }
        /* 每 tick 推进计时。 */
        if st.sw_running {
            st.sw_ticks += 1;
            redraw = true;
        }
        if st.timer_running {
            st.timer_left_ticks -= 1;
            if st.timer_left_ticks <= 0 {
                st.timer_left_ticks = 0;
                st.timer_running = false;
                st.timer_done = true;
            }
            redraw = true;
        }
        if st.tab == TAB_CLOCK || st.tab == TAB_WORLD {
            if let Some(t) = sys::localtime() {
                if t.second != last_second {
                    last_second = t.second;
                    redraw = true;
                }
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
