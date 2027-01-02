//! Novus OS - 服务管理器。
//!
//! 三段数据：自托管后台服务（SYS_SVCMGR，可启停/重启/切换开机自启）、
//! 内核组件注册表（sinfo::component）和著名 IPC 端口的存活探测。每 2s
//! 刷新一次，服务行支持鼠标按钮和键盘操作。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 600;
const CH: i16 = 600;

const COMPS_MAX: usize = 32;
const SVC_MAX: usize = 8;
const ROW_H: i16 = 20;
const SVC_Y: i16 = 116;
const SVC_ROW: i16 = 22;

/* 著名端口名单：名字要和 PORT_NAME 常量一致。 */
const PORTS: [(&str, &str); 4] = [
    ("nwm", "窗口管理"),
    ("sys", "系统信息服务"),
    ("svc", "服务调用"),
    ("dwm", "合成器"),
];

struct State {
    comps: [sinfo::ComponentInfo; COMPS_MAX],
    n: usize,
    sel: usize,
    svcs: [sys::SvcMgrStatus; SVC_MAX],
    sn: usize,
    ssel: usize,
}

impl State {
    fn new() -> State {
        State {
            comps: [sinfo::ComponentInfo {
                count: 0, enabled: 0,
                id: [0; 24], kind: [0; 8], version: [0; 16], custom: [0; 64],
            }; COMPS_MAX],
            n: 0,
            sel: usize::MAX,
            svcs: [sys::SvcMgrStatus::default(); SVC_MAX],
            sn: 0,
            ssel: 0,
        }
    }

    fn reload(&mut self, port: u64) {
        self.n = 0;
        let mut i = 0u32;
        loop {
            let Some(c) = sinfo::component(port, i) else { break };
            if self.n < COMPS_MAX {
                self.comps[self.n] = c;
                self.n += 1;
            }
            if c.id_str().is_empty() || i > 255 {
                break;
            }
            i += 1;
        }
        self.sn = 0;
        let count = sys::svcmgr_count();
        if count > 0 {
            let limit = if count as usize > SVC_MAX { SVC_MAX } else { count as usize };
            for i in 0..limit {
                let mut s = sys::SvcMgrStatus::default();
                if sys::svcmgr_status(i as u32, &mut s) == 0 {
                    self.svcs[self.sn] = s;
                    self.sn += 1;
                }
            }
        }
        if self.sn > 0 && self.ssel >= self.sn {
            self.ssel = self.sn - 1;
        }
    }
}

fn state_label(state: u32) -> (&'static str, u32) {
    if state == sys::SVCMGR_STATE_RUNNING {
        (ui::l("运行中", "Running"), ui::good())
    } else if state == sys::SVCMGR_STATE_FAILED {
        (ui::l("失败", "Failed"), ui::danger())
    } else {
        (ui::l("已停止", "Stopped"), ui::dim())
    }
}

