//! Novus OS - 事件查看器。
//!
//! 读取内核日志环（sys::dmesg，本次与上次两次启动各 8 KiB），按
//! 级别（信息/警告/错误）或关键字过滤，滚动浏览，点选一行在底部
//! 看全文。级别按日志行的标记串识别（[info]/WARN/FAIL/panic）。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 640;
const CH: i16 = 430;

const LOG_MAX: usize = 8 * 1024;
const LINES_MAX: usize = 220;

const SEV_ALL: u8 = 0;
const SEV_INFO: u8 = 1;
const SEV_WARN: u8 = 2;
const SEV_ERR: u8 = 3;

const TABS: [(&str, u8); 4] = [
    ("全部", SEV_ALL), ("信息", SEV_INFO), ("警告", SEV_WARN), ("错误", SEV_ERR),
];

const LIST_X: i16 = 10;
const LIST_Y: i16 = 100;
const LIST_W: i16 = CW - 20;
const LIST_H: i16 = 230;

const LINE_H: i16 = 16;

/* 一次启动的日志。 */
struct Log {
    buf: [u8; LOG_MAX],
    len: usize,
}

/* 切行后的视图行：指向 log 缓冲的起止。 */
struct View {
    start: [u16; LINES_MAX],
    end: [u16; LINES_MAX],
    n: usize,
}

fn line_sev(line: &[u8]) -> u8 {
    let has = |needle: &[u8]| -> bool {
        if needle.len() > line.len() {
            return false;
        }
        for i in 0..=(line.len() - needle.len()) {
            let mut ok = true;
            for j in 0..needle.len() {
                if line[i + j] != needle[j] {
                    ok = false;
                    break;
                }
            }
            if ok {
                return true;
            }
        }
        false
    };
    if has(b"panic") || has(b"FAIL") || has(b"[err]") || has(b"[FATAL]") {
        SEV_ERR
    } else if has(b"WARN") || has(b"[warn]") {
        SEV_WARN
    } else {
        SEV_INFO
    }
}

fn build_view(log: &Log, sev: u8, filter: &[u8], view: &mut View) {
    view.n = 0;
    let mut i = 0;
    while i < log.len && view.n < LINES_MAX {
        let mut e = i;
        while e < log.len && log.buf[e] != b'\n' {
            e += 1;
        }
        let line = &log.buf[i..e];
        let mut pass = sev == SEV_ALL || line_sev(line) == sev;
        if pass && filter.len() > 0 {
            pass = false;
            if filter.len() <= line.len() {
                for k in 0..=(line.len() - filter.len()) {
                    let mut ok = true;
                    for j in 0..filter.len() {
                        if line[k + j] != filter[j] {
                            ok = false;
                            break;
                        }
                    }
                    if ok {
                        pass = true;
                        break;
                    }
                }
            }
        }
        if pass {
            view.start[view.n] = i as u16;
            view.end[view.n] = e as u16;
            view.n += 1;
        }
        i = e + 1;
    }
}

