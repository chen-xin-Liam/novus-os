//! Novus OS - Unix 时间戳（软件全家桶新增）。
//!
//! 双向：1 时间戳→日期（←→ ±1s、↑↓ ±1h、PgUp/PgDn ±1 天）；
//! 2 本地时间→时间戳（days_from_civil 反推，与内核 RTC 对账）。
//! 历法用 proleptic Gregorian，闰年规则覆盖 1900/2000/2100。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 260;

/* days_from_civil：自 1970-01-01 起的天数（proleptic Gregorian）。 */
fn days_from_civil(y: i64, m: u32, d: u32) -> i64 {
    let y = y - if m <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u64;
    let mp = if m > 2 { m - 3 } else { m + 9 } as u64;
    let doy = (153 * mp + 2) / 5 + d as u64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe as i64 - 719468
}

/* civil_from_days：互逆。 */
fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    (y + if m <= 2 { 1 } else { 0 }, m, d)
}

fn epoch_to_parts(epoch: i64) -> (i64, u32, u32, u32, u32, u32) {
    let days = epoch.div_euclid(86400);
    let secs = epoch.rem_euclid(86400);
    let (y, m, d) = civil_from_days(days);
    (y, m, d, (secs / 3600) as u32, ((secs % 3600) / 60) as u32,
     (secs % 60) as u32)
}

fn local_to_epoch(t: &sys::LocalTime) -> i64 {
    days_from_civil(t.year as i64, t.month as u32, t.day as u32) * 86400
        + t.hour as i64 * 3600 + t.minute as i64 * 60 + t.second as i64
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] epoch up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("Unix 时间戳", "Unix Timestamp"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut mode = 0u32;
    let mut epoch: i64 = 1767225600; /* 2026-01-01T00:00:00Z */

    draw(&mut win, accent, mode, epoch, sys_port);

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
                            epoch += 1;
                            redraw = true;
                        } else if k == wm::KEY_LEFT {
                            epoch -= 1;
                            redraw = true;
                        } else if k == wm::KEY_UP {
                            epoch += 3600;
                            redraw = true;
                        } else if k == wm::KEY_DOWN {
                            epoch -= 3600;
                            redraw = true;
                        } else if k == wm::KEY_HOME {
                            epoch += 86400;
                            redraw = true;
                        } else if k == wm::KEY_END {
                            epoch -= 86400;
                            redraw = true;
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
            draw(&mut win, accent, mode, epoch, sys_port);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, mode: u32, epoch: i64, sys_port: u64) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("Unix 时间戳", "Unix Timestamp"));

    let labels = [ui::l("1 时间戳→日期", "1 Epoch->Date"),
                  ui::l("2 本地时间→时间戳", "2 Local->Epoch")];
    for i in 0..2u32 {
        let x = 16 + i as i16 * 220;
        win.fill(x, 84, 210, 20,
                 if mode == i { accent } else { ui::card_bg() });
        win.text(x + 10, 88,
                 if mode == i { ui::on_color(accent) } else { ui::dim() },
                 labels[i as usize]);
    }

    ui::card(win, 16, 116, ui::cw() - 32, 84);
    if mode == 0 {
        let (y, m, d, hh, mm, ss) = epoch_to_parts(epoch);
        let mut b = ui::Buf::new();
        b.num(epoch.unsigned_abs() as u32)
         .s(if epoch < 0 { " (neg)" } else { "" });
        win.text(28, 128, ui::text(), b.str());
        let mut b2 = ui::Buf::new();
        b2.num(y as u32).s("-").num(m).s("-").num(d).s(" ")
          .num(hh).s(":").num(mm).s(":").num(ss).s(" UTC");
        win.text_big(28, 156, accent, b2.str());
        win.text(28, 188, ui::dim(),
                 ui::l("←→ ±1s · ↑↓ ±1h · Home/End ±1d", "L/R 1s  U/D 1h  Home/End 1d"));
    } else {
        if let Some(t) = sys::localtime().as_ref() {
            let e = local_to_epoch(&t);
            let mut b = ui::Buf::new();
            b.s(ui::l("本地时间 ", "Local ")).num(t.year as u32).s("-")
             .num(t.month as u32).s("-").num(t.day as u32).s(" ")
             .num(t.hour as u32).s(":").num(t.minute as u32).s(":")
             .num(t.second as u32);
            win.text(28, 128, ui::text(), b.str());
            let mut b2 = ui::Buf::new();
            b2.s("= ").num(e.unsigned_abs() as u32)
              .s(if e < 0 { " (neg)" } else { "" });
            win.text_big(28, 156, accent, b2.str());
        } else {
            win.text(28, 128, ui::danger(),
                     ui::l("RTC 不可用", "RTC unavailable"));
        }
        let _ = sys_port;
    }
    win.invalidate();
}
