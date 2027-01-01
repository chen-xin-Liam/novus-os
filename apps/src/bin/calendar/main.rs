//! Novus OS - 日历（软件全家桶新增）。
//!
//! 真实日期取自 sys::localtime()（内核 RTC + 时区），月历由 Gregorian
//! 历法算出（闰年、每月天数与 1 日星期均由 days_from_civil 推导，无硬
//! 编码表）。左右方向键翻月，T 回到今天，Esc 退出；今天用强调色高亮。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 390;
const MONTHS: [&str; 12] = [
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December",
];
const WDAYS: [&str; 7] = ["Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"];

/// Days since 1970-01-01 (Thursday), proleptic Gregorian calendar.
/// Hinnant's civil-from-days inverse, shifted by the Unix epoch.
fn days_from_civil(y: i64, m: u32, d: u32) -> i64 {
    let y = y - if m <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u64;
    let mp = if m > 2 { m - 3 } else { m + 9 } as u64;
    let doy = (153 * mp + 2) / 5 + d as u64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe as i64 - 719468
}

fn is_leap(y: u32) -> bool {
    (y % 4 == 0 && y % 100 != 0) || y % 400 == 0
}

fn month_days(y: u32, m: u32) -> u32 {
    match m {
        2 => if is_leap(y) { 29 } else { 28 },
        4 | 6 | 9 | 11 => 30,
        _ => 31,
    }
}

/// 0 = Sunday .. 6 = Saturday
fn weekday(y: u32, m: u32, d: u32) -> u32 {
    ((days_from_civil(y as i64, m, d) + 4) % 7) as u32
}

fn month_shift(y: &mut u32, m: &mut u32, delta: i32) {
    let mut v = (*y as i64) * 12 + (*m as i64 - 1) + delta as i64;
    if v < 0 {
        v = 0;
    }
    *y = (v / 12) as u32;
    *m = (v % 12 + 1) as u32;
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] calendar up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let today = sys::localtime();
    let (ty, tm, td) = match today {
        Some(t) => (t.year as u32, t.month as u32, t.day as u32),
        None => (2026, 1, 1),
    };
    let mut year = ty;
    let mut month = tm;

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("日历", "Calendar"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    draw(&mut win, accent, year, month, ty, tm, td);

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
                        month_shift(&mut year, &mut month, -1);
                        redraw = true;
                    } else if k == wm::KEY_RIGHT {
                        month_shift(&mut year, &mut month, 1);
                        redraw = true;
                    } else if k == b'T' as u32 || k == b't' as u32 {
                        year = ty;
                        month = tm;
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
            draw(&mut win, accent, year, month, ty, tm, td);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, year: u32, month: u32,
        ty: u32, tm: u32, td: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());

    /* 头部：年份与月份。 */
    win.fill(0, 0, ui::cw(), 76, accent);
    let mut title = ui::Buf::new();
    title.s(MONTHS[(month - 1) as usize]).s(" ").num(year);
    win.text_big(20, 20, ui::on_color(accent), title.str());
    win.text(20, 52, ui::on_color(accent),
             ui::l("← → 翻月 · T 回到今天 · Esc 退出",
                   "Left/Right: month  T: today  Esc: quit"));

    /* 星期表头。 */
    let left: i16 = 18;
    let cell_w: i16 = 60;
    let head_y: i16 = 92;
    for (i, wd) in WDAYS.iter().enumerate() {
        let x = left + i as i16 * cell_w;
        win.fill(x, head_y, cell_w - 4, 24, ui::card_bg());
        win.text(x + 14, head_y + 4, ui::dim(), wd);
    }

    /* 六行七列日期格。 */
    let first = weekday(year, month, 1);
    let count = month_days(year, month);
    let grid_y: i16 = head_y + 32;
    let cell_h: i16 = 36;
    let mut day: u32 = 1;
    let mut row = 0u32;

    while row < 6 {
        let mut col = 0u32;
        while col < 7 {
            let x = left + col as i16 * cell_w;
            let y = grid_y + row as i16 * cell_h;
            let in_month = row * 7 + col >= first && day <= count;

            if in_month {
                let is_today = year == ty && month == tm && day == td;
                if is_today {
                    win.fill(x, y, cell_w - 4, cell_h - 3, accent);
                } else {
                    win.fill(x, y, cell_w - 4, cell_h - 3, ui::card_bg());
                }
                let mut label = ui::Buf::new();
                label.num(day);
                win.text(x + 14, y + 8,
                         if is_today { ui::on_color(accent) } else { ui::text() },
                         label.str());
                day += 1;
            } else {
                win.fill(x, y, cell_w - 4, cell_h - 3, ui::bg());
            }
            col += 1;
        }
        row += 1;
    }
    win.invalidate();
}
