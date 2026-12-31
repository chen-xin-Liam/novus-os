//! Novus OS - 磁盘清理。
//!
//! 扫描清理目标（/tmp 与 /Users/alice/.cache 下的文件），列出大小，
//! 勾选后删除（fs::unlink）。目标目录不存在就跳过；目录本身不动，
//! 只清理里面的普通文件。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 560;
const CH: i16 = 430;

const FILES_MAX: usize = 24;
const NAME_MAX: usize = 40;

const TARGETS: [&str; 2] = ["/tmp", "/Users/alice/.cache"];

#[derive(Clone, Copy)]
struct Item {
    dir: usize,      /* TARGETS 下标 */
    name: [u8; NAME_MAX],
    name_n: usize,
    size: u32,
    selected: bool,
}

struct State {
    items: [Item; FILES_MAX],
    n: usize,
    scanned_total: u32,
    freed: u32,
    status: &'static str,
}

impl State {
    fn new() -> State {
        State {
            items: core::array::from_fn(|_| Item {
                dir: 0, name: [0; NAME_MAX], name_n: 0, size: 0, selected: false,
            }),
            n: 0,
            scanned_total: 0,
            freed: 0,
            status: "",
        }
    }

    fn scan(&mut self) {
        self.n = 0;
        self.scanned_total = 0;
        for (ti, dir) in TARGETS.iter().enumerate() {
            let Some(dfd) = fs::opendir(dir) else { continue };
            loop {
                match fs::readdir(dfd) {
                    Some(Some(entry)) => {
                        if entry.mode != fs::MODE_FILE || self.n >= FILES_MAX {
                            continue;
                        }
                        /* 目录项名拼进固定路径缓冲 stat 大小。 */
                        let mut pbuf = [0u8; 64];
                        let dn = dir.as_bytes();
                        if dn.len() + 1 + entry.name.len() >= pbuf.len() {
                            continue;
                        }
                        let mut pn = 0;
                        for &c in dn { pbuf[pn] = c; pn += 1; }
                        pbuf[pn] = b'/'; pn += 1;
                        for &c in &entry.name[..entry.name_len] { pbuf[pn] = c; pn += 1; }
                        let path = core::str::from_utf8(&pbuf[..pn]).unwrap_or("");
                        let size = fs::stat(path).map(|s| s.size as u32).unwrap_or(0);
                        let it = &mut self.items[self.n];
                        it.dir = ti;
                        let nl = entry.name.len().min(NAME_MAX);
                        it.name[..nl].copy_from_slice(&entry.name[..nl]);
                        it.name_n = nl;
                        it.size = size;
                        it.selected = true;
                        self.n += 1;
                        self.scanned_total = self.scanned_total.saturating_add(size);
                    }
                    Some(None) => break,
                    None => break,
                }
            }
            fs::close(dfd);
        }
    }

    fn clean(&mut self) -> u32 {
        let mut freed = 0u32;
        let mut i = 0;
        while i < self.n {
            if !self.items[i].selected {
                i += 1;
                continue;
            }
            let dir = TARGETS[self.items[i].dir];
            let mut pbuf = [0u8; 64];
            let mut pn = 0;
            for &c in dir.as_bytes() { pbuf[pn] = c; pn += 1; }
            pbuf[pn] = b'/'; pn += 1;
            let nl = self.items[i].name_n;
            for c in self.items[i].name[..nl].iter() { pbuf[pn] = *c; pn += 1; }
            let path = core::str::from_utf8(&pbuf[..pn]).unwrap_or("");
            if fs::unlink(path) {
                freed = freed.saturating_add(self.items[i].size);
                /* 移除该项：后面整体前移，i 不动（新项落进同一格）。 */
                for k in i..self.n.saturating_sub(1) {
                    self.items[k] = self.items[k + 1];
                }
                self.n -= 1;
            } else {
                /* 删不掉：取消勾选，下一轮不再尝试。 */
                self.items[i].selected = false;
                i += 1;
            }
        }
        freed
    }
}

