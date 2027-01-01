//! Novus OS - 月供计算器（软件全家桶新增）。
//!
//! 等额本息：月供 = P·i·(1+i)^n / ((1+i)^n - 1)，i = 年利率/12。
//! 本金 ←→ ±1万（Shift 用 Back ±1千）、年利率 ↑↓ ±0.05%、年限
//! Home/End ±1，全部 i128 定点（利率放大 1e7）。总利息一并显示。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 420;
const CH: i16 = 280;

/* rate_x1000 = 年利率 ×1000（3.25% -> 3250）。月利率 i = rate/12000，
 * 定点 1e7：(1+i)^n 用 i128 重复乘。 */
fn monthly_payment(principal: i64, rate_x1000: i64, years: i64,
                   out_total_interest: &mut i64) -> i64 {
    let n = years * 12;
    if n <= 0 || principal <= 0 {
        return 0;
    }
    /* i 定点 1e7。 */
    let i7 = rate_x1000 * 10000000 / 12000;
    let mut pow: i128 = (10000000i128); /* (1+i)^n，定点 1e7 */
    let mut k = 0i64;
    while k < n {
        pow = pow * (10000000i128 + i7 as i128) / 10000000i128;
        k += 1;
    }
    /* 月供（元）= P · i · pow7 / ((pow7 - 1e7) · 1e7)，
     * 其中 P 元、i 定点 1e7、pow7 = (1+i)^n 定点 1e7。
     * pay7 = pay 的定点 1e7 表示。 */
    let denom = pow - 10000000i128;
    if denom <= 0 {
        *out_total_interest = 0;
        return principal;
    }
    let pay7 = (principal as i128) * (i7 as i128) * pow / (denom * 10000000i128);
    *out_total_interest = ((pay7 * (n as i128)
        - principal as i128 * 10000000i128) / 10000000i128) as i64;
    (pay7 / 10000000i128) as i64
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] loan up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("月供计算器", "Loan Calculator"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut principal: i64 = 500000; /* 元 */
    let mut rate_x1000: i64 = 3250; /* 3.25% */
    let mut years: i64 = 30;

    draw(&mut win, accent, principal, rate_x1000, years);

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
                    } else if k == wm::KEY_RIGHT {
                        principal += 10000;
                        redraw = true;
                    } else if k == wm::KEY_LEFT {
                        principal = (principal - 10000).max(10000);
                        redraw = true;
                    } else if k == wm::KEY_BACK {
                        principal = (principal - 1000).max(10000);
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        rate_x1000 = (rate_x1000 + 50).min(15000);
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        rate_x1000 = (rate_x1000 - 50).max(100);
                        redraw = true;
                    } else if k == wm::KEY_HOME {
                        years = (years + 1).min(50);
                        redraw = true;
                    } else if k == wm::KEY_END {
                        years = (years - 1).max(1);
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
            draw(&mut win, accent, principal, rate_x1000, years);
        }
        sys::sleep_ticks(1);
    }
}

fn fmt_wan(v: i64, buf: &mut [u8]) -> &str {
    let mut b = ui::Buf::new();
    b.num((v / 10000) as u32).s(" 万");
    let mut n = 0usize;
    for &c in b.str().as_bytes() {
        if n < buf.len() {
            buf[n] = c;
            n += 1;
        }
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn draw(win: &mut wm::Win, accent: u32, principal: i64, rate_x1000: i64,
        years: i64) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("月供计算器", "Loan Calculator"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("←→ 本金 · ↑↓ 利率 · Home/End 年限 · Esc 退出",
                   "L/R principal  Up/Down rate  Home/End years  Esc quit"));

    ui::card(win, 16, 84, ui::cw() - 32, 84);
    let mut b = ui::Buf::new();
    b.s(ui::l("本金: ", "Principal: ")).num((principal / 10000) as u32)
     .s(ui::l(" 万", " wan"));
    win.text(28, 94, ui::text(), b.str());
    let mut b2 = ui::Buf::new();
    b2.s(ui::l("年利率: ", "Rate: ")).num((rate_x1000 / 1000) as u32)
      .s(".").num((rate_x1000 % 1000) as u32).s("%");
    win.text(28, 114, ui::text(), b2.str());
    let mut b3 = ui::Buf::new();
    b3.s(ui::l("年限: ", "Years: ")).num(years as u32)
      .s(ui::l(" 年（", " y (")).num((years * 12).unsigned_abs() as u32)
      .s(ui::l(" 期)", " months)"));
    win.text(28, 134, ui::text(), b3.str());

    let mut ti = 0i64;
    let pay = monthly_payment(principal, rate_x1000, years, &mut ti);

    ui::card(win, 16, 180, ui::cw() - 32, 76);
    win.text(28, 190, ui::dim(), ui::l("月供", "Monthly payment"));
    let mut pb = [0u8; 14];
    win.text_big(28, 208, accent, ui::fmt_u32(pay.unsigned_abs() as u32, &mut pb));
    win.text(28, 236, ui::dim(),
             ui::l("元/月（等额本息）", "yuan/month (annuity)"));
    let mut b4 = ui::Buf::new();
    b4.s(ui::l("总利息: ", "Total interest: ")).num(ti.unsigned_abs() as u32)
      .s(ui::l(" 元", " yuan"));
    win.text(180, 236, ui::dim(), b4.str());
    let _ = fmt_wan;
    win.invalidate();
}
