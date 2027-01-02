//! Novus OS - 数独（软件全家桶新增）。
//!
//! 9×9 经典数独：方向键移动光标，1-9 填数（只允许填入空格），0/退格
//! 清除，C 检查（与解不一致的格子标红），H 提示一格，N 开新局，Esc
//! 退出。谜面由回溯法生成完整解后随机挖空得到；随机熵来自调度器
//! 单调 tick 与按键计数，不依赖随机数 syscall。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 360;
const CH: i16 = 440;
const CELL: i16 = 30;
const GX: i16 = 24;
const GY: i16 = 96;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] sudoku up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("数独", "Sudoku"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut entropy: u64 = sys::sleep_ticks(0) as u64 | 1;
    entropy = entropy.wrapping_mul(6364136223846793005)
        .wrapping_add(1442695040888963407);

    let mut sol = [0u8; 81];
    let mut given = [0u8; 81];
    let mut cur = [0u8; 81];
    let mut errs = [false; 81];
    let mut cx = 0usize;
    let mut cy = 0usize;
    let mut checked = false;
    let mut won = false;
    let mut presses: u64 = 0;
    new_game(&mut entropy, &mut sol, &mut given, &mut cur);
    let mut blanks = count_blanks(&cur);

    draw(&mut win, accent, &given, &cur, &errs, cx, cy, blanks, won);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    presses = presses.wrapping_add(1);
                    entropy = entropy
                        .wrapping_mul(6364136223846793005)
                        .wrapping_add(presses | 1);
                    let k32 = k as u32;
                    if k32 == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    } else if k32 == wm::KEY_UP && cy > 0 {
                        cy -= 1;
                        redraw = true;
                    } else if k32 == wm::KEY_DOWN && cy < 8 {
                        cy += 1;
                        redraw = true;
                    } else if k32 == wm::KEY_LEFT && cx > 0 {
                        cx -= 1;
                        redraw = true;
                    } else if k32 == wm::KEY_RIGHT && cx < 8 {
                        cx += 1;
                        redraw = true;
                    } else if k32 == wm::KEY_DELETE || k32 == wm::KEY_BACK
                           || k32 == b'0' as u32 {
                        let i = cy * 9 + cx;
                        if given[i] == 0 && cur[i] != 0 {
                            cur[i] = 0;
                            errs[i] = false;
                            checked = false;
                        }
                        redraw = true;
                    } else if k32 == b'C' as u32 || k32 == b'c' as u32 {
                        checked = true;
                        for i in 0..81 {
                            errs[i] = cur[i] != 0 && cur[i] != sol[i];
                        }
                        redraw = true;
                    } else if k32 == b'H' as u32 || k32 == b'h' as u32 {
                        for i in 0..81 {
                            if cur[i] != sol[i] {
                                cur[i] = sol[i];
                                given[i] = sol[i];
                                errs[i] = false;
                                break;
                            }
                        }
                        blanks = count_blanks(&cur);
                        redraw = true;
                    } else if k32 == b'N' as u32 || k32 == b'n' as u32 {
                        new_game(&mut entropy, &mut sol, &mut given, &mut cur);
                        for e in errs.iter_mut() {
                            *e = false;
                        }
                        cx = 0;
                        cy = 0;
                        checked = false;
                        won = false;
                        blanks = count_blanks(&cur);
                        redraw = true;
                    } else if (b'1' as u32..=b'9' as u32).contains(&k32) {
                        let i = cy * 9 + cx;
                        if given[i] == 0 {
                            cur[i] = (k32 - b'0' as u32) as u8;
                            errs[i] = checked && cur[i] != sol[i];
                            if cur[i] == sol[i] {
                                blanks = count_blanks(&cur);
                                if blanks == 0 {
                                    won = true;
                                }
                            }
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
            draw(&mut win, accent, &given, &cur, &errs, cx, cy, blanks, won);
        }
        sys::sleep_ticks(1);
    }
}

