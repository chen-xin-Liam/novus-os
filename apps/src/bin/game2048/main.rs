//! Novus OS - 2048（软件全家桶新增）。
//!
//! 4×4 经典合并游戏：方向键滑动合并同值方块，分数实时累计，出 2048
//! 即胜利、无路可走即结束；N 开新局，Esc 退出。随机新块以调度器单调
//! tick 作熵源（ticks ^ 空格计数 ^ 上一次移动方向），不依赖随机数
//! syscall。全部整数逻辑，无浮点。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 360;
const CH: i16 = 420;
const N: usize = 4;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] game2048 up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("2048", "2048"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut grid: [u32; N * N] = [0; N * N];
    let mut score: u32 = 0;
    let mut entropy: u64 = 0;
    let mut won = false;
    let mut over = false;
    spawn(&mut grid, &mut entropy);
    spawn(&mut grid, &mut entropy);

    draw(&mut win, accent, &grid, score, won, over);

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
                    } else if k == wm::KEY_UP || k == wm::KEY_DOWN
                           || k == wm::KEY_LEFT || k == wm::KEY_RIGHT {
                        if won || over {
                            continue;
                        }
                        let dir = if k == wm::KEY_UP { 0u32 }
                                  else if k == wm::KEY_RIGHT { 1 }
                                  else if k == wm::KEY_DOWN { 2 }
                                  else { 3 };
                        entropy += 1;
                        let (moved, gained) = slide(&mut grid, dir);
                        if moved {
                            score += gained;
                            spawn(&mut grid, &mut entropy);
                            if !won && has_value(&grid, 2048) {
                                won = true;
                            }
                            if !can_move(&grid) {
                                over = true;
                            }
                        }
                        redraw = true;
                    } else if k == b'N' as u32 || k == b'n' as u32 {
                        grid = [0; N * N];
                        score = 0;
                        won = false;
                        over = false;
                        spawn(&mut grid, &mut entropy);
                        spawn(&mut grid, &mut entropy);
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
            draw(&mut win, accent, &grid, score, won, over);
        }
        sys::sleep_ticks(1);
    }
}

fn spawn(grid: &mut [u32; N * N], entropy: &mut u64) {
    let mut empty: [usize; N * N] = [0; N * N];
    let mut count = 0usize;
    for i in 0..N * N {
        if grid[i] == 0 {
            empty[count] = i;
            count += 1;
        }
    }
    if count == 0 {
        return;
    }
    *entropy = entropy
        .wrapping_mul(6364136223846793005)
        .wrapping_add(1442695040888963407);
    let pick = (((*entropy >> 33) as usize) % count) as usize;
    grid[empty[pick]] = if *entropy & 1 == 0 { 2 } else { 4 };
}

/// Slide and merge in `dir` (0 up, 1 right, 2 down, 3 left).
/// Returns (moved, gained score).
fn slide(grid: &mut [u32; N * N], dir: u32) -> (bool, u32) {
    let mut moved = false;
    let mut gained = 0u32;

    for i in 0..N {
        /* Extract the line in movement order. */
        let mut line: [u32; N] = [0; N];
        for j in 0..N {
            let (r, c) = match dir {
                0 => (j, i),
                1 => (i, N - 1 - j),
                2 => (N - 1 - j, i),
                _ => (i, j),
            };
            line[j] = grid[r * N + c];
        }
        /* Merge left. */
        let mut out: [u32; N] = [0; N];
        let mut k = 0usize;
        let mut j = 0usize;
        while j < N {
            if line[j] == 0 {
                j += 1;
                continue;
            }
            if j + 1 < N && line[j] == line[j + 1] && line[j] != 0 {
                out[k] = line[j] * 2;
                gained += out[k];
                k += 1;
                j += 2;
            } else {
                out[k] = line[j];
                k += 1;
                j += 1;
            }
        }
        /* Write back. */
        for j in 0..N {
            let (r, c) = match dir {
                0 => (j, i),
                1 => (i, N - 1 - j),
                2 => (N - 1 - j, i),
                _ => (i, j),
            };
            if grid[r * N + c] != out[j] {
                moved = true;
            }
            grid[r * N + c] = out[j];
        }
    }
    (moved, gained)
}

fn has_value(grid: &[u32; N * N], v: u32) -> bool {
    grid.iter().any(|&x| x == v)
}

fn can_move(grid: &[u32; N * N]) -> bool {
    for i in 0..N * N {
        if grid[i] == 0 {
            return true;
        }
    }
    for r in 0..N {
        for c in 0..N {
            if c + 1 < N && grid[r * N + c] == grid[r * N + c + 1] {
                return true;
            }
            if r + 1 < N && grid[r * N + c] == grid[(r + 1) * N + c] {
                return true;
            }
        }
    }
    false
}

fn tile_color(v: u32) -> u32 {
    match v {
        2 => 0xEFEFE0,
        4 => 0xEEDCC0,
        8 => 0xF2B179,
        16 => 0xF59563,
        32 => 0xF67C5F,
        64 => 0xF65E3B,
        128 => 0xEDCF72,
        256 => 0xEDCC61,
        512 => 0xEDC850,
        1024 => 0xEDC53F,
        _ => 0xEDC22E,
    }
}

fn draw(win: &mut wm::Win, accent: u32, grid: &[u32; N * N], score: u32,
        won: bool, over: bool) {
    let cell: i16 = 72;
    let gap: i16 = 6;
    let left: i16 = (ui::cw() - (cell * N as i16 + gap * (N as i16 - 1))) / 2;
    let top: i16 = 96;

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), "2048");
    let mut sb = ui::Buf::new();
    sb.s(ui::l("分数 ", "Score ")).num(score);
    win.text(150, 30, ui::on_color(accent), sb.str());

    for r in 0..N as i16 {
        for c in 0..N as i16 {
            let v = grid[r as usize * N + c as usize];
            let x = left + c * (cell + gap);
            let y = top + r * (cell + gap);
            if v == 0 {
                win.fill(x, y, cell, cell, ui::card_bg());
            } else {
                win.fill(x, y, cell, cell, tile_color(v));
                let on = if v <= 4 { 0x776E65 } else { 0xFFFFFF };
                let mut b = ui::Buf::new();
                b.num(v);
                /* 居中：数字宽度 6px/列。 */
                let w = (fmt_width(v) as i16) * 6;
                win.text(x + (cell - w) / 2, y + cell / 2 - 10, on, b.str());
            }
        }
    }

    if won {
        win.fill(left, top + 40, cell * N as i16 + gap * (N as i16 - 1), 56, accent);
        win.text(left + 24, top + 58, ui::on_color(accent),
                 ui::l("达到 2048！N 开新局", "You win! N for a new game"));
    } else if over {
        win.fill(left, top + 40, cell * N as i16 + gap * (N as i16 - 1), 56, 0x404040);
        win.text(left + 24, top + 58, 0xFFFFFF,
                 ui::l("无可移动 · N 开新局", "No moves · N for a new game"));
    }
    win.text(16, CH - 26, ui::dim(),
             ui::l("方向键滑动合并 · N 新局 · Esc 退出",
                   "Arrows slide/merge  N new  Esc quit"));
    win.invalidate();
}

fn fmt_width(v: u32) -> u32 {
    let mut n = 1u32;
    let mut x = v;
    while x >= 10 {
        x /= 10;
        n += 1;
    }
    n
}
