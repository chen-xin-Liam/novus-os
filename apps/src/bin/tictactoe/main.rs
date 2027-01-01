//! Novus OS - 井字棋（软件全家桶新增）。
//!
//! 玩家执 X（鼠标点格或数字键 1-9），机器执 O 走简单策略：
//! 赢 → 堵 → 中心 → 角 → 边。胜负/平局判定，N 开新局，Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 340;
const CH: i16 = 390;
/* 棋盘格：0..8，行优先；0 1 2 / 3 4 5 / 6 7 8。 */
const WINS: [[usize; 3]; 8] = [
    [0, 1, 2], [3, 4, 5], [6, 7, 8],
    [0, 3, 6], [1, 4, 7], [2, 5, 8],
    [0, 4, 8], [2, 4, 6],
];

fn winner(b: &[u8; 9]) -> u8 {
    for w in WINS.iter() {
        if b[w[0]] != 0 && b[w[0]] == b[w[1]] && b[w[1]] == b[w[2]] {
            return b[w[0]];
        }
    }
    0
}

fn full(b: &[u8; 9]) -> bool {
    b.iter().all(|&v| v != 0)
}

fn ai_move(b: &mut [u8; 9]) {
    /* 1) 机器能赢就赢。 */
    for w in WINS.iter() {
        let vals = [b[w[0]], b[w[1]], b[w[2]]];
        let o = vals.iter().filter(|&&v| v == 2).count();
        let e = vals.iter().filter(|&&v| v == 0).count();
        if o == 2 && e == 1 {
            let idx = w[vals.iter().position(|&v| v == 0).unwrap()];
            b[idx] = 2;
            return;
        }
    }
    /* 2) 堵玩家的必胜点。 */
    for w in WINS.iter() {
        let vals = [b[w[0]], b[w[1]], b[w[2]]];
        let x = vals.iter().filter(|&&v| v == 1).count();
        let e = vals.iter().filter(|&&v| v == 0).count();
        if x == 2 && e == 1 {
            let idx = w[vals.iter().position(|&v| v == 0).unwrap()];
            b[idx] = 2;
            return;
        }
    }
    /* 3) 中心。 */
    if b[4] == 0 {
        b[4] = 2;
        return;
    }
    /* 4) 角。 */
    for &c in [0usize, 2, 6, 8].iter() {
        if b[c] == 0 {
            b[c] = 2;
            return;
        }
    }
    /* 5) 边。 */
    for &s in [1usize, 3, 5, 7].iter() {
        if b[s] == 0 {
            b[s] = 2;
            return;
        }
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] tictactoe up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("井字棋", "Tic-Tac-Toe"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut board: [u8; 9] = [0; 9];
    let mut msg = ui::l("你执 X，先走", "You are X, move first");
    let mut over = false;

    draw(&mut win, accent, &board, msg, over);

    loop {
        let mut redraw = false;
        let mut act = 9usize;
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
                        board = [0; 9];
                        over = false;
                        msg = ui::l("你执 X，先走", "You are X, move first");
                        redraw = true;
                    } else if k >= b'1' as u32 && k <= b'9' as u32 {
                        act = (k - b'1' as u32) as usize;
                    }
                }
                wm::Ev::Mouse(m) => {
                    if m.kind != wm::MOUSE_DOWN || m.button != wm::BUTTON_LEFT {
                        continue;
                    }
                    let cell: i16 = 90;
                    let gx: i16 = (ui::cw() - cell * 3) / 2;
                    let gy: i16 = 96;
                    let dx = m.x - gx as i32;
                    let dy = m.y - gy as i32;
                    if dx >= 0 && dx < cell as i32 * 3 && dy >= 0 && dy < cell as i32 * 3 {
                        act = (dy / cell as i32) as usize * 3 + (dx / cell as i32) as usize;
                    }
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if act < 9 && !over && board[act] == 0 {
            board[act] = 1;
            match winner(&board) {
                1 => {
                    msg = ui::l("你赢了！", "You win!");
                    over = true;
                }
                _ if full(&board) => {
                    msg = ui::l("平局", "Draw");
                    over = true;
                }
                _ => {
                    ai_move(&mut board);
                    match winner(&board) {
                        2 => {
                            msg = ui::l("机器赢了", "Machine wins");
                            over = true;
                        }
                        _ if full(&board) => {
                            msg = ui::l("平局", "Draw");
                            over = true;
                        }
                        _ => {
                            msg = ui::l("轮到你了", "Your move");
                        }
                    }
                }
            }
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &board, msg, over);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, board: &[u8; 9], msg: &str,
        over: bool) {
    let cell: i16 = 90;
    let gx: i16 = (ui::cw() - cell * 3) / 2;
    let gy: i16 = 96;

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("井字棋", "Tic-Tac-Toe"));

    for i in 0..9usize {
        let r = i / 3;
        let c = i % 3;
        let x = gx + c as i16 * cell;
        let y = gy + r as i16 * cell;
        win.fill(x, y, cell as i16 - 2, cell as i16 - 2, ui::card_bg());
        if board[i] == 1 {
            win.text_big(x + 28, y + 28, accent, "X");
        } else if board[i] == 2 {
            win.text_big(x + 28, y + 28, ui::danger(), "O");
        }
    }

    win.text(20, gy + cell * 3 + 16,
             if over { accent } else { ui::dim() }, msg);
    win.text(16, CH - 26, ui::dim(),
             ui::l("鼠标点格或数字键 1-9 · N 开新局 · Esc 退出",
                   "Click or keys 1-9  N new  Esc quit"));
    win.invalidate();
}