/* 回溯法在空盘上生成一个完整有效解；候选顺序由熵偏移，产生不同解。 */
fn solve(grid: &mut [u8; 81], entropy: &mut u64, idx: usize) -> bool {
    if idx >= 81 {
        return true;
    }
    *entropy = entropy
        .wrapping_mul(6364136223846793005)
        .wrapping_add(1442695040888963407);
    let off = ((*entropy >> 33) as usize % 9) as u8;
    for step in 0..9u8 {
        let v = 1 + ((off + step) % 9);
        if ok(grid, idx, v) {
            grid[idx] = v;
            if solve(grid, entropy, idx + 1) {
                return true;
            }
            grid[idx] = 0;
        }
    }
    false
}

fn ok(grid: &[u8; 81], i: usize, v: u8) -> bool {
    let r = i / 9;
    let c = i % 9;
    let br = (r / 3) * 3;
    let bc = (c / 3) * 3;
    for k in 0..9 {
        if grid[r * 9 + k] == v || grid[k * 9 + c] == v {
            return false;
        }
        if grid[(br + k / 3) * 9 + bc + k % 3] == v {
            return false;
        }
    }
    true
}

fn count_blanks(cur: &[u8; 81]) -> u32 {
    let mut n = 0u32;
    for i in 0..81 {
        if cur[i] == 0 {
            n += 1;
        }
    }
    n
}

fn new_game(entropy: &mut u64, sol: &mut [u8; 81], given: &mut [u8; 81],
            cur: &mut [u8; 81]) {
    *sol = [0u8; 81];
    if !solve(sol, entropy, 0) {
        return;
    }
    *given = *sol;
    *cur = *sol;
    /* 挖空 46 格（保留 35 提示格）。 */
    let mut removed = 0u32;
    let mut tries = 0u32;
    while removed < 46 && tries < 400 {
        tries += 1;
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        let i = ((*entropy >> 33) as usize) % 81;
        if given[i] != 0 {
            given[i] = 0;
            cur[i] = 0;
            removed += 1;
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, given: &[u8; 81], cur: &[u8; 81],
        errs: &[bool; 81], cx: usize, cy: usize, blanks: u32, won: bool) {
    let mut tb = ui::Buf::new();

    win.clear();
    tb.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("数独", "Sudoku"));
    if won {
        win.text(ui::cw() - ui::width(ui::l("完成!", "Solved!")) - 16, 30,
                 ui::on_color(accent), ui::l("完成!", "Solved!"));
    } else {
        tb.clear().s(ui::l("剩余 ", "Left ")).num(blanks);
        win.text(ui::cw() - ui::width(tb.str()) - 16, 30,
                 ui::on_color(accent), tb.str());
    }

    /* 棋盘底与格线 */
    win.fill(GX - 2, GY - 2, CELL * 9 + 4, CELL * 9 + 4, ui::card_bg());
    for r in 0..9usize {
        for c in 0..9usize {
            let i = r * 9 + c;
            let x = GX + c as i16 * CELL;
            let y = GY + r as i16 * CELL;
            let sel = r == cy && c == cx;
            if sel {
                win.fill(x, y, CELL, CELL, ui::row_sel());
            } else if errs[i] {
                win.fill(x, y, CELL, CELL, ui::danger());
            }
            if given[i] != 0 {
                tb.clear().num(given[i] as u32);
                win.text(x + 10, y + 7, ui::text(), tb.str());
            } else if cur[i] != 0 {
                tb.clear().num(cur[i] as u32);
                win.text(x + 10, y + 7, ui::good(), tb.str());
            }
        }
    }
    /* 3×3 宫粗框 */
    for b in 0..3usize {
        let p = GX + b as i16 * CELL * 3;
        let q = GY + b as i16 * CELL * 3;
        win.frame(p - 1, q - 1, CELL * 3 + 2, CELL * 3 + 2, ui::line());
    }
    win.frame(GX - 2, GY - 2, CELL * 9 + 4, CELL * 9 + 4, ui::line());

    win.text(16, CH - 46, ui::dim(),
             ui::l("方向键移动 · 1-9 填数 · 0 清除", "Arrows move  1-9 fill  0 clear"));
    win.text(16, CH - 30, ui::dim(),
             ui::l("C 检查 · H 提示 · N 新局 · Esc 退出",
                   "C check  H hint  N new  Esc quit"));
    win.invalidate();
}

