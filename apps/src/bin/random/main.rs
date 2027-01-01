//! Novus OS - 随机数生成器（软件全家桶新增）。
//!
//! 三种模式：1 骰子（1-6）、2 硬币、3 范围 1..N（↑↓ 调 N）。空格
//! 抽取，结果大字显示并保留最近五条历史。熵源为调度器 tick 派生
//! LCG（每次按键与抽取都翻搅），不依赖随机数 syscall。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 330;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] random up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("随机数", "Random"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut mode = 0u32; /* 0 dice, 1 coin, 2 range */
    let mut n: u64 = 100;
    let mut entropy: u64 = 0x9E3779B97F4A7C15;
    let mut result = ui::Buf::new();
    result.s("-");
    let mut hist: [[u8; 24]; 5] = [[0; 24]; 5];
    let mut hist_n: [usize; 5] = [0; 5];
    let mut hist_pos = 0usize;
    

    draw(&mut win, accent, mode, n, result.str(), &hist, &hist_n, hist_pos);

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
                    } else if k == b'3' as u32 {
                        mode = 2;
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        n = (n + 1).min(9999);
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        n = n.saturating_sub(1).max(2);
                        redraw = true;
                    } else if k == b' ' as u32 {
                        entropy = entropy
                            .wrapping_mul(6364136223846793005)
                            .wrapping_add(1442695040888963407);
                        let mut b = ui::Buf::new();
                        if mode == 0 {
                            let v = ((entropy >> 33) as u64 % 6) + 1;
                            b.s(ui::l("骰子 ", "Dice ")).num(v as u32);
                        } else if mode == 1 {
                            b.s(if entropy & 1 == 0 { ui::l("正面", "Heads") }
                                else { ui::l("反面", "Tails") });
                        } else {
                            let v = ((entropy >> 33) as u64 % n) + 1;
                            b.num(v as u32);
                        }
                        result = b;
                        /* 历史环。 */
                        hist_pos = (hist_pos + 1) % 5;
                        let mut hlen = 0usize;
                        for &c in result.str().as_bytes() {
                            if hlen + 1 < 24 {
                                hist[hist_pos][hlen] = c;
                                hlen += 1;
                            }
                        }
                        hist_n[hist_pos] = hlen;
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
            draw(&mut win, accent, mode, n, result.str(), &hist, &hist_n, hist_pos);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, mode: u32, n: u64, result: &str,
        hist: &[[u8; 24]; 5], hist_n: &[usize; 5], hist_pos: usize) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("随机数", "Random"));

    let labels = [ui::l("1 骰子", "1 Dice"), ui::l("2 硬币", "2 Coin"),
                  ui::l("3 范围", "3 Range")];
    for i in 0..3u32 {
        let x = 16 + i as i16 * 112;
        win.fill(x, 84, 104, 20,
                 if mode == i { accent } else { ui::card_bg() });
        win.text(x + 10, 88,
                 if mode == i { ui::on_color(accent) } else { ui::dim() },
                 labels[i as usize]);
    }
    if mode == 2 {
        let mut b = ui::Buf::new();
        b.s(ui::l("范围 1..", "Range 1..")).num(n as u32)
         .s(ui::l("（↑↓ 调整）", " (Up/Down)"));
        win.text(16, 114, ui::dim(), b.str());
    }

    ui::card(win, 16, 128, ui::cw() - 32, 84);
    win.text(28, 140, ui::dim(),
             ui::l("空格 抽取", "Space to draw"));
    win.text_big(28, 168, ui::text(), result);

    /* 最近五条历史（新在上）。 */
    let mut y: i16 = 226;
    for k in 0..5usize {
        let idx = (hist_pos + 5 - k) % 5;
        if hist_n[idx] > 0 {
            let text = core::str::from_utf8(&hist[idx][..hist_n[idx]]).unwrap_or("");
            win.text(20, y, ui::dim(), text);
        }
        y += 18;
    }
    win.text(16, CH - 24, ui::dim(),
             ui::l("1/2/3 模式 · ↑↓ 范围 · 空格 抽取 · Esc 退出",
                   "1/2/3 mode  Up/Down range  Space draw  Esc quit"));
    win.invalidate();
}
