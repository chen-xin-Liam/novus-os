//! Novus OS - 俄罗斯方块（软件全家桶新增）。
//!
//! 10×20 场地、7 种经典方块（4 旋转态、位阵定义）：← → 移动，
//! ↑ 旋转，↓ 软降，Space 硬降；每消一行 100 分、软降 +1、硬降
//! +2·距离；堆到顶即结束，N 开新局，Esc 退出。下落每 30 tick。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 360;
const CH: i16 = 470;
const COLS: usize = 10;
const ROWS: usize = 20;

/* 七种方块 × 4 旋转，每个 16 位（4×4 位阵，1 = 实心格）。 */
const SHAPES: [[u16; 4]; 7] = [
    [0x4444, 0x0F00, 0x4444, 0x0F00], /* I */
    [0x8C40, 0x6C00, 0x8C40, 0x6C00], /* J */
    [0x4C80, 0xC600, 0x4C80, 0xC600], /* L */
    [0xCC00, 0xCC00, 0xCC00, 0xCC00], /* O */
    [0x4C40, 0x0C60, 0x4C40, 0x0C60], /* S */
    [0x0E40, 0x4C40, 0x4E00, 0x8C40], /* T */
    [0x0C60, 0x4C80, 0xC600, 0x4C40], /* Z */
];
const COLORS: [u32; 7] = [
    0x00BCD4, 0x3F51B5, 0xFF9800, 0xFDD835, 0x4CAF50, 0x9C27B0, 0xF44336,
];

#[derive(Clone, Copy)]
struct Piece {
    kind: usize,
    rot: usize,
    x: i16,
    y: i16,
}

impl Piece {
    fn cells(&self) -> [(i16, i16); 4] {
        let bits = SHAPES[self.kind][self.rot];
        let mut out = [(0i16, 0i16); 4];
        let mut n = 0usize;
        for i in 0..16usize {
            if bits >> (15 - i) & 1 == 1 {
                out[n] = (i as i16 % 4, i as i16 / 4);
                n += 1;
            }
        }
        out
    }
    fn at(&self, r: i16, c: i16) -> (i16, i16) {
        (self.y + r, self.x + c)
    }
}

fn fits(field: &[u8; ROWS * COLS], p: &Piece) -> bool {
    for (dc, dr) in p.cells() {
        let c = p.x + dc;
        let r = p.y + dr;
        if c < 0 || c >= COLS as i16 || r >= ROWS as i16 {
            return false;
        }
        if r >= 0 && field[r as usize * COLS + c as usize] != 0 {
            return false;
        }
    }
    true
}

fn merge(field: &mut [u8; ROWS * COLS], p: &Piece) -> u32 {
    for (dc, dr) in p.cells() {
        let r = p.y + dr;
        let c = p.x + dc;
        if r >= 0 {
            field[r as usize * COLS + c as usize] = (p.kind + 1) as u8;
        }
    }
    /* 消行计分。 */
    let mut score = 0u32;
    let mut r = ROWS as i16 - 1;
    while r >= 0 {
        let mut full = true;
        for c in 0..COLS {
            if field[r as usize * COLS + c] == 0 {
                full = false;
                break;
            }
        }
        if full {
            score += 100;
            let mut rr = r;
            while rr > 0 {
                for c in 0..COLS {
                    field[rr as usize * COLS + c] =
                        field[(rr - 1) as usize * COLS + c];
                }
                rr -= 1;
            }
            for c in 0..COLS {
                field[c] = 0;
            }
        } else {
            r -= 1;
        }
    }
    score
}