fn list_rect() -> (i16, i16, i16, i16) { (10, 90, CW - 20, 250) }

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("磁盘清理", "Disk Cleanup"),
             ui::l("/tmp 与 /Users/alice/.cache", "/tmp and /Users/alice/.cache"));

    /* 汇总行。 */
    let mut tb = [0u8; 12];
    let ts = ui::fmt_u32(st.scanned_total, &mut tb);
    let mut fb = [0u8; 12];
    let fsz = ui::fmt_u32(st.freed, &mut fb);
    win.text(10, 62, ui::dim(), ui::l("可清理", "Cleanable"));
    win.text(80, 62, ui::text(), ts);
    win.text(130, 62, ui::dim(), "B");
    win.text(180, 62, ui::dim(), ui::l("本次已清理", "Freed"));
    win.text(280, 62, ui::text(), fsz);
    win.text(330, 62, ui::dim(), "B");

    /* 列表。 */
    let (lx, ly, lw, lh) = list_rect();
    win.fill(lx, ly, lw, lh, ui::canvas());
    win.frame(lx, ly, lw, lh, ui::line());
    let mut y = ly + 6;
    for i in 0..st.n {
        let it = &st.items[i];
        /* 勾选框。 */
        if it.selected {
            win.fill(lx + 8, y + 1, 10, 10, accent);
        }
        win.frame(lx + 8, y + 1, 10, 10, ui::line());
        let dir_label = TARGETS[it.dir];
        win.text(lx + 28, y + 2, ui::dim(), dir_label);
        let nm = core::str::from_utf8(&it.name[..it.name_n]).unwrap_or("");
        win.text(lx + 190, y + 2, ui::text(), ui::fit(nm, 180));
        let mut sb = [0u8; 12];
        let ss = ui::fmt_u32(it.size, &mut sb);
        win.text(lx + lw - 80, y + 2, ui::dim(), ss);
        y += 20;
        if y > ly + lh - 20 {
            break;
        }
    }
    if st.n == 0 {
        win.text(lx + 12, ly + 8, ui::dim(),
                 ui::l("没有可清理的文件", "Nothing to clean"));
    }

    /* 按钮。 */
    ui::button(win, 10, CH - 30, 96, 26, ui::l("扫描", "Scan"), accent);
    ui::ghost(win, 114, CH - 30, 96, 26, ui::l("全选", "Select all"));
    ui::button(win, 218, CH - 30, 96, 26, ui::l("删除选中", "Delete"), ui::danger());
    win.text(CW - 10 - ui::width(ui::fit(st.status, 180)), CH - 24, ui::dim(),
             ui::fit(st.status, 180));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] cleandisk up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("磁盘清理", "Disk Cleanup"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new();
    st.scan();
    draw(&mut win, &st, accent);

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
                    if ui::inside((10, CH - 30, 96, 26), mx, my) {
                        st.scan();
                        redraw = true;
                    } else if ui::inside((114, CH - 30, 96, 26), mx, my) {
                        let all = {
                            let mut any_unsel = false;
                            for i in 0..st.n {
                                if !st.items[i].selected { any_unsel = true; }
                            }
                            any_unsel
                        };
                        for i in 0..st.n {
                            st.items[i].selected = all;
                        }
                        redraw = true;
                    } else if ui::inside((218, CH - 30, 96, 26), mx, my) {
                        let freed = st.clean();
                        st.freed = st.freed.saturating_add(freed);
                        st.status = if freed > 0 { ui::l("已删除", "Deleted") }
                                    else { ui::l("没有选中项", "Nothing selected") };
                        redraw = true;
                    } else if ui::inside(list_rect(), mx, my) {
                        let row = (((my as i16 - list_rect().1) / 20).max(0)) as usize;
                        if row < st.n {
                            st.items[row].selected = !st.items[row].selected;
                            redraw = true;
                        }
                    }
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => quit = true,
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
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