fn svc_action(st: &mut State, sys_port: u64, row: usize, action: u8) {
    if row >= st.sn { return; }
    let s = st.svcs[row];
    let idx = s.index;
    match action {
        0 => {
            if s.state == sys::SVCMGR_STATE_RUNNING {
                let _ = sys::svcmgr_stop(idx);
            } else {
                let _ = sys::svcmgr_start(idx, 0);
            }
        }
        1 => {
            let _ = sys::svcmgr_set_autostart(idx, s.autostart == 0);
        }
        _ => {
            let _ = sys::svcmgr_restart(idx, 0);
        }
    }
    st.reload(sys_port);
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] services up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("服务管理器", "Services"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new();
    st.reload(sys_port);
    let mut ports_alive = [false; PORTS.len()];
    let mut ports_handle = [0u64; PORTS.len()];
    for (i, (name, _)) in PORTS.iter().enumerate() {
        if let Some(h) = ipc::lookup(name.as_bytes()) {
            ports_alive[i] = true;
            ports_handle[i] = h;
        }
    }
    draw(&mut win, &st, &ports_alive, &ports_handle, accent);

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
                    let cx = ui::content_x() as i32;
                    let sy0 = SVC_Y as i32;
                    let sy1 = sy0 + (st.sn as i32) * (SVC_ROW as i32);
                    if my >= sy0 && my < sy1 && st.sn > 0 {
                        let row = ((my - sy0) / (SVC_ROW as i32)) as usize;
                        if row < st.sn {
                            st.ssel = row;
                            let relx = mx - cx;
                            if relx >= 330 && relx < 395 {
                                svc_action(&mut st, sys_port, row, 0);
                            } else if relx >= 400 && relx < 475 {
                                svc_action(&mut st, sys_port, row, 1);
                            } else if relx >= 480 && relx < 545 {
                                svc_action(&mut st, sys_port, row, 2);
                            }
                            redraw = true;
                        }
                        continue;
                    }
                    /* 组件列表点选。 */
                    let cy0 = comp_rows_y(&st) as i32;
                    if my >= cy0 && my < cy0 + ((st.n.max(1) as i32) * ROW_H as i32) {
                        let row = (((my - cy0) / ROW_H as i32).max(0)) as usize;
                        if row < st.n {
                            st.sel = row;
                            redraw = true;
                        }
                    }
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => quit = true,
                wm::Ev::Key(k, _) if st.sn > 0 && k == wm::KEY_UP => {
                    if st.ssel > 0 { st.ssel -= 1; }
                    redraw = true;
                }
                wm::Ev::Key(k, _) if st.sn > 0 && k == wm::KEY_DOWN => {
                    if st.ssel + 1 < st.sn { st.ssel += 1; }
                    redraw = true;
                }
                wm::Ev::Key(k, _) if st.sn > 0 &&
                    (k == wm::KEY_ENTER || k == b' ' as u32) => {
                    let row = st.ssel;
                    svc_action(&mut st, sys_port, row, 0);
                    redraw = true;
                }
                wm::Ev::Key(k, _) if st.sn > 0 &&
                    (k == b'a' as u32 || k == b'A' as u32) => {
                    let row = st.ssel;
                    svc_action(&mut st, sys_port, row, 1);
                    redraw = true;
                }
                wm::Ev::Key(k, _) if st.sn > 0 &&
                    (k == b'r' as u32 || k == b'R' as u32) => {
                    let row = st.ssel;
                    svc_action(&mut st, sys_port, row, 2);
                    redraw = true;
                }
                _ => {}
            }
        }
        if quit {
            win.destroy();
            sys::exit(0);
        }
        idle += 1;
        if idle >= 200 {
            idle = 0;
            st.reload(sys_port);
            for (i, (name, _)) in PORTS.iter().enumerate() {
                ports_alive[i] = ipc::lookup(name.as_bytes()).is_some();
            }
            redraw = true;
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, &ports_alive, &ports_handle, accent);
        }
        sys::sleep_ticks(1);
    }
}

fn svc_rows_end_y(st: &State) -> i16 {
    SVC_Y + (st.sn.max(1) as i16) * SVC_ROW
}

fn comp_section_y(st: &State) -> i16 {
    svc_rows_end_y(st) + 20
}

fn comp_rows_y(st: &State) -> i16 {
    comp_section_y(st) + 36
}

