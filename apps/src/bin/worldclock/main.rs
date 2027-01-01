//! Novus OS - 世界时钟（软件全家桶新增）。
//!
//! 七个城市的本地时间全部由内核 RTC 派生：sys::localtime() 给出当前
//! 时区的本地时间，sys::tz_hours() 给出当前时区偏移，城市时间 =
//! 本地时间 + (城市偏移 - 当前偏移)，跨日以 ±1d 标注。← → 选城市，
//! 回车把系统时区设为该城市（sys::tz_set，真实生效），R 刷新，
//! Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 420;
const CH: i16 = 330;

struct City {
    name: &'static str,
    en: &'static str,
    hours: i64,
}

const CITIES: [City; 7] = [
    City { name: "北京", en: "Beijing", hours: 8 },
    City { name: "东京", en: "Tokyo", hours: 9 },
    City { name: "莫斯科", en: "Moscow", hours: 3 },
    City { name: "伦敦", en: "London", hours: 0 },
    City { name: "纽约", en: "New York", hours: -5 },
    City { name: "洛杉矶", en: "Los Angeles", hours: -8 },
    City { name: "悉尼", en: "Sydney", hours: 10 },
];

/// Wrap an hour offset into 0..24 with a day-shift indicator.
fn city_time(base: &sys::LocalTime, delta_hours: i64) -> (u8, u8, u8, i64) {
    let mut total = base.hour as i64 + delta_hours;
    let mut day_shift: i64 = 0;
    while total < 0 {
        total += 24;
        day_shift -= 1;
    }
    while total >= 24 {
        total -= 24;
        day_shift += 1;
    }
    (total as u8, base.minute, base.second, day_shift)
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] worldclock up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("世界时钟", "World Clock"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut sel = 0usize;

    draw(&mut win, accent, sel, sys_port);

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
                    } else if k == wm::KEY_LEFT {
                        sel = (sel + CITIES.len() - 1) % CITIES.len();
                        redraw = true;
                    } else if k == wm::KEY_RIGHT {
                        sel = (sel + 1) % CITIES.len();
                        redraw = true;
                    } else if k == wm::KEY_ENTER as u32 {
                        /* 回车：把系统时区真实设为所选城市。 */
                        let _ = sys::tz_set(CITIES[sel].hours);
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
        /* 每秒重画一次（秒针跳动由 localtime().second 变化驱动）。 */
        redraw = true;
        if redraw {
            draw(&mut win, accent, sel, sys_port);
        }
        sys::sleep_ticks(10);
    }
}

fn draw(win: &mut wm::Win, accent: u32, sel: usize, sys_port: u64) {
    let now = sys::localtime();
    let tz = sys::tz_hours().unwrap_or(0);

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 76, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("世界时钟", "World Clock"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("← → 选城市 · 回车设为系统时区 · Esc 退出",
                   "Left/Right city  Enter set TZ  Esc quit"));

    let mut y: i16 = 96;
    for (i, c) in CITIES.iter().enumerate() {
        let selected = i == sel;
        if selected {
            win.fill(12, y - 4, ui::cw() - 24, 28, ui::card_bg());
        }
        match now.as_ref() {
            Some(t) => {
                let (h, m, sec, shift) = city_time(t, c.hours - tz);
                let mut line = ui::Buf::new();
                line.s(if selected { "> " } else { "  " }).s(c.name)
                    .s(" ").s(c.en).col(22);
                if h < 10 { line.s("0"); }
                line.num(h as u32).s(":");
                if m < 10 { line.s("0"); }
                line.num(m as u32).s(":");
                if sec < 10 { line.s("0"); }
                line.num(sec as u32);
                if shift != 0 {
                    line.s(" ").num(shift.abs() as u32).s("d");
                }
                win.text(20, y, if selected { ui::text() } else { ui::dim() },
                         line.str());
            }
            None => {
                win.text(20, y, ui::dim(), c.en);
            }
        }
        y += 30;
    }

    if let Some(t) = now.as_ref() {
        let mut b = ui::Buf::new();
        b.s(ui::l("本地 ", "Local: ")).num(t.year as u32).s("-")
         .num(t.month as u32).s("-").num(t.day as u32).s(" ")
         .num(t.hour as u32).s(":").num(t.minute as u32)
         .s("  UTC").s(if tz >= 0 { "+" } else { "" }).num(tz.abs() as u32);
        win.text(16, CH - 30, ui::dim(), b.str());
    }
    let _ = sys_port;
    win.invalidate();
}
