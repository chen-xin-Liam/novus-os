//! Novus OS - 贪吃蛇（软件全家桶新增）。
//!
//! 20×14 网格、每 6 tick 前进一步：方向键转向（不能直接反向），
//! 吃到食物加分并加长，撞墙或撞自己结束；R 开新局，Esc 退出。
//! 食物位置由调度器 tick 派生 LCG 决定。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 440;
const CH: i16 = 380;
const COLS: usize = 20;
const ROWS: usize = 14;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] snake up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("贪吃蛇", "Snake"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    /* 蛇身：固定数组按段存 (r,c)，head 在 0。 */
    let mut body: [(u8, u8); ROWS * COLS] = [(0, 0); ROWS * COLS];
    let mut len: usize = 3;
    let mut dir = (0i8, 1i8);
    let mut pending = (0i8, 1i8);
    let mut food = (5u8, 10u8);
    let mut score: u32 = 0;
    let mut dead = false;
    let mut entropy: u64 = 777;
    let mut tick: u64 = 0;

    body[0] = (7, 8);
    body[1] = (7, 7);
    body[2] = (7, 6);

    draw(&mut win, accent, &body, len, food, score, dead);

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
                        if dir != (1, 0) { pending = (-1, 0); }
                    } else if k == wm::KEY_DOWN {
                        if dir != (-1, 0) { pending = (1, 0); }
                    } else if k == wm::KEY_LEFT {
                        if dir != (0, 1) { pending = (0, -1); }
                    } else if k == wm::KEY_RIGHT {
                        if dir != (0, -1) { pending = (0, 1); }
                    } else if k == b'N' as u32 || k == b'n' as u32 {
                        body = [(0, 0); ROWS * COLS];
                        len = 3;
                        body[0] = (7, 8);
                        body[1] = (7, 7);
                        body[2] = (7, 6);
                        dir = (0, 1);
                        pending = (0, 1);
                        score = 0;
                        dead = false;
                        food = (5, 10);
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
        if !dead && tick % 6 == 0 {
            dir = pending;
            let hr = body[0].0 as i16 + dir.0 as i16;
            let hc = body[0].1 as i16 + dir.1 as i16;
            if hr < 0 || hr >= ROWS as i16 || hc < 0 || hc >= COLS as i16 {
                dead = true;
            } else {
                let head = (hr as u8, hc as u8);
                let mut i = 0usize;
                while i < len {
                    if body[i] == head && !(len > 1 && i == len - 1) {
                        dead = true;
                        break;
                    }
                    i += 1;
                }
                if !dead {
                    if head == food {
                        score += 1;
                        if len < body.len() {
                            body[len] = body[len - 1];
                        }
                        let mut j = len;
                        while j > 0 {
                            body[j] = body[j - 1];
                            j -= 1;
                        }
                        body[0] = head;
                        len += 1;
                        entropy = entropy
                            .wrapping_mul(6364136223846793005)
                            .wrapping_add(1442695040888963407);
                        loop {
                            let fr = ((entropy >> 33) as usize % ROWS) as u8;
                            let fc = ((entropy >> 21) as usize % COLS) as u8;
                            let mut used = false;
                            let mut k = 0usize;
                            while k < len {
                                if body[k] == (fr, fc) { used = true; break; }
                                k += 1;
                            }
                            if !used {
                                food = (fr, fc);
                                break;
                            }
                            entropy = entropy.wrapping_add(7919);
                        }
                    } else {
                        let mut j = len;
                        while j > 1 {
                            body[j - 1] = body[j - 2];
                            j -= 1;
                        }
                        body[0] = head;
                    }
                }
            }
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &body, len, food, score, dead);
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, body: &[(u8, u8); ROWS * COLS],
        len: usize, food: (u8, u8), score: u32, dead: bool) {
    let cell: i16 = 20;
    let gx: i16 = (ui::cw() - cell * COLS as i16) / 2;
    let gy: i16 = 96;

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("贪吃蛇", "Snake"));
    let mut sb = ui::Buf::new();
    sb.s(ui::l("分数 ", "Score ")).num(score);
    win.text(220, 30, ui::on_color(accent), sb.str());

    for r in 0..ROWS as i16 {
        for c in 0..COLS as i16 {
            win.fill(gx + c * cell, gy + r * cell, cell - 1, cell - 1,
                     ui::card_bg());
        }
    }
    win.fill(gx + food.1 as i16 * cell + 3, gy + food.0 as i16 * cell + 3,
             cell - 7, cell - 7, ui::danger());
    let mut i = 0usize;
    while i < len {
        let seg = body[i];
        let shade = if i == 0 { accent } else { ui::text() };
        win.fill(gx + seg.1 as i16 * cell + 2, gy + seg.0 as i16 * cell + 2,
                 cell - 5, cell - 5, if dead { ui::dim() } else { shade });
        i += 1;
    }

    let msg = if dead {
        ui::l("撞到了！N 开新局", "Crashed! N for a new game")
    } else {
        ui::l("方向键转向 · N 开新局 · Esc 退出",
              "Arrows steer  N new  Esc quit")
    };
    win.text(20, CH - 26, if dead { ui::danger() } else { ui::dim() }, msg);
    win.invalidate();
}
