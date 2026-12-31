//! Novus OS - 服务管理器。
//!
//! 两段数据：内核组件注册表（sinfo::component，含启用状态与版本）
//! 和著名 IPC 端口的存活探测（wm / sysinfo / novusd / nsh）。每 2s
//! 刷新一次。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 600;
const CH: i16 = 430;

const COMPS_MAX: usize = 32;
const ROW_H: i16 = 20;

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
    }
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
                    /* 组件列表点选（LIST 区内）。 */
                    let y0 = 118;
                    if my >= y0 && my < y0 + ((st.n.max(1) as i16) * ROW_H) as i32 {
                        let row = (((my - y0) / ROW_H as i32).max(0)) as usize;
                        if row < st.n {
                            st.sel = row;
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

fn draw(win: &mut wm::Win, st: &State, ports_alive: &[bool; PORTS.len()],
        ports_handle: &[u64; PORTS.len()], accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("服务管理器", "Services"),
             ui::l("内核组件与 IPC 端口", "Kernel components and IPC ports"));

    /* 组件表头。 */
    let cx = ui::content_x();
    win.text(cx + 8, 98, ui::dim(), ui::l("组件", "Component"));
    win.text(cx + 180, 98, ui::dim(), ui::l("类型", "Kind"));
    win.text(cx + 250, 98, ui::dim(), ui::l("版本", "Version"));
    win.text(cx + 330, 98, ui::dim(), ui::l("状态", "State"));
    win.shape(wm::OP_HLINE, cx, 112, ui::content_w(), 1, ui::line());

    let mut y = 118;
    for i in 0..st.n {
        let c = &st.comps[i];
        let sel = st.sel == i;
        if sel {
            win.fill(cx + 2, y - 3, ui::content_w() - 4, ROW_H - 2, ui::row_sel());
        }
        win.text(cx + 8, y, if sel { ui::text() } else { ui::text() },
                 ui::fit(c.id_str(), 160));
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
    }

    /* IPC 端口段。 */
    let py = y + 12;
    ui::section(win, cx, py, ui::l("IPC 端口", "IPC ports"));
    let mut yy = py + 22;
    for (i, (name, desc)) in PORTS.iter().enumerate() {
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
    let _ = accent;
    win.invalidate();
}
