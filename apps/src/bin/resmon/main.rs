//! Novus OS - 资源监视器。
//!
//! 与任务管理器同一数据源（sinfo::tasks2 分页），四个维度各自排序：
//! CPU tick、内存页、磁盘 KiB、网络收发 KiB。每维一张汇总 + Top 行
//! 列表（带横向占比条）。行渲染总数受 MAX_TEXTS 约束，Top 12 行。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 600;
const CH: i16 = 430;

const MAX_ROWS: usize = 64;
const TOP_N: usize = 12;
const NAME_MAX: usize = 10;

const TAB_CPU: u8 = 0;
const TAB_MEM: u8 = 1;
const TAB_DISK: u8 = 2;
const TAB_NET: u8 = 3;

const TABS: [(&str, u8); 4] = [
    ("CPU", TAB_CPU), ("内存", TAB_MEM), ("磁盘", TAB_DISK), ("网络", TAB_NET),
];

const LIST_X: i16 = 10;
const LIST_Y: i16 = 140;
const LIST_W: i16 = CW - 20;

const ROW_H: i16 = 22;

#[derive(Clone, Copy)]
struct Row {
    pid: u32,
    ticks: u32,
    pages: u32,
    disk_kb: u32,
    net_kb: u32,
    name: [u8; NAME_MAX],
}

impl Row {
    fn name(&self) -> &str {
        let mut n = 0;
        while n < self.name.len() && self.name[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.name[..n]).unwrap_or("")
    }
}

struct State {
    rows: [Row; MAX_ROWS],
    n: usize,
    tab: u8,
    sel: usize,
}

impl State {
    fn metric(&self, r: &Row) -> u32 {
        match self.tab {
            TAB_CPU => r.ticks,
            TAB_MEM => r.pages,
            TAB_DISK => r.disk_kb,
            _ => r.net_kb,
        }
    }

    /* 按 metric 降序把前 TOP_N 收进 out（选择式，无 alloc）。 */
    fn top(&self, out: &mut [usize; TOP_N]) -> usize {
        let mut got = 0usize;
        let mut used_min = u32::MAX;
        for i in 0..self.n {
            let v = self.metric(&self.rows[i]);
            if got < TOP_N {
                out[got] = i;
                got += 1;
                if got == TOP_N {
                    /* 找出当前集合里最小的，作为淘汰线。 */
                    let mut mi = 0;
                    for k in 1..TOP_N {
                        if self.metric(&self.rows[out[k]]) < self.metric(&self.rows[out[mi]]) {
                            mi = k;
                        }
                    }
                    used_min = self.metric(&self.rows[out[mi]]);
                }
            } else if v > used_min {
                /* 替换最小的那个。 */
                let mut mi = 0;
                for k in 1..TOP_N {
                    if self.metric(&self.rows[out[k]]) < self.metric(&self.rows[out[mi]]) {
                        mi = k;
                    }
                }
                out[mi] = i;
                used_min = self.metric(&self.rows[out[mi]]);
            }
        }
        /* 排序：简单选择排序。 */
        for a in 0..got {
            let mut best = a;
            for b in (a + 1)..got {
                if self.metric(&self.rows[out[b]]) > self.metric(&self.rows[out[best]]) {
                    best = b;
                }
            }
            out.swap(a, best);
        }
        got
    }
}

fn load_rows(port: u64, st: &mut State) {
    st.n = 0;
    let mut index = 0u16;
    loop {
        let Some(page) = sinfo::tasks2(port, index) else { break };
        if page.n == 0 {
            break;
        }
        for i in 0..page.n as usize {
            if st.n >= MAX_ROWS {
                break;
            }
            let r = &page.rec[i];
            let src = r.name();
            let nl = src.len().min(NAME_MAX);
            let mut nm = [0u8; NAME_MAX];
            nm[..nl].copy_from_slice(&src.as_bytes()[..nl]);
            st.rows[st.n] = Row {
                pid: r.pid, ticks: r.cpu_ticks, pages: r.mem_pages,
                disk_kb: r.disk_kb, net_kb: r.net_rx_kb.saturating_add(r.net_tx_kb),
                name: nm,
            };
            st.n += 1;
        }
        index += page.n as u16;
        if st.n >= MAX_ROWS {
            break;
        }
    }
}