fn load_log(log: &mut Log, previous: bool) {
    log.len = 0;
    let n = sys::dmesg(&mut log.buf, previous);
    if n > 0 {
        log.len = (n as usize).min(LOG_MAX);
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] eventvwr up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("事件查看器", "Event Viewer"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut log = Log { buf: [0; LOG_MAX], len: 0 };
    load_log(&mut log, false);
    let mut view = View { start: [0; LINES_MAX], end: [0; LINES_MAX], n: 0 };
    let mut sev = SEV_ALL;
    let mut filter = [0u8; 32];
    let mut filter_n = 0usize;
    let mut filter_focus = false;
    let mut scroll = 0usize;
    let mut sel: usize = usize::MAX;
    build_view(&log, sev, &filter[..filter_n], &mut view);

    loop {
        let mut redraw = false;
        let mut quit = false;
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
                    for (i, (_, kind)) in TABS.iter().enumerate() {
                        if ui::inside((LIST_X + (i as i16) * 78, 56, 72, 24), mx, my) {
                            sev = *kind;
                            sel = usize::MAX;
                            build_view(&log, sev, &filter[..filter_n], &mut view);
                            scroll = 0;
                            redraw = true;
                        }
                    }
                    if ui::inside((LIST_X + LIST_W - 172, 56, 80, 24), mx, my) {
                        filter_focus = true;
                        redraw = true;
                    }
                    if ui::inside((LIST_X + LIST_W - 86, 56, 86, 24), mx, my) {
                        /* 刷新：重读两次启动的日志。 */
                        load_log(&mut log, false);
                        sel = usize::MAX;
                        build_view(&log, sev, &filter[..filter_n], &mut view);
                        redraw = true;
                    }
                    if ui::inside((LIST_X, LIST_Y, LIST_W, LIST_H), mx, my) {
                        filter_focus = false;
                        let row = scroll + (((my as i16 - LIST_Y) / LINE_H).max(0) as usize);
                        if row < view.n {
                            sel = row;
                        } else {
                            sel = usize::MAX;
                        }
                        redraw = true;
                    } else if !ui::inside((LIST_X + LIST_W - 172, 56, 80, 24), mx, my) {
                        filter_focus = false;
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL => {
                    let max_scroll = view.n.saturating_sub(1);
                    if m.wheel > 0 && scroll > 0 {
                        scroll -= 1;
                    } else if m.wheel < 0 && scroll < max_scroll {
                        scroll += 1;
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC && !filter_focus {
                        quit = true;
                        break;
                    }
                    if filter_focus {
                        match k {
                            wm::KEY_ENTER | wm::KEY_ESC => {
                                filter_focus = false;
                                build_view(&log, sev, &filter[..filter_n], &mut view);
                                scroll = 0;
                                redraw = true;
                            }
                            wm::KEY_BACK => {
                                if filter_n > 0 {
                                    let mut i = filter_n - 1;
                                    while i > 0 && filter[i] & 0xC0 == 0x80 {
                                        i -= 1;
                                    }
                                    filter_n = i;
                                    build_view(&log, sev, &filter[..filter_n], &mut view);
                                }
                                redraw = true;
                            }
                            c if (0x20..=0x10FFFF).contains(&c) && c != 0x7F => {
                                if let Some(ch) = core::char::from_u32(c) {
                                    let mut enc = [0u8; 4];
                                    let bytes = ch.encode_utf8(&mut enc).as_bytes();
                                    if filter_n + bytes.len() < filter.len() {
                                        filter[filter_n..filter_n + bytes.len()]
                                            .copy_from_slice(bytes);
                                        filter_n += bytes.len();
                                        build_view(&log, sev, &filter[..filter_n], &mut view);
                                    }
                                }
                                redraw = true;
                            }
                            _ => {}
                        }
                    }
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
        if redraw {
            win.clear();
            ui::page(&mut win, ui::cw(), ui::ch(),
                     ui::l("事件查看器", "Event Viewer"),
                     ui::l("内核日志环", "Kernel log ring"));
            for (i, (name, kind)) in TABS.iter().enumerate() {
                let (x, y, w, h) = (LIST_X + (i as i16) * 78, 56, 72, 24);
                if sev == *kind {
                    ui::button(&mut win, x, y, w, h, name, accent);
                } else {
                    ui::ghost(&mut win, x, y, w, h, name);
                }
            }
            /* 过滤框。 */
            let fx = LIST_X + LIST_W - 172;
            win.fill(fx, 56, 80, 24, ui::card_bg());
            win.frame(fx, 56, 80, 24, if filter_focus { accent } else { ui::line() });
            let fs = core::str::from_utf8(&filter[..filter_n]).unwrap_or("");
            win.text(fx + 6, 62, ui::dim(), ui::fit(fs, 68));
            ui::ghost(&mut win, fx + 86, 56, 86, 24, ui::l("刷新", "Refresh"));

            /* 列表。 */
            win.fill(LIST_X, LIST_Y, LIST_W, LIST_H, ui::canvas());
            win.frame(LIST_X, LIST_Y, LIST_W, LIST_H, ui::line());
            let mut y = LIST_Y + 4;
            let mut row = scroll;
            while row < view.n && y + LINE_H <= LIST_Y + LIST_H - 4 {
                let s = view.start[row] as usize;
                let e = view.end[row] as usize;
                let line = &log.buf[s..e];
                let s2 = line_sev(line);
                let color = match s2 {
                    SEV_ERR => ui::danger(),
                    SEV_WARN => ui::warn(),
                    _ => ui::dim(),
                };
                if row == sel {
                    win.fill(LIST_X + 2, y - 2, LIST_W - 4, LINE_H, ui::row_sel());
                }
                let mut lb = [0u8; 100];
                let shown = sanitize(line, &mut lb);
                win.text(LIST_X + 8, y, if row == sel { ui::text() } else { color },
                         ui::fit(shown, LIST_W - 20));
                y += LINE_H;
                row += 1;
            }

            /* 详情卡。 */
            let dy = LIST_Y + LIST_H + 8;
            ui::card(&mut win, LIST_X, dy, LIST_W, CH - dy - 34);
            if sel < view.n {
                let s = view.start[sel] as usize;
                let e = view.end[sel] as usize;
                let mut db = [0u8; 100];
                let shown = sanitize(&log.buf[s..e], &mut db);
                win.text(LIST_X + 12, dy + 10, ui::text(), shown);
            } else {
                win.text(LIST_X + 12, dy + 10, ui::dim(),
                         ui::l("点选一行查看事件", "Select an event"));
            }
            win.invalidate();
        }
        sys::sleep_ticks(1);
    }
}

fn sanitize<'a>(line: &[u8], out: &'a mut [u8]) -> &'a str {
    let mut n = 0;
    for &c in line {
        if n + 1 >= out.len() {
            break;
        }
        out[n] = if c >= 0x20 && c < 0x7F || c >= 0x80 { c } else { b'.' };
        n += 1;
    }
    core::str::from_utf8(&out[..n]).unwrap_or("")
}
