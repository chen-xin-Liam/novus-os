//! Novus OS - 年龄计算（软件全家桶新增）。
//!
//! 出生年/月/日三字段调整（↑↓ 选字段、←→ 改数值），与 sys::localtime()
//! 的今天做 proleptic Gregorian 差值：周岁、总天数、下次生日倒计天数。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 400;
const CH: i16 = 260;

fn days_from_civil(y: i64, m: u32, d: u32) -> i64 {
    let y = y - if m <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u64;
    let mp = if m > 2 { m - 3 } else { m + 9 } as u64;
    let doy = (153 * mp + 2) / 5 + d as u64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe as i64 - 719468
}

fn month_days(y: u32, m: u32) -> u32 {
    match m {
        2 => if (y % 4 == 0 && y % 100 != 0) || y % 400 == 0 { 29 } else { 28 },
        4 | 6 | 9 | 11 => 30,
        _ => 31,
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] age up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("年龄计算", "Age Calculator"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let by = sys::localtime().map(|t| t.year as u32).unwrap_or(2000);
    let mut byear: u32 = by - 20;
    let mut bmonth: u32 = 6;
    let mut bday: u32 = 15;
    let mut field = 0usize;

    draw(&mut win, accent, byear, bmonth, bday, field, sys_port);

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
                    } else if k == wm::KEY_UP {
                        field = (field + 2) % 3;
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        field = (field + 1) % 3;
                        redraw = true;
                    } else if k == wm::KEY_RIGHT {
                        if field == 0 {
                            byear += 1;
                        } else if field == 1 {
                            bmonth = bmonth % 12 + 1;
                        } else {
                            bday = bday % month_days(byear, bmonth) + 1;
                        }
                        redraw = true;
                    } else if k == wm::KEY_LEFT {
                        if field == 0 {
                            byear = byear.saturating_sub(1).max(1900);
                        } else if field == 1 {
                            bmonth = if bmonth == 1 { 12 } else { bmonth - 1 };
                        } else {
                            bday = if bday == 1 {
                                month_days(byear, bmonth)
                            } else {
                                bday - 1
                            };
                        }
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
            draw(&mut win, accent, byear, bmonth, bday, field, sys_port);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, byear: u32, bmonth: u32, bday: u32,
        field: usize, sys_port: u64) {
    let bd = days_from_civil(byear as i64, bmonth, bday);
    let today = sys::localtime();
    let mut years = 0u32;
    let mut total_days = 0i64;
    let mut next_bday_days = 0i64;

    if let Some(t) = today.as_ref() {
        let td = days_from_civil(t.year as i64, t.month as u32, t.day as u32);
        total_days = td - bd;
        years = (total_days / 365) as u32;
        if total_days < 0 {
            years = 0;
            total_days = 0;
        }
        /* 下次生日：今年的生日或明年的。 */
        let mut nb = days_from_civil(t.year as i64, bmonth, bday);
        if nb < td {
            nb = days_from_civil(t.year as i64 + 1, bmonth, bday);
        }
        next_bday_days = nb - td;
    }

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("年龄计算", "Age Calculator"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("↑↓ 选字段 · ←→ 改数值 · Esc 退出",
                   "Up/Down field  Left/Right value  Esc quit"));

    ui::card(win, 16, 84, ui::cw() - 32, 56);
    let labels = [ui::l("年", "Year"), ui::l("月", "Month"), ui::l("日", "Day")];
    let vals = [byear, bmonth as u32, bday as u32];
    let mut x = 30;
    for i in 0..3usize {
        let selected = field == i;
        if selected {
            win.fill(x - 8, 96, 110, 34, ui::card_bg());
        }
        win.text(x, 100, if selected { accent } else { ui::dim() },
                 labels[i]);
        let mut b = [0u8; 12];
        win.text_big(x, 116, if selected { ui::text() } else { ui::dim() },
                     ui::fmt_u32(vals[i], &mut b));
        x += 130;
    }

    ui::card(win, 16, 152, ui::cw() - 32, 84);
    let mut b = ui::Buf::new();
    b.s(ui::l("周岁: ", "Years: ")).num(years);
    win.text(28, 162, ui::text(), b.str());
    let mut b2 = ui::Buf::new();
    b2.s(ui::l("总天数: ", "Total days: ")).num(total_days.unsigned_abs() as u32);
    win.text(28, 186, ui::text(), b2.str());
    let mut b3 = ui::Buf::new();
    b3.s(ui::l("距下次生日: ", "Next birthday: ")).num(next_bday_days.unsigned_abs() as u32)
      .s(ui::l(" 天", " days"));
    win.text(28, 210, ui::text(), b3.str());
    let _ = sys_port;
    win.invalidate();
}
