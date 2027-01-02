//! Novus OS - 记忆翻牌（软件全家桶新增）。
//!
//! 4×4 八对翻牌配对：方向键移动选择，空格/回车翻牌，两张不一致会在
//! 短暂展示后盖回；配对成功保持翻开并计步。P 全部配对后胜利，N 开
//! 新局，Esc 退出。洗牌熵来自调度器单调 tick 与按键计数。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 360;
const CH: i16 = 420;
const N: usize = 4;
const CARD: i16 = 66;
const GX: i16 = 20;
const GY: i16 = 90;
const FLIP_BACK_TICKS: u32 = 45;

const FACES: [u8; 8] = [b'A', b'B', b'C', b'D', b'E', b'F', b'G', b'H'];

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] memory up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("记忆翻牌", "Memory"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut face: [u8; 16] = [0; 16];
    let mut state: [u8; 16] = [0; 16]; /* 0 背面 1 翻开 2 已配对 */
    let mut cx = 0usize;
    let mut cy = 0usize;
    let mut open: [usize; 2] = [16, 16];
    let mut open_n = 0usize;
    let mut cooldown = 0u32;
    let mut moves = 0u32;
    let mut pairs = 0u32;
    let mut entropy: u64 = sys::sleep_ticks(0) as u64 | 1;
    shuffle(&mut face, &mut entropy);
    let mut won = false;

    draw(&mut win, accent, &face, &state, cx, cy, moves, pairs, won);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    let k32 = k as u32;
                    entropy = entropy
                        .wrapping_mul(6364136223846793005)
                        .wrapping_add(k32 as u64 | 1);
                    if k32 == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    } else if k32 == wm::KEY_UP && cy > 0 {
                        cy -= 1;
                        redraw = true;
                    } else if k32 == wm::KEY_DOWN && cy < N - 1 {
                        cy += 1;
                        redraw = true;
                    } else if k32 == wm::KEY_LEFT && cx > 0 {
                        cx -= 1;
                        redraw = true;
                    } else if k32 == wm::KEY_RIGHT && cx < N - 1 {
                        cx += 1;
                        redraw = true;
                    } else if k32 == b'N' as u32 || k32 == b'n' as u32 {
                        shuffle(&mut face, &mut entropy);
                        state = [0; 16];
                        cx = 0;
                        cy = 0;
                        open = [16, 16];
                        open_n = 0;
                        cooldown = 0;
                        moves = 0;
                        pairs = 0;
                        won = false;
                        redraw = true;
                    } else if (k32 == b' ' as u32) || (k32 == wm::KEY_ENTER) {
                        let i = cy * N + cx;
                        if !won && state[i] == 0 && open_n < 2 && cooldown == 0 {
                            state[i] = 1;
                            open[open_n] = i;
                            open_n += 1;
                            if open_n == 2 {
                                moves += 1;
                                if face[open[0]] == face[open[1]] {
                                    state[open[0]] = 2;
                                    state[open[1]] = 2;
                                    pairs += 1;
                                    open_n = 0;
                                    if pairs == 8 {
                                        won = true;
                                    }
                                } else {
                                    cooldown = FLIP_BACK_TICKS;
                                }
                            }
                            redraw = true;
                        }
                    }
                }
                _ => {}
            }
        }
        if cooldown > 0 {
            cooldown -= 1;
            if cooldown == 0 && open_n == 2 {
                state[open[0]] = 0;
                state[open[1]] = 0;
                open_n = 0;
                redraw = true;
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &face, &state, cx, cy, moves, pairs, won);
        }
        sys::sleep_ticks(1);
    }
}

fn shuffle(face: &mut [u8; 16], entropy: &mut u64) {
    /* 八对面牌：A..H 各两张。 */
    for i in 0..16usize {
        face[i] = FACES[i / 2];
    }
    /* Fisher-Yates，熵来自调度器 tick 与按键计数。 */
    for i in (1..16usize).rev() {
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        let j = ((*entropy >> 33) as usize) % (i + 1);
        let t = face[i];
        face[i] = face[j];
        face[j] = t;
    }
}

fn draw(win: &mut wm::Win, accent: u32, face: &[u8; 16], state: &[u8; 16],
        cx: usize, cy: usize, moves: u32, pairs: u32, won: bool) {
    let mut tb = ui::Buf::new();

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("记忆翻牌", "Memory"));
    tb.clear().s(ui::l("步数 ", "Moves ")).num(moves);
    win.text(ui::cw() - ui::width(tb.str()) - 16, 30, ui::on_color(accent),
             tb.str());

    for r in 0..N {
        for c in 0..N {
            let i = r * N + c;
            let x = GX + c as i16 * (CARD + 8);
            let y = GY + r as i16 * (CARD + 8);
            let sel = r == cy && c == cx;
            let bg = if state[i] == 2 {
                ui::good()
            } else if state[i] == 1 {
                ui::card_bg()
            } else {
                accent
            };
            win.round_fill(x, y, CARD, CARD, 8, bg);
            if sel {
                win.round_frame(x, y, CARD, CARD, 8, ui::text());
            }
            if state[i] != 0 {
                tb.clear().byte(face[i]);
                win.text_big(x + CARD / 2 - 8, y + CARD / 2 - 14,
                             if state[i] == 2 { ui::on_color(ui::good()) } else { ui::text() },
                             tb.str());
            } else {
                win.text(x + CARD / 2 - 4, y + CARD / 2 - 9,
                         ui::on_color(accent), "?");
            }
        }
    }

    if won {
        win.fill(0, CH - 64, ui::cw(), 40, ui::good());
        win.text_big(24, CH - 56, ui::on_color(ui::good()),
                     ui::l("全部配对完成!", "All pairs found!"));
    }
    win.text(16, CH - 22, ui::dim(),
             ui::l("方向键选择 · 空格翻牌 · N 新局 · Esc 退出",
                   "Arrows select  Space flip  N new  Esc quit"));
    win.invalidate();
}
