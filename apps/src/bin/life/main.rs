//! Novus OS - 生命游戏（软件全家桶新增）。
//!
//! 康威生命游戏：32×22 网格、8 邻居规则（出生/存活/消亡）。
//! Space 运行/暂停，N 单步（暂停时），R 按 tick 熵重新播种 30% 密度，
//! C 清空，鼠标点格翻转（暂停时），Esc 退出。代数与活元数实时显示。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 430;
const CH: i16 = 380;
const COLS: usize = 34;
const ROWS: usize = 22;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] life up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("生命游戏", "Game of Life"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut grid: [u8; ROWS * COLS] = [0; ROWS * COLS];
    let mut next: [u8; ROWS * COLS] = [0; ROWS * COLS];
    let mut entropy: u64 = 0x1F2E3D4C5B6A7988;
    let mut running = false;
    let mut gen: u64 = 0;
    let mut tick: u64 = 0;

    seed(&mut grid, &mut entropy);

    draw(&mut win, accent, &grid, gen, running);

    loop {
        let mut redraw = false;
        let mut step = false;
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
                        running = !running;
                        redraw = true;
                    } else if k == b'N' as u32 || k == b'n' as u32 {
                        step = true;
                    } else if k == b'R' as u32 || k == b'r' as u32 {
                        seed(&mut grid, &mut entropy);
                        gen = 0;
                        redraw = true;
                    } else if k == b'C' as u32 || k == b'c' as u32 {
                        grid = [0; ROWS * COLS];
                        gen = 0;
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) => {
                    if m.kind != wm::MOUSE_DOWN || running {
                        continue;
                    }
                    let cell: i16 = 12;
                    let gx: i16 = (ui::cw() - cell * COLS as i16) / 2;
                    let gy: i16 = 92;
                    if m.x < gx as i32 || m.y < gy as i32 {
                        continue;
                    }
                    let c = ((m.x - gx as i32) / cell as i32) as usize;
                    let r = ((m.y - gy as i32) / cell as i32) as usize;
                    if r < ROWS && c < COLS {
                        let i = r * COLS + c;
                        grid[i] = if grid[i] != 0 { 0 } else { 1 };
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
        if (running && tick % 6 == 0) || step {
            /* 8 邻居规则。 */
            for r in 0..ROWS {
                for c in 0..COLS {
                    let mut alive = 0u8;
                    for dr in -1i32..=1 {
                        for dc in -1i32..=1 {
                            if dr == 0 && dc == 0 { continue; }
                            let rr = r as i32 + dr;
                            let cc = c as i32 + dc;
                            if rr >= 0 && rr < ROWS as i32
                                && cc >= 0 && cc < COLS as i32
                                && grid[rr as usize * COLS + cc as usize] != 0 {
                                alive += 1;
                            }
                        }
                    }
                    let i = r * COLS + c;
                    next[i] = if grid[i] != 0 {
                        if alive == 2 || alive == 3 { 1 } else { 0 }
                    } else if alive == 3 {
                        1
                    } else {
                        0
                    };
                }
            }
            grid = next;
            gen += 1;
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &grid, gen, running);
        }
    }
}

fn seed(grid: &mut [u8; ROWS * COLS], entropy: &mut u64) {
    for g in grid.iter_mut() {
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        *g = if (*entropy >> 40) % 10 < 3 { 1 } else { 0 };
    }
}

fn draw(win: &mut wm::Win, accent: u32, grid: &[u8; ROWS * COLS],
        gen: u64, running: bool) {
    let cell: i16 = 12;
    let gx: i16 = (ui::cw() - cell * COLS as i16) / 2;
    let gy: i16 = 92;

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("生命游戏", "Game of Life"));
    let mut sb = ui::Buf::new();
    sb.s(ui::l("代 ", "Gen ")).num(gen as u32)
      .s("  ").s(if running { ui::l("运行中", "RUNNING") } else { ui::l("已暂停", "PAUSED") });
    win.text(200, 28, ui::on_color(accent), sb.str());

    for i in 0..ROWS * COLS {
        let r = i / COLS;
        let c = i % COLS;
        win.fill(gx + c as i16 * cell, gy + r as i16 * cell, cell - 1, cell - 1,
                 if grid[i] != 0 { accent } else { ui::card_bg() });
    }
    win.text(16, CH - 24, ui::dim(),
             ui::l("Space 运行/暂停 · N 单步 · R 重播种 · 鼠标点格 · Esc 退出",
                   "Space run  N step  R reseed  click toggles  Esc quit"));
    win.invalidate();
}