fn tab_rect(i: usize) -> (i16, i16, i16, i16) {
    (LIST_X + (i as i16) * 110, 56, 104, 26)
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("资源监视器", "Resource Monitor"),
             ui::l("按维度排序的进程资源", "Processes by resource"));
    for (i, (name, kind)) in TABS.iter().enumerate() {
        let (x, y, w, h) = tab_rect(i);
        if st.tab == *kind {
            ui::button(win, x, y, w, h, name, accent);
        } else {
            ui::ghost(win, x, y, w, h, name);
        }
    }

    /* 汇总。 */
    let mut total = 0u64;
    for i in 0..st.n {
        total += st.metric(&st.rows[i]) as u64;
    }
    let mut tb = [0u8; 16];
    let ts = ui::fmt_u32(total.min(u32::MAX as u64) as u32, &mut tb);
    let label = match st.tab {
        TAB_CPU => ui::l("总 CPU tick", "Total CPU ticks"),
        TAB_MEM => ui::l("总内存页", "Total pages"),
        TAB_DISK => ui::l("总磁盘 KiB", "Total disk KiB"),
        _ => ui::l("总网络 KiB", "Total net KiB"),
    };
    win.text(LIST_X, 96, ui::dim(), label);
    win.text(LIST_X + 140, 96, ui::text(), ts);

    /* 表头。 */
    win.text(LIST_X + 8, LIST_Y - 18, ui::dim(), ui::l("进程", "Process"));
    win.text(LIST_X + 130, LIST_Y - 18, ui::dim(), "PID");
    let unit = match st.tab {
        TAB_CPU => "tick",
        TAB_MEM => ui::l("页", "pages"),
        TAB_DISK => "KiB",
        _ => "KiB",
    };
    win.text(LIST_X + 190, LIST_Y - 18, ui::dim(), unit);

    let mut top = [0usize; TOP_N];
    let got = st.top(&mut top);
    let max_v = if got > 0 { st.metric(&st.rows[top[0]]) } else { 0 }.max(1);
    let mut y = LIST_Y;
    for k in 0..got {
        let r = &st.rows[top[k]];
        let v = st.metric(r);
        let sel = st.sel == top[k];
        if sel {
            win.fill(LIST_X + 2, y - 2, LIST_W - 4, ROW_H - 2, ui::row_sel());
        }
        let nm = ui::fit(r.name(), 110);
        win.text(LIST_X + 8, y + 4, if sel { ui::text() } else { ui::text() }, nm);
        let mut pb = [0u8; 12];
        let ps = ui::fmt_u32(r.pid, &mut pb);
        win.text(LIST_X + 130, y + 4, ui::dim(), ps);
        let mut vb = [0u8; 12];
        let vs = ui::fmt_u32(v, &mut vb);
        win.text(LIST_X + 190, y + 4, ui::dim(), vs);
        /* 占比条。 */
        let bw = ((v as i64 * 200) / (max_v as i64)) as i16;
        win.fill(LIST_X + 250, y + 6, bw.max(1), ROW_H - 10,
                 if sel { accent } else { ui::subtle() });
        y += ROW_H;
    }
    if got == 0 {
        win.text(LIST_X + 8, y + 4, ui::dim(), ui::l("没有进程", "No processes"));
    }
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] resmon up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("资源监视器", "Resource Monitor"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State { rows: [Row { pid: 0, ticks: 0, pages: 0, disk_kb: 0, net_kb: 0, name: [0; NAME_MAX] }; MAX_ROWS], n: 0, tab: TAB_CPU, sel: usize::MAX };
    load_rows(sys_port, &mut st);
    draw(&mut win, &st, accent);

    let mut idle = 0u32;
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
                        if ui::inside(tab_rect(i), mx, my) {
                            st.tab = *kind;
                            st.sel = usize::MAX;
                            redraw = true;
                        }
                    }
                    if ui::inside((LIST_X, LIST_Y, LIST_W, ROW_H * TOP_N as i16), mx, my) {
                        let row = (((my as i16 - LIST_Y) / ROW_H).max(0)) as usize;
                        let mut top = [0usize; TOP_N];
                        let got = st.top(&mut top);
                        if row < got {
                            st.sel = top[row];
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
        idle += 1;
        if idle >= 40 {
            idle = 0;
            load_rows(sys_port, &mut st);
            redraw = true;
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
