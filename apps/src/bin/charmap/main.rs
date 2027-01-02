//! Novus OS - 字符映射表。
//!
//! 按 Unicode 区块翻页浏览字体字形：16x7 网格，点击一格在底部放大
//! 预览并给出 U+ 码点。每帧 112 个单元文本 + 少量 UI 文本，仍在
//! MAX_TEXTS 预算内。没有 alloc：每帧把选中区块的字符编码进一个
//! 固定缓冲，再按格切片。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 640;
const CH: i16 = 420;

const COLS: usize = 16;
const ROWS: usize = 7;
const CELL_W: i16 = 33;
const CELL_H: i16 = 34;
const GRID_X: i16 = 24;
const GRID_Y: i16 = 96;

const BLOCKS: [(&str, u32); 8] = [
    ("基本拉丁", 0x0020),
    ("拉丁补充", 0x00C0),
    ("希腊字母", 0x0370),
    ("西里尔", 0x0400),
    ("常用标点", 0x2010),
    ("平假名", 0x3040),
    ("片假名", 0x30A0),
    ("CJK 统一", 0x4E00),
];

struct State {
    block: usize,
    page: u32, /* 区块内的 256 页偏移 */
    sel: u32,  /* 选中的码点，0 表示无 */
}

impl State {
    fn base(&self) -> u32 {
        BLOCKS[self.block].1 + self.page * 256
    }
}

fn cell_rect(col: usize, row: usize) -> (i16, i16, i16, i16) {
    (GRID_X + (col as i16) * CELL_W, GRID_Y + (row as i16) * CELL_H,
     CELL_W - 3, CELL_H - 3)
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("字符映射表", "Character Map"),
             ui::l("点选字符查看码点", "Click a glyph to see its code point"));

    /* 区块行。 */
    let mut bx = 24;
    for (i, (name, _)) in BLOCKS.iter().enumerate() {
        let w = (ui::width(name) + 16).max(64);
        if i == st.block {
            ui::button(win, bx, 62, w, 24, name, accent);
        } else {
            ui::ghost(win, bx, 62, w, 24, name);
        }
        bx += w + 6;
        if bx > ui::cw() - 80 {
            break;
        }
    }

    /* 网格。把每格字符编码进共享缓冲，然后按格切片成 &str。 */
    let mut buf = [0u8; 8 * COLS * ROWS];
    let mut texts: [&str; COLS * ROWS] = [""; COLS * ROWS];
    let base = st.base();
    let mut rest: &mut [u8] = &mut buf;
    let mut i = 0;
    while i < COLS * ROWS {
        let cp = base + i as u32;
        let (cell, tail) = rest.split_at_mut(8);
        rest = tail;
        if let Some(ch) = char::from_u32(cp) {
            texts[i] = ch.encode_utf8(cell);
        }
        i += 1;
    }
    for row in 0..ROWS {
        for col in 0..COLS {
            let i = row * COLS + col;
            let (x, y, w, h) = cell_rect(col, row);
            win.fill(x, y, w, h, ui::card_bg());
            let selected = st.sel != 0 && st.sel == base + i as u32;
            win.frame(x, y, w, h, if selected { accent } else { ui::line() });
            if !texts[i].is_empty() {
                let cx = x + (w - ui::width(texts[i])) / 2;
                win.text(cx, y + 7, if selected { accent } else { ui::text() }, texts[i]);
            }
        }
    }

    /* 底部预览。 */
    ui::card(win, 24, GRID_Y + (ROWS as i16) * CELL_H + 6, ui::cw() - 48, 56);
    if st.sel != 0 {
        let mut pb = [0u8; 8];
        let mut big = "";
        if let Some(c) = char::from_u32(st.sel) {
            big = c.encode_utf8(&mut pb);
        }
        win.text_big(40, GRID_Y + (ROWS as i16) * CELL_H + 18, ui::text(), big);
        let mut ib = [0u8; 48];
        let info = ufmt(st.sel, &mut ib);
        win.text(120, GRID_Y + (ROWS as i16) * CELL_H + 24, ui::dim(), info);
    } else {
        win.text(40, GRID_Y + (ROWS as i16) * CELL_H + 24, ui::dim(),
                 ui::l("未选中字符", "Nothing selected"));
    }

    /* 翻页。 */
    ui::ghost(win, ui::cw() - 150, 62, 60, 24, "<");
    ui::ghost(win, ui::cw() - 84, 62, 60, 24, ">");
    win.invalidate();
}

fn ufmt(cp: u32, buf: &mut [u8]) -> &str {
    /* "U+XXXX (dec)" */
    const HEX: &[u8] = b"0123456789ABCDEF";
    let mut n = 0;
    buf[n] = b'U';
    n += 1;
    buf[n] = b'+';
    n += 1;
    let mut started = false;
    let mut shift = 28;
    while shift >= 0 {
        let d = ((cp >> shift) & 0xF) as usize;
        if d != 0 || started || shift == 0 {
            buf[n] = HEX[d];
            n += 1;
            started = true;
        }
        shift -= 4;
    }
    buf[n] = b' ';
    n += 1;
    buf[n] = b'(';
    n += 1;
    let mut db = [0u8; 16];
    let ds = ui::fmt_u32(cp, &mut db);
    for &c in ds.as_bytes() {
        buf[n] = c;
        n += 1;
    }
    buf[n] = b')';
    n += 1;
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn block_rect(i: usize) -> (i16, i16, i16, i16) {
    let mut bx = 24;
    for (j, (name, _)) in BLOCKS.iter().enumerate() {
        let w = (ui::width(name) + 16).max(64);
        if j == i {
            return (bx, 62, w, 24);
        }
        bx += w + 6;
    }
    (0, 0, 0, 0)
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] charmap up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("字符映射表", "Character Map"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut st = State { block: 0, page: 0, sel: 0 };
    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    let mut handled = false;
                    for i in 0..BLOCKS.len() {
                        if ui::inside(block_rect(i), mx, my) {
                            st.block = i;
                            st.page = 0;
                            handled = true;
                        }
                    }
                    if !handled && ui::inside((ui::cw() - 150, 62, 60, 24), mx, my) {
                        if st.page > 0 {
                            st.page -= 1;
                        }
                        handled = true;
                    }
                    if !handled && ui::inside((ui::cw() - 84, 62, 60, 24), mx, my) {
                        if st.page < 63 {
                            st.page += 1;
                        }
                        handled = true;
                    }
                    if !handled {
                        /* 网格命中。 */
                        for row in 0..ROWS {
                            for col in 0..COLS {
                                if ui::inside(cell_rect(col, row), mx, my) {
                                    st.sel = st.base() + (row * COLS + col) as u32;
                                    handled = true;
                                }
                            }
                        }
                    }
                    if handled {
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL => {
                    if m.wheel > 0 && st.page > 0 {
                        st.page -= 1;
                    } else if m.wheel < 0 && st.page < 63 {
                        st.page += 1;
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => {
                    win.destroy();
                    sys::exit(0);
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