fn draw(win: &mut wm::Win, st: &State, ports_alive: &[bool; PORTS.len()],
        ports_handle: &[u64; PORTS.len()], accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("服务管理器", "Services"),
             ui::l("自托管服务与内核组件", "Managed services and kernel components"));

    let cx = ui::content_x();

    /* 自托管服务段。 */
    ui::section(win, cx, 84, ui::l("托管服务", "Managed services"));
    win.text(cx + 8, 104, ui::dim(), ui::l("服务", "Service"));
    win.text(cx + 95, 104, ui::dim(), ui::l("状态", "State"));
    win.text(cx + 180, 104, ui::dim(), ui::l("开机自启", "Autostart"));
    win.text(cx + 255, 104, ui::dim(), ui::l("端口", "Port"));
    win.text(cx + 300, 104, ui::dim(), ui::l("PID", "PID"));
    win.text(cx + 338, 104, ui::dim(), ui::l("操作", "Actions"));
    win.shape(wm::OP_HLINE, cx, 114, ui::content_w(), 1, ui::line());

    let mut sy = SVC_Y;
    for i in 0..st.sn {
        let s = &st.svcs[i];
        let sel = st.ssel == i;
        if sel {
            win.fill(cx + 2, sy - 3, ui::content_w() - 4, SVC_ROW - 2, ui::row_sel());
        }
        win.text(cx + 8, sy, ui::text(),
                 core::str::from_utf8(s.name_bytes()).unwrap_or(""));
        let (label, col) = state_label(s.state);
        win.text(cx + 95, sy, col, label);
        win.text(cx + 180, sy, if s.autostart != 0 { ui::good() } else { ui::dim() },
                 if s.autostart != 0 { ui::l("开", "on") } else { ui::l("关", "off") });
        let mut pb = [0u8; 12];
        let ptxt = if s.port != 0 { ui::fmt_u32(s.port, &mut pb) } else { "-" };
        win.text(cx + 255, sy, ui::text(), ptxt);
        let mut ib = [0u8; 12];
        let itxt = if s.pid != 0 { ui::fmt_u32(s.pid, &mut ib) } else { "-" };
        win.text(cx + 300, sy, ui::dim(), itxt);
        if s.state == sys::SVCMGR_STATE_RUNNING {
            win.text(cx + 338, sy, ui::danger(), ui::l("[停止]", "[Stop]"));
        } else {
            win.text(cx + 338, sy, ui::good(), ui::l("[启动]", "[Start]"));
        }
        win.text(cx + 404, sy, accent,
                 if s.autostart != 0 { ui::l("[自启关]", "[Auto off]") }
                 else { ui::l("[自启开]", "[Auto on]") });
        win.text(cx + 484, sy, accent, ui::l("[重启]", "[Restart]"));
        sy += SVC_ROW;
    }
    if st.sn == 0 {
        win.text(cx + 8, sy, ui::dim(), ui::l("服务管理器不可用", "Service manager unavailable"));
        sy += SVC_ROW;
    }
    win.text(cx + 8, sy + 2, ui::dim(),
             ui::l("↑/↓ 选择 · Enter 启停 · A 自启 · R 重启",
                   "Up/Down select - Enter start/stop - A autostart - R restart"));

    /* 组件表。 */
    let cs = comp_section_y(st);
    ui::section(win, cx, cs, ui::l("内核组件", "Kernel components"));
    let hy = cs + 18;
    win.text(cx + 8, hy, ui::dim(), ui::l("组件", "Component"));
    win.text(cx + 180, hy, ui::dim(), ui::l("类型", "Kind"));
    win.text(cx + 250, hy, ui::dim(), ui::l("版本", "Version"));
    win.text(cx + 330, hy, ui::dim(), ui::l("状态", "State"));
    win.shape(wm::OP_HLINE, cx, hy + 14, ui::content_w(), 1, ui::line());

    let mut y = comp_rows_y(st);
    for i in 0..st.n {
        let c = &st.comps[i];
        let sel = st.sel == i;
        if sel {
            win.fill(cx + 2, y - 3, ui::content_w() - 4, ROW_H - 2, ui::row_sel());
        }
        win.text(cx + 8, y, ui::text(), ui::fit(c.id_str(), 160));
        win.text(cx + 180, y, ui::dim(), c.kind_str());
        win.text(cx + 250, y, ui::dim(), c.version_str());
        if c.enabled != 0 {
            win.text(cx + 330, y, ui::good(), ui::l("运行中", "Running"));
        } else {
            win.text(cx + 330, y, ui::danger(), ui::l("已停用", "Disabled"));
        }
        y += ROW_H;
    }
    if st.n == 0 {
        win.text(cx + 8, y, ui::dim(), ui::l("组件注册表不可用", "Component registry unavailable"));
        y += ROW_H;
    }

    /* IPC 端口段。 */
    let py = y + 10;
    if py + 26 < ui::ch() {
        ui::section(win, cx, py, ui::l("IPC 端口", "IPC ports"));
        let mut yy = py + 22;
        for (i, (name, desc)) in PORTS.iter().enumerate() {
            if yy + 14 > ui::ch() { break; }
            win.text(cx + 8, yy, ui::text(), *name);
            win.text(cx + 140, yy, ui::dim(), *desc);
            if ports_alive[i] {
                win.text(cx + 300, yy, ui::good(), ui::l("监听中", "Listening"));
                let mut hb = [0u8; 12];
                let hs = ui::fmt_u32(ports_handle[i] as u32, &mut hb);
                win.text(cx + 400, yy, ui::dim(), hs);
            } else {
                win.text(cx + 300, yy, ui::danger(), ui::l("未注册", "Not registered"));
            }
            yy += ROW_H;
        }
    }
    let _ = accent;
    win.invalidate();
}