fn new_piece(field: &[u8; ROWS * COLS], entropy: &mut u64) -> Option<Piece> {
    *entropy = entropy
        .wrapping_mul(6364136223846793005)
        .wrapping_add(1442695040888963407);
    let p = Piece {
        kind: (((*entropy) >> 33) as usize) % 7,
        rot: 0,
        x: 3,
        y: -1,
    };
    if fits(field, &p) {
        Some(p)
    } else {
        None
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] tetris up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("俄罗斯方块", "Tetris"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut field: [u8; ROWS * COLS] = [0; ROWS * COLS];
    let mut entropy: u64 = 0xABCD;
    let mut cur = new_piece(&field, &mut entropy);
    let mut score: u32 = 0;
    let mut over = false;
    let mut tick: u64 = 0;

    draw(&mut win, accent, &field, cur, score, over);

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
                    } else if over {
                        if k == b'N' as u32 || k == b'n' as u32 {
                            field = [0; ROWS * COLS];
                            score = 0;
                            cur = new_piece(&field, &mut entropy);
                            over = cur.is_none();
                            redraw = true;
                        }
                    } else if k == wm::KEY_LEFT {
                        if let Some(p) = cur {
                            let mut np = p;
                            np.x -= 1;
                            if fits(&field, &np) {
                                cur = Some(np);
                                redraw = true;
                            }
                        }
                    } else if k == wm::KEY_RIGHT {
                        if let Some(p) = cur {
                            let mut np = p;
                            np.x += 1;
                            if fits(&field, &np) {
                                cur = Some(np);
                                redraw = true;
                            }
                        }
                    } else if k == wm::KEY_UP {
                        if let Some(p) = cur {
                            let mut np = p;
                            np.rot = (np.rot + 1) % 4;
                            if fits(&field, &np) {
                                cur = Some(np);
                                redraw = true;
                            }
                        }
                    } else if k == wm::KEY_DOWN {
                        if let Some(p) = cur {
                            let mut np = p;
                            np.y += 1;
                            if fits(&field, &np) {
                                cur = Some(np);
                                score += 1;
                                redraw = true;
                            }
                        }
                    } else if k == b' ' as u32 {
                        if let Some(p) = cur {
                            let mut np = p;
                            while fits(&field, &np) {
                                np.y += 1;
                                score += 2;
                            }
                            np.y -= 1;
                            score -= 2;
                            if fits(&field, &np) {
                                score += 2;
                            }
                            score = score.max(0);
                            score += merge(&mut field, &np);
                            cur = new_piece(&field, &mut entropy);
                            over = cur.is_none();
                            redraw = true;
                        }
                    } else if k == b'N' as u32 || k == b'n' as u32 {
                        field = [0; ROWS * COLS];
                        score = 0;
                        cur = new_piece(&field, &mut entropy);
                        over = cur.is_none();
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
        if !over && tick % 30 == 0 {
            if let Some(p) = cur {
                let mut np = p;
                np.y += 1;
                if fits(&field, &np) {
                    cur = Some(np);
                } else {
                    score += merge(&mut field, &p);
                    cur = new_piece(&field, &mut entropy);
                    if cur.is_none() {
                        over = true;
                    }
                }
                redraw = true;
            }
        }
        if redraw {
            draw(&mut win, accent, &field, cur, score, over);
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, field: &[u8; ROWS * COLS],
        cur: Option<Piece>, score: u32, over: bool) {
    let cell: i16 = 16;
    let gx: i16 = (ui::cw() - cell * COLS as i16) / 2;
    let gy: i16 = 86;

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("俄罗斯方块", "Tetris"));
    let mut sb = ui::Buf::new();
    sb.s(ui::l("分数 ", "Score ")).num(score);
    win.text(200, 28, ui::on_color(accent), sb.str());

    for i in 0..ROWS * COLS {
        let r = i / COLS;
        let c = i % COLS;
        let v = field[i];
        win.fill(gx + c as i16 * cell, gy + r as i16 * cell, cell - 1, cell - 1,
                 if v != 0 { COLORS[(v - 1) as usize] } else { ui::card_bg() });
    }
    if let Some(p) = cur {
        for (dc, dr) in p.cells() {
            let c = p.x + dc;
            let r = p.y + dr;
            if r >= 0 && c >= 0 && c < COLS as i16 && r < ROWS as i16 {
                win.fill(gx + c * cell, gy + r * cell, cell - 1, cell - 1,
                         COLORS[p.kind]);
            }
        }
    }
    let msg = if over {
        ui::l("堆到顶了！N 开新局", "Stacked! N for a new game")
    } else {
        ui::l("←→ 移动 · ↑ 旋转 · ↓ 软降 · 空格 硬降 · N 新局",
              "L/R move  Up rotate  Down soft  Space hard  N new")
    };
    win.text(16, CH - 24, if over { ui::danger() } else { ui::dim() }, msg);
    win.invalidate();
}
