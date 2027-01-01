//! Novus OS - 扫雷（软件全家桶新增）。
//!
//! 10×10 初级盘、12 颗雷：左键翻开（空白自动泛洪展开），右键插旗；
//! 雷数、已插旗数与胜负状态实时显示。胜利 = 全部非雷格翻开；踩雷
//! 即失败并展示全盘。纯整数逻辑 + 鼠标交互，雷区布局由调度器单调
//! tick 派生的 LCG 洗牌（每次开局不同），不依赖随机数 syscall。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 420;
const CH: i16 = 470;
const N: usize = 10;
const MINES: usize = 12;

const MINE: u8 = 0x80;      /* 是雷 */
const FLAG: u8 = 0x40;      /* 已插旗 */
const OPEN: u8 = 0x20;      /* 已翻开 */
const NUM_MASK: u8 = 0x0F;  /* 周围雷数 */

fn neighbors(i: usize) -> [usize; 8] {
    let r = i / N;
    let c = i % N;
    let mut out = [usize::MAX; 8];
    let mut n = 0usize;
    for dr in -1i32..=1 {
        for dc in -1i32..=1 {
            if dr == 0 && dc == 0 {
                continue;
            }
            let rr = r as i32 + dr;
            let cc = c as i32 + dc;
            if rr >= 0 && rr < N as i32 && cc >= 0 && cc < N as i32 {
                out[n] = rr as usize * N + cc as usize;
                n += 1;
            }
        }
    }
    out
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] minesweeper up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("扫雷", "Minesweeper"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut grid: [u8; N * N] = [0; N * N];
    let mut entropy: u64 = 12345;
    let mut opened: usize = 0;
    let mut flags: usize = 0;
    let mut dead = false;
    let mut won = false;
    new_game(&mut grid, &mut entropy, &mut opened, &mut flags, &mut dead, &mut won);

    draw(&mut win, accent, &grid, opened, flags, dead, won);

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
                    } else if k == b'N' as u32 || k == b'n' as u32 {
                        new_game(&mut grid, &mut entropy, &mut opened,
                                 &mut flags, &mut dead, &mut won);
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) => {
                    if m.kind != wm::MOUSE_DOWN || dead || won {
                        continue;
                    }
                    let (gx, gy, cell) = grid_rect();
                    if m.x < gx as i32 || m.y < gy as i32 {
                        continue;
                    }
                    let c = ((m.x - gx as i32) / cell as i32) as usize;
                    let r = ((m.y - gy as i32) / cell as i32) as usize;
                    if r >= N || c >= N {
                        continue;
                    }
                    let i = r * N + c;
                    if m.button == wm::BUTTON_LEFT {
                        if grid[i] & FLAG != 0 || grid[i] & OPEN != 0 {
                            continue;
                        }
                        if grid[i] & MINE != 0 {
                            /* 踩雷：全盘翻开，进入失败态。 */
                            for g in grid.iter_mut() {
                                if *g & MINE != 0 {
                                    *g |= OPEN;
                                }
                            }
                            dead = true;
                        } else {
                            flood(&mut grid, i, &mut opened);
                        }
                        redraw = true;
                    } else if m.button == wm::BUTTON_RIGHT {
                        if grid[i] & OPEN != 0 {
                            continue;
                        }
                        if grid[i] & FLAG != 0 {
                            grid[i] &= !FLAG;
                            flags -= 1;
                        } else {
                            grid[i] |= FLAG;
                            flags += 1;
                        }
                        redraw = true;
                    }
                    if !dead && !won && opened == N * N - MINES {
                        won = true;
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
            draw(&mut win, accent, &grid, opened, flags, dead, won);
        }
        sys::sleep_ticks(1);
    }
}

fn grid_rect() -> (i16, i16, i16) {
    let cell: i16 = 34;
    let span = cell * N as i16 + 2;
    ((ui::cw() - span) / 2, 100, cell)
}

fn new_game(grid: &mut [u8; N * N], entropy: &mut u64, opened: &mut usize,
            flags: &mut usize, dead: &mut bool, won: &mut bool) {
    *grid = [0; N * N];
    *opened = 0;
    *flags = 0;
    *dead = false;
    *won = false;
    /* 洗牌放雷：Fisher-Yates over the whole board, take first MINES. */
    let mut order: [usize; N * N] = core::array::from_fn(|i| i);
    for i in (1..N * N).rev() {
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        let j = ((*entropy >> 33) as usize) % (i + 1);
        order.swap(i, j);
    }
    for k in 0..MINES {
        grid[order[k]] |= MINE;
    }
    for i in 0..N * N {
        if grid[i] & MINE != 0 {
            continue;
        }
        let mut cnt = 0u8;
        for nb in neighbors(i) {
            if nb != usize::MAX && grid[nb] & MINE != 0 {
                cnt += 1;
            }
        }
        grid[i] |= cnt & NUM_MASK;
    }
}

