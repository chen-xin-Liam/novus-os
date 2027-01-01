//! Novus OS - 质数计算器（软件全家桶新增）。
//!
//! 埃拉托斯特尼筛（上限 8000，1KB 位集）：←→ ±1、↑↓ ±100 调 N，
//! 实时显示 N 是否质数、≤N 的质数个数与最大质数。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 400;
const CH: i16 = 240;
const LIMIT: usize = 8000;

/* 位集筛：8000 位 = 1000 字节。 */
fn sieve(limit: usize, bits: &mut [u8; (LIMIT + 7) / 8]) {
    /* 1 = 素数候选；0 与 1 非素数。 */
    for b in bits.iter_mut() {
        *b = 0xFF;
    }
    if limit < 2 {
        return;
    }
    let set = |i: usize, bits: &mut [u8; (LIMIT + 7) / 8]| {
        bits[i / 8] &= !(1 << (i % 8));
    };
    let get = |i: usize, bits: &[u8; (LIMIT + 7) / 8]| -> bool {
        bits[i / 8] & (1 << (i % 8)) != 0
    };
    set(0, bits);
    set(1, bits);
    let mut i = 2usize;
    while i * i < limit {
        if get(i, bits) {
            let mut j = i * i;
            while j < limit {
                set(j, bits);
                j += i;
            }
        }
        i += 1;
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] prime up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("质数计算器", "Prime Numbers"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut n: usize = 100;

    draw(&mut win, accent, n);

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
                        n = (n + 1).min(LIMIT - 1);
                        redraw = true;
                    } else if k == wm::KEY_LEFT {
                        n = n.saturating_sub(1).max(2);
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        n = (n + 100).min(LIMIT - 1);
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        n = n.saturating_sub(100).max(2);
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
            draw(&mut win, accent, n);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, n: usize) {
    let mut bits = [0u8; (LIMIT + 7) / 8];
    sieve(n + 1, &mut bits);
    let is_prime = |i: usize, bits: &[u8; (LIMIT + 7) / 8]| -> bool {
        bits[i / 8] & (1 << (i % 8)) != 0
    };
    let mut count = 0u32;
    let mut largest = 0usize;
    for i in 2..=n {
        if is_prime(i, &bits) {
            count += 1;
            largest = i;
        }
    }

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent),
                 ui::l("质数计算器", "Prime Numbers"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("←→ ±1 · ↑↓ ±100 · 范围 2..8000 · Esc 退出",
                   "L/R ±1  Up/Down ±100  range 2..8000  Esc quit"));

    ui::card(win, 16, 84, ui::cw() - 32, 120);
    let mut nb = [0u8; 12];
    win.text(28, 94, ui::dim(), "N");
    win.text_big(70, 90, ui::text(), ui::fmt_u32(n as u32, &mut nb));
    let mut b = ui::Buf::new();
    b.s(ui::l("N ", "N ")).num(n as u32)
     .s(if is_prime(n, &bits) {
         ui::l(" 是质数", " is prime")
     } else {
         ui::l(" 不是质数", " is not prime")
     });
    win.text(28, 124, if is_prime(n, &bits) { accent } else { ui::dim() },
             b.str());
    let mut c = ui::Buf::new();
    c.s(ui::l("≤N 质数个数: ", "Primes <= N: ")).num(count);
    win.text(28, 148, ui::text(), c.str());
    let mut l = ui::Buf::new();
    l.s(ui::l("最大质数: ", "Largest: ")).num(largest as u32);
    win.text(28, 172, ui::text(), l.str());

    win.invalidate();
}
