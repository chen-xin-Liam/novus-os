//! Novus OS - 字体查看器。
//!
//! 系统字体的样张页：普通/大号/斜体各级字号、中英示例句，以及
//! ASCII 可打印字符的字形抽样网格。字号由渲染器的两级字号决定，
//! 这里如实展示两级而不是伪造中间字号。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 560;
const CH: i16 = 420;

const GRID_X: i16 = 20;
const GRID_Y: i16 = 300;
const CELL: i16 = 22;

const SAMPLES: [(&str, &str, u8); 5] = [
    /* (标签, 样张, 渲染级别 0=普通 1=大 2=斜体 3=大斜体) */
    ("常规", "The quick brown fox jumps over the lazy dog 0123456789", 0),
    ("大号", "Novus OS 0123456789", 1),
    ("斜体", "敏捷的棕色狐狸跳过懒惰的狗 0123456789", 2),
    ("大号斜体", "系统字体样张", 3),
    ("段落", "快速狐狸跳过懒惰的狗；东航航班经停沪杭。包公删稿谢客，查勘湖光山色。", 0),
];

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] fontview up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("字体查看器", "Font Viewer"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    loop {
        let mut redraw = false;
        let mut quit = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => {
                    quit = true;
                }
                _ => {}
            }
        }
        if quit {
            win.destroy();
            sys::exit(0);
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        /* 字体查看器是静态样张，只在主题/语言变化时重画。 */
        if redraw {
            win.clear();
            ui::page(&mut win, ui::cw(), ui::ch(),
                     ui::l("字体查看器", "Font Viewer"),
                     ui::l("系统内置字体样张", "Built-in font specimen"));
            let mut y = 70;
            for (label, sample, level) in SAMPLES.iter() {
                win.text(ui::content_x(), y, ui::accent(), label);
                y += 18;
                let text = ui::fit(sample, ui::content_w());
                match level {
                    1 => win.text_big(ui::content_x(), y, ui::text(), text),
                    2 => win.text_slant(ui::content_x(), y, ui::text(), text),
                    3 => win.text_big_slant(ui::content_x(), y, ui::text(), text),
                    _ => win.text(ui::content_x(), y, ui::text(), text),
                }
                y += if *level >= 1 { 34 } else { 26 };
            }

            /* ASCII 可打印字符网格（两行）。 */
            ui::section(&mut win, GRID_X, GRID_Y - 18, ui::l("字形抽样", "Glyph sample"));
            let mut i = 0;
            let mut ch_code = 0x21u32;
            while ch_code <= 0x7E && i < 64 {
                let col = i % 32;
                let row = i / 32;
                let x = GRID_X + col * CELL;
                let yy = GRID_Y + row * CELL;
                win.fill(x, yy, CELL - 3, CELL - 3, ui::card_bg());
                win.frame(x, yy, CELL - 3, CELL - 3, ui::line());
                let s = [ch_code as u8];
                win.text(x + 5, yy + 5, ui::text(),
                         core::str::from_utf8(&s).unwrap_or("."));
                ch_code += 1;
                i += 1;
            }
            win.invalidate();
        }
        sys::sleep_ticks(1);
    }
}
