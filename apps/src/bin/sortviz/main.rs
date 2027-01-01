//! Novus OS - 排序可视化（软件全家桶新增）。
//!
//! 24 根柱子的冒泡排序动画：Space 开始/暂停，R 重新洗牌（LCG 熵），
//! 比较与交换次数实时显示。每 2 tick 走一步（一次比较或交换），
//! 教学与演示用途。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 440;
const CH: i16 = 340;
const BARS: usize = 24;
const BAR_MAX: u32 = 100;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] sortviz up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("排序可视化", "Sort Visualizer"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut vals: [u32; BARS] = [0; BARS];
    let mut entropy: u64 = 0x1234_5678_9ABC_DEF0;
    let mut i = 0usize;   /* 冒泡外层 */
    let mut j = 0usize;   /* 冒泡内层 */
    let mut comparisons = 0u32;
    let mut swaps = 0u32;
    let mut sorted = false;
    let mut running = false;
    let mut tick: u64 = 0;

    shuffle(&mut vals, &mut entropy);

    draw(&mut win, accent, &vals, i, j, comparisons, swaps, running, sorted);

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
                        running = !running && !sorted;
                        redraw = true;
                    } else if k == b'R' as u32 || k == b'r' as u32 {
                        shuffle(&mut vals, &mut entropy);
                        i = 0;
                        j = 0;
                        comparisons = 0;
                        swaps = 0;
                        sorted = false;
                        running = false;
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
        tick += 1;
        if running && !sorted && tick % 2 == 0 {
            /* 冒泡一步：一次比较（必要时交换）。 */
            comparisons += 1;
            if vals[j] > vals[j + 1] {
                vals.swap(j, j + 1);
                swaps += 1;
            }
            j += 1;
            if j >= BARS - 1 - i {
                j = 0;
                i += 1;
                if i >= BARS - 1 {
                    sorted = true;
                    running = false;
                }
            }
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &vals, i, j, comparisons, swaps, running, sorted);
        }
    }
}

fn shuffle(vals: &mut [u32; BARS], entropy: &mut u64) {
    /* 初始 40..100 线性 + LCG 洗牌。 */
    for k in 0..BARS {
        vals[k] = 40 + (k as u32) * (BAR_MAX - 40) / (BARS as u32 - 1);
    }
    for k in (1..BARS).rev() {
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        let j = ((*entropy >> 33) as usize) % (k + 1);
        vals.swap(k, j);
    }
}

fn draw(win: &mut wm::Win, accent: u32, vals: &[u32; BARS], i: usize,
        j: usize, comparisons: u32, swaps: u32, running: bool, sorted: bool) {
    let bar_w: i16 = 14;
    let gap: i16 = 2;
    let span = bar_w * BARS as i16 + gap * (BARS as i16 - 1);
    let gx: i16 = (ui::cw() - span) / 2;
    let gy: i16 = 240;
    let max_h: i16 = 130;

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent),
                 ui::l("排序可视化", "Sort Visualizer"));
    let mut sb = ui::Buf::new();
    sb.s(ui::l("比较 ", "Cmp ")).num(comparisons)
      .s("  ").s(ui::l("交换 ", "Swap ")).num(swaps)
      .s("  ").s(if sorted { ui::l("完成", "DONE") }
                  else if running { ui::l("运行中", "RUNNING") }
                  else { ui::l("已暂停", "PAUSED") });
    win.text(180, 28, ui::on_color(accent), sb.str());

    for k in 0..BARS {
        let h = (vals[k] * max_h as u32 / BAR_MAX) as i16;
        let x = gx + k as i16 * (bar_w + gap);
        let color = if sorted {
            0x43A047
        } else if running && (k == j || k == j + 1) {
            ui::danger()
        } else if k >= BARS - i {
            accent
        } else {
            ui::card_bg()
        };
        win.fill(x, gy + max_h - h, bar_w, h, color);
    }

    win.text(16, CH - 22, ui::dim(),
             ui::l("Space 开始/暂停 · R 洗牌 · Esc 退出",
                   "Space run/pause  R reshuffle  Esc quit"));
    win.invalidate();
}
