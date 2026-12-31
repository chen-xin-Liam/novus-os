//! Novus OS - 磁盘管理。
//!
//! 只读总览：上半是已挂载卷（fs::space 的总量/剩余，带占用条），
//! 下半是设备表里块设备一类的枚举（sinfo::devices）。数据全部来自
//! 内核真实状态；没有格式化/分区写操作——那类操作属于安装器与
//! 内核磁盘子系统，本应用不越过这层。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 600;
const CH: i16 = 430;

const DEVS_MAX: usize = 24;

const VOLS: [&str; 4] = ["/", "/Users/alice", "/media", "/tmp"];

struct State {
    dev_names: [[u8; 16]; DEVS_MAX],
    dev_kind: [u8; DEVS_MAX],
    dev_status: [u8; DEVS_MAX],
    dev_n: usize,
}

fn kind_name(k: u8) -> &'static str {
    /* 与 devmgr 库一致的类别命名。 */
    match k {
        1 => "block",
        2 => "net",
        3 => "input",
        4 => "audio",
        5 => "display",
        6 => "usb",
        _ => "other",
    }
}

fn status_name(s: u8) -> &'static str {
    match s {
        1 => ui::l("在线", "online"),
        2 => ui::l("故障", "error"),
        _ => ui::l("离线", "offline"),
    }
}

impl State {
    fn new() -> State {
        State {
            dev_names: [[0; 16]; DEVS_MAX],
            dev_kind: [0; DEVS_MAX],
            dev_status: [0; DEVS_MAX],
            dev_n: 0,
        }
    }

    fn reload(&mut self, port: u64) {
        self.dev_n = 0;
        let mut index = 0u16;
        loop {
            let Some(page) = sinfo::devices(port, index) else { break };
            if page.h.n == 0 {
                break;
            }
            for i in 0..page.h.n as usize {
                if self.dev_n >= DEVS_MAX {
                    return;
                }
                let d = &page.rec[i];
                let src = d.name();
                let nl = src.len().min(16);
                self.dev_names[self.dev_n][..nl].copy_from_slice(&src.as_bytes()[..nl]);
                self.dev_kind[self.dev_n] = d.kind;
                self.dev_status[self.dev_n] = d.status;
                self.dev_n += 1;
            }
            index += page.h.n as u16;
            if index > 200 {
                break;
            }
        }
    }
}

fn bar(win: &mut wm::Win, x: i16, y: i16, w: i16, h: i16, pct: u32, color: u32) {
    win.frame(x, y, w, h, ui::line());
    let inner = ((w as u64 - 2) * pct.min(100) as u64 / 100) as i16;
    if inner > 0 {
        win.fill(x + 1, y + 1, inner, h - 2, color);
    }
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("磁盘管理", "Disk Management"),
             ui::l("卷与块设备总览", "Volumes and block devices"));

    /* 卷卡片。 */
    let cx = ui::content_x();
    ui::card(win, cx, 64, ui::content_w(), 150);
    win.text(cx + 12, 72, ui::accent(), ui::l("卷", "Volumes"));
    let mut y = 96;
    let mut shown = 0;
    for v in VOLS.iter() {
        if let Some(sp) = fs::space(v) {
            let used = sp.total.saturating_sub(sp.free);
            let pct = if sp.total > 0 {
                (used.saturating_mul(100) / sp.total).min(100) as u32
            } else {
                0
            };
            win.text(cx + 12, y, ui::text(), *v);
            let mut tb = [0u8; 12];
            let ts = ui::fmt_u32((sp.total / 1024) as u32, &mut tb);
            let mut fb = [0u8; 12];
            let fs_ = ui::fmt_u32((sp.free / 1024) as u32, &mut fb);
            win.text(cx + 140, y, ui::dim(), ts);
            win.text(cx + 190, y, ui::dim(), "KiB");
            win.text(cx + 220, y, ui::dim(), ui::l("剩余", "free"));
            win.text(cx + 266, y, ui::text(), fs_);
            bar(win, cx + 330, y - 2, 180, 14, pct,
                if pct > 90 { ui::danger() } else { accent });
            let mut pb = [0u8; 6];
            let ps = ui::fmt_u32(pct, &mut pb);
            win.text(cx + 518, y, ui::dim(), ps);
            win.text(cx + 540, y, ui::dim(), "%");
            y += 26;
            shown += 1;
        }
    }
    if shown == 0 {
        win.text(cx + 12, y, ui::dim(), ui::l("没有可枚举的卷", "No volumes"));
    }

    /* 设备卡片。 */
    ui::card(win, cx, 226, ui::content_w(), CH - 226 - 36);
    win.text(cx + 12, 234, ui::accent(), ui::l("设备", "Devices"));
    win.text(cx + 220, 234, ui::dim(), ui::l("类别", "Kind"));
    win.text(cx + 320, 234, ui::dim(), ui::l("状态", "Status"));
    let mut y2 = 258;
    for i in 0..st.dev_n {
        let nm = core::str::from_utf8(
            &st.dev_names[i][..st.dev_names[i].iter().position(|b| *b == 0)
                .unwrap_or(st.dev_names[i].len())],
        ).unwrap_or("");
        let sel = st.dev_kind[i] == 1; /* 块设备高亮 */
        win.text(cx + 12, y2, if sel { ui::text() } else { ui::dim() },
                 ui::fit(nm, 190));
        win.text(cx + 220, y2, ui::dim(), kind_name(st.dev_kind[i]));
        win.text(cx + 320, y2,
                 if st.dev_status[i] == 1 { ui::good() } else { ui::danger() },
                 status_name(st.dev_status[i]));
        y2 += 20;
        if y2 > CH - 60 {
            break;
        }
    }
    if st.dev_n == 0 {
        win.text(cx + 12, y2, ui::dim(), ui::l("设备表不可用", "Device table unavailable"));
    }
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] diskmgmt up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("磁盘管理", "Disk Management"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let accent = ui::accent();

    let mut st = State::new();
    st.reload(sys_port);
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
            redraw = true;
        }
        if ui::poll(sys_port) {
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