fn flood(grid: &mut [u8; N * N], start: usize, opened: &mut usize) {
    /* 迭代式泛洪（无递归依赖栈深度）：翻开的空白格把邻居入队。 */
    let mut queue: [usize; N * N] = [0; N * N];
    let mut head = 0usize;
    let mut tail = 0usize;
    if grid[start] & OPEN != 0 || grid[start] & FLAG != 0 {
        return;
    }
    if grid[start] & NUM_MASK != 0 || grid[start] & MINE != 0 {
        grid[start] |= OPEN;
        *opened += 1;
        return;
    }
    queue[tail] = start;
    tail += 1;
    grid[start] |= OPEN;
    *opened += 1;
    while head < tail {
        let i = queue[head];
        head += 1;
        if grid[i] & NUM_MASK != 0 {
            continue;
        }
        for nb in neighbors(i) {
            if nb == usize::MAX {
                continue;
            }
            if grid[nb] & OPEN != 0 || grid[nb] & FLAG != 0 || grid[nb] & MINE != 0 {
                continue;
            }
            grid[nb] |= OPEN;
            *opened += 1;
            if grid[nb] & NUM_MASK == 0 && tail < N * N {
                queue[tail] = nb;
                tail += 1;
            }
        }
    }
}

const NUM_COLORS: [u32; 8] = [
    0x000000, 0x1976D2, 0x388E3C, 0xD32F2F, 0x7B1FA2,
    0xC2185B, 0x00838F, 0x5D4037,
];

fn draw(win: &mut wm::Win, accent: u32, grid: &[u8; N * N], opened: usize,
        flags: usize, dead: bool, won: bool) {
    let (gx, gy, cell) = grid_rect();

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("扫雷", "Minesweeper"));

    let mut hb = ui::Buf::new();
    hb.s(ui::l("雷 ", "Mines ")).num(MINES as u32)
      .s("  ").s(ui::l("旗 ", "Flags ")).num(flags as u32)
      .s("  ").s(ui::l("已翻开 ", "Opened ")).num(opened as u32);
    win.text(150, 30, ui::on_color(accent), hb.str());

    for i in 0..N * N {
        let r = i / N;
        let c = i % N;
        let x = gx + c as i16 * cell;
        let y = gy + r as i16 * cell;
        let g = grid[i];
        let is_open = g & OPEN != 0;
        win.fill(x, y, cell - 1, cell - 1,
                 if is_open { ui::bg() } else { ui::card_bg() });
        if !is_open {
            /* 未翻开的立体感：上左亮、下右暗。 */
            win.fill(x, y, cell - 1, 2, 0xFFFFFF);
            win.fill(x, y, 2, cell - 1, 0xFFFFFF);
            win.fill(x, y + cell - 3, cell - 1, 2, 0x999999);
            win.fill(x + cell - 3, y, 2, cell - 1, 0x999999);
        }
        if is_open && g & MINE != 0 {
            win.text(x + cell / 2 - 6, y + cell / 2 - 8, 0xD32F2F, "*");
        } else if !is_open && g & FLAG != 0 {
            win.text(x + cell / 2 - 6, y + cell / 2 - 8, 0xD32F2F, "F");
        } else if is_open {
            let cnt = (g & NUM_MASK) as usize;
            if cnt > 0 {
                let mut b = ui::Buf::new();
                b.num(cnt as u32);
                win.text(x + cell / 2 - 6, y + cell / 2 - 8,
                         NUM_COLORS[cnt], b.str());
            }
        }
    }

    let msg = if dead {
        ui::l("踩雷了！N 开新局", "Boom! N for a new game")
    } else if won {
        ui::l("扫雷成功！N 开新局", "Cleared! N for a new game")
    } else {
        ui::l("左键翻开 · 右键插旗 · N 开新局 · Esc 退出",
              "LMB reveal  RMB flag  N new  Esc quit")
    };
    win.text(20, CH - 26, if dead { ui::danger() } else { ui::dim() }, msg);
    win.invalidate();
}
