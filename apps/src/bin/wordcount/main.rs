//! Novus OS - 字数统计（软件全家桶新增）。
//!
//! 键入文本实时统计：字符数（Unicode 码点）、字节数、单词数（空白
//! 分隔）、行数；最长的行与平均行长。Back 删除、C 清空、Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 440;
const CH: i16 = 330;
const INPUT_MAX: usize = 512;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] wordcount up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("字数统计", "Word Count"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut input = [0u8; INPUT_MAX];
    let mut n = 0usize;

    draw(&mut win, accent, &input, n);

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
                    } else if k == wm::KEY_BACK {
                        if n > 0 {
                            let mut i = n - 1;
                            while i > 0 && input[i] & 0xC0 == 0x80 {
                                i -= 1;
                            }
                            n = i;
                            input[n] = 0;
                        }
                        redraw = true;
                    } else if k == b'C' as u32 || k == b'c' as u32 {
                        input = [0; INPUT_MAX];
                        n = 0;
                        redraw = true;
                    } else if k == wm::KEY_ENTER {
                        if n + 1 < INPUT_MAX {
                            input[n] = b'\n';
                            n += 1;
                            input[n] = 0;
                        }
                        redraw = true;
                    } else if (0x20..=0x10FFFF).contains(&k) && k != 0x7F {
                        if let Some(ch) = core::char::from_u32(k) {
                            let mut enc = [0u8; 4];
                            let bytes = ch.encode_utf8(&mut enc).as_bytes();
                            if n + bytes.len() < INPUT_MAX {
                                input[n..n + bytes.len()]
                                    .copy_from_slice(bytes);
                                n += bytes.len();
                                input[n] = 0;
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
            draw(&mut win, accent, &input, n);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, input: &[u8], n: usize) {
    /* 统计。 */
    let mut chars = 0usize;
    let mut words = 0usize;
    let mut lines = 1usize;
    let mut in_word = false;
    let mut longest = 0usize;
    let mut cur_line = 0usize;
    let mut i = 0usize;
    while i < n {
        let b = input[i];
        if b & 0xC0 != 0x80 {
            chars += 1;
        }
        if b == b'\n' {
            if cur_line > longest {
                longest = cur_line;
            }
            cur_line = 0;
            lines += 1;
            in_word = false;
        } else {
            cur_line += 1;
            if b == b' ' || b == b'\t' {
                in_word = false;
            } else if !in_word {
                in_word = true;
                words += 1;
            }
        }
        i += 1;
    }
    if cur_line > longest {
        longest = cur_line;
    }

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("字数统计", "Word Count"));

    ui::card(win, 16, 78, ui::cw() - 32, 56);
    win.text(28, 86, ui::dim(), ui::l("输入", "Input"));
    /* 显示前 8 行截断预览。 */
    let text = core::str::from_utf8(&input[..n]).unwrap_or("");
    let mut shown = ui::Buf::new();
    let mut cnt = 0usize;
    for c in text.chars() {
        if c == '\n' {
            shown.s(" | ");
        } else {
            shown.s(c.encode_utf8(&mut [0u8; 4]));
        }
        cnt += 1;
        if cnt >= 64 {
            break;
        }
    }
    win.text(28, 106, ui::text(), shown.str());

    ui::card(win, 16, 148, ui::cw() - 32, 116);
    let rows: [(&str, usize); 5] = [
        (ui::l("字符", "Chars"), chars),
        (ui::l("字节", "Bytes"), n),
        (ui::l("单词", "Words"), words),
        (ui::l("行数", "Lines"), lines),
        (ui::l("最长行字符", "Longest line"), longest),
    ];
    let mut y: i16 = 158;
    for (label, v) in rows {
        win.text(28, y, ui::dim(), label);
        let mut b = [0u8; 12];
        win.text(200, y, ui::text(), ui::fmt_u32(v as u32, &mut b));
        y += 20;
    }

    win.text(16, CH - 22, ui::dim(),
             ui::l("键入文本 · 回车换行 · Back 删除 · C 清空 · Esc 退出",
                   "Type text  Enter newline  Back delete  C clear  Esc quit"));
    win.invalidate();
}
