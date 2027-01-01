//! Novus OS - 待办清单（软件全家桶新增）。
//!
//! 最多 16 条待办：底部输入行键入文本、回车添加；↑↓ 选中、Del 删除、
//! 空格切换完成态（完成项划线变灰）。每次变更自动保存到 /tmp/todo.txt
//! （逐行 UTF-8），启动时读取——消费 5-10 的 tmpfs。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 440;
const CH: i16 = 360;
const MAX_ITEMS: usize = 16;
const ITEM_MAX: usize = 48;
const PATH: &str = "/tmp/todo.txt";

struct State {
    text: [[u8; ITEM_MAX]; MAX_ITEMS],
    tlen: [usize; MAX_ITEMS],
    done: [bool; MAX_ITEMS],
    count: usize,
    sel: usize,
    input: [u8; ITEM_MAX],
    input_n: usize,
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] todo up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("待办清单", "To-Do List"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State {
        text: [[0; ITEM_MAX]; MAX_ITEMS],
        tlen: [0; MAX_ITEMS],
        done: [false; MAX_ITEMS],
        count: 0,
        sel: 0,
        input: [0; ITEM_MAX],
        input_n: 0,
    };
    load(&mut st);

    draw(&mut win, accent, &st);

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
                        save(&st);
                        win.destroy();
                        sys::exit(0);
                    } else if k == wm::KEY_ENTER {
                        if st.input_n > 0 && st.count < MAX_ITEMS {
                            for i in (st.sel..st.count).rev() {
                                st.text[i + 1] = st.text[i];
                                st.tlen[i + 1] = st.tlen[i];
                                st.done[i + 1] = st.done[i];
                            }
                            st.text[st.sel] = st.input;
                            st.tlen[st.sel] = st.input_n;
                            st.done[st.sel] = false;
                            st.count += 1;
                            st.input = [0; ITEM_MAX];
                            st.input_n = 0;
                            save(&st);
                        }
                        redraw = true;
                    } else if k == wm::KEY_BACK {
                        if st.input_n > 0 {
                            let mut i = st.input_n - 1;
                            while i > 0 && st.input[i] & 0xC0 == 0x80 {
                                i -= 1;
                            }
                            st.input_n = i;
                            st.input[st.input_n] = 0;
                        }
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        if st.count > 0 {
                            st.sel = st.sel.saturating_sub(1);
                        }
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        if st.count > 0 {
                            st.sel = (st.sel + 1).min(st.count - 1);
                        }
                        redraw = true;
                    } else if k == wm::KEY_DELETE {
                        if st.count > 0 {
                            for i in st.sel..st.count.saturating_sub(1) {
                                st.text[i] = st.text[i + 1];
                                st.tlen[i] = st.tlen[i + 1];
                                st.done[i] = st.done[i + 1];
                            }
                            st.count -= 1;
                            st.sel = st.sel.min(st.count.saturating_sub(1));
                            save(&st);
                        }
                        redraw = true;
                    } else if k == b' ' as u32 && st.count > 0 {
                        st.done[st.sel] = !st.done[st.sel];
                        save(&st);
                        redraw = true;
                    } else if (0x20..=0x7E).contains(&k) {
                        if st.input_n + 1 < ITEM_MAX {
                            st.input[st.input_n] = k as u8;
                            st.input_n += 1;
                            st.input[st.input_n] = 0;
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
            draw(&mut win, accent, &st);
        }
        sys::sleep_ticks(1);
    }
}

fn load(st: &mut State) {
    let Some(fd) = fs::open(PATH, false) else { return };
    let mut buf = [0u8; 2048];
    let n = fs::read(fd, &mut buf);
    fs::close(fd);
    let text = core::str::from_utf8(&buf[..n.max(0) as usize]).unwrap_or("");
    for line in text.split('\n') {
        if st.count >= MAX_ITEMS {
            break;
        }
        let line = line.strip_suffix('\r').unwrap_or(line);
        if line.is_empty() {
            continue;
        }
        let (done, content) = if let Some(rest) = line.strip_prefix("[x] ") {
            (true, rest)
        } else if let Some(rest) = line.strip_prefix("[ ] ") {
            (false, rest)
        } else {
            (false, line)
        };
        let mut len = 0usize;
        for &c in content.as_bytes() {
            if len + 1 < ITEM_MAX {
                st.text[st.count][len] = c;
                len += 1;
            }
        }
        st.tlen[st.count] = len;
        st.done[st.count] = done;
        st.count += 1;
    }
}

fn save(st: &State) {
    let Some(fd) = fs::open_flags(PATH, fs::CREATE | fs::TRUNC) else {
        return;
    };
    let mut buf = [0u8; 2048];
    let mut n = 0usize;
    for i in 0..st.count {
        if n + st.tlen[i] + 5 > buf.len() {
            break;
        }
        let tag: &[u8] = if st.done[i] { b"[x] " } else { b"[ ] " };
        buf[n..n + 4].copy_from_slice(tag);
        n += 4;
        buf[n..n + st.tlen[i]].copy_from_slice(&st.text[i][..st.tlen[i]]);
        n += st.tlen[i];
        buf[n] = b'\n';
        n += 1;
    }
    let _ = fs::write(fd, &buf[..n]);
    fs::close(fd);
}

fn draw(win: &mut wm::Win, accent: u32, st: &State) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("待办清单", "To-Do List"));
    let mut sb = ui::Buf::new();
    sb.s(ui::l("已完成 ", "Done ")).num(st.done.iter().filter(|&&d| d).count() as u32)
      .s(" / ").num(st.count as u32);
    win.text(220, 28, ui::on_color(accent), sb.str());

    let mut y: i16 = 80;
    for i in 0..st.count {
        let selected = i == st.sel;
        if selected {
            win.fill(12, y - 3, ui::cw() - 24, 22, ui::card_bg());
        }
        win.text(16, y,
                 if st.done[i] { ui::dim() } else { ui::text() },
                 if st.done[i] { "[x]" } else { "[ ]" });
        let text = core::str::from_utf8(&st.text[i][..st.tlen[i]]).unwrap_or("");
        if st.done[i] {
            win.text(52, y, ui::dim(), text);
        } else {
            win.text(52, y, ui::text(), text);
        }
        if selected {
            win.text(ui::cw() - 40, y, accent, "<");
        }
        y += 24;
    }
    if st.count == 0 {
        win.text(20, y, ui::dim(),
                 ui::l("（空）键入待办后回车添加", "(empty) type and press Enter"));
        y += 24;
    }

    /* 输入行。 */
    win.frame(12, CH - 52, ui::cw() - 24, 24, accent);
    let mut shown = [0u8; ITEM_MAX + 2];
    let mut sn = 0usize;
    for &c in st.input[..st.input_n].iter() {
        if sn + 1 < shown.len() {
            shown[sn] = c;
            sn += 1;
        }
    }
    if sn < shown.len() {
        shown[sn] = b'_';
        sn += 1;
    }
    win.text(20, CH - 48, ui::text(),
             core::str::from_utf8(&shown[..sn]).unwrap_or(""));

    win.text(16, CH - 22, ui::dim(),
             ui::l("回车 添加 · ↑↓ 选中 · Del 删除 · 空格 完成 · 自动存 /tmp/todo.txt",
                   "Enter add  Up/Down  Del remove  Space done  saved to /tmp"));
    win.invalidate();
}
