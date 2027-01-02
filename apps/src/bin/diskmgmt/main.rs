//! Novus OS - 磁盘管理 / SMART 健康监控。
//!
//! 只读总览：上半是已挂载卷（fs::space 的总量/剩余，带占用条），
//! 中间是设备表里块设备一类的枚举（sinfo::devices），下方是每块
//! 真实磁盘的 SMART 快照（sinfo::disk_smart，每 10 秒刷新）：健康状态、
//! 温度、通电时间、寿命与坏扇区预警。数据全部来自内核真实状态；没有
//! 格式化/分区写操作——那类操作属于安装器与内核磁盘子系统，本应用
//! 不越过这层。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 600;
const CH: i16 = 640;

const DEVS_MAX: usize = 24;
const SMART_MAX: usize = 4;
const SMART_REFRESH_TICKS: u32 = 1000; /* 10s at 10 ms ticks */

const VOLS: [&str; 4] = ["/", "/Users/alice", "/media", "/tmp"];

struct State {
    dev_names: [[u8; 16]; DEVS_MAX],
    dev_kind: [u8; DEVS_MAX],
    dev_status: [u8; DEVS_MAX],
    dev_n: usize,
    smart: [Option<sinfo::DiskSmart>; SMART_MAX],
    smart_total: u32,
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

fn smart_health_name(h: u32) -> &'static str {
    match h {
        sinfo::SMART_HEALTH_GOOD => ui::l("良好", "Good"),
        sinfo::SMART_HEALTH_WARNING => ui::l("警告", "Warning"),
        sinfo::SMART_HEALTH_FAILING => ui::l("故障", "Failing"),
        _ => ui::l("未知", "Unknown"),
    }
}

fn smart_health_color(h: u32) -> u32 {
    match h {
        sinfo::SMART_HEALTH_GOOD => ui::good(),
        sinfo::SMART_HEALTH_WARNING => ui::warn(),
        sinfo::SMART_HEALTH_FAILING => ui::danger(),
        _ => ui::dim(),
    }
}

impl State {
    fn new() -> State {
        State {
            dev_names: [[0; 16]; DEVS_MAX],
            dev_kind: [0; DEVS_MAX],
            dev_status: [0; DEVS_MAX],
            dev_n: 0,
            smart: [None; SMART_MAX],
            smart_total: 0,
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

    fn reload_smart(&mut self, port: u64) {
        self.smart = [None; SMART_MAX];
        self.smart_total = 0;
        let mut index = 0u32;
        let mut stored = 0usize;
        while index < 32 {
            let Some(s) = sinfo::disk_smart(port, index) else { break };
            self.smart_total = s.total;
            if s.status == sinfo::SMART_STATUS_INVALID {
                break;
            }
            /* 跳过纯内存/虚拟设备（kind=UNKNOWN 且不支持）；真实磁盘
             * 即使驱动报告 SMART 不可用也保留在列表里显式提示。 */
            let is_disk = s.status == sinfo::SMART_STATUS_OK
                || s.status == sinfo::SMART_STATUS_ERROR
                || s.kind == sinfo::SMART_KIND_ATA
                || s.kind == sinfo::SMART_KIND_NVME;
            if is_disk && stored < SMART_MAX {
                self.smart[stored] = Some(s);
                stored += 1;
            }
            index += 1;
            if s.total == 0 || index >= s.total {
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

fn draw_smart_row(win: &mut wm::Win, s: &sinfo::DiskSmart, cx: i16, y: i16, w: i16) {
    let name = s.name();
    let model = s.model();
    let label = if name.is_empty() { "disk" } else { name };

    win.text(cx + 12, y, ui::text(), ui::fit(label, 76));
    win.text(cx + 92, y, ui::dim(), ui::fit(model, 250));
    win.text(cx + w - 140, y, smart_health_color(s.health),
             ui::fit(smart_health_name(s.health), 128));

    /* 第二行：温度 / 通电时长 / 寿命 / CRC；数据无效时显示 --。 */
    let mut tb = ui::Buf::new();
    tb.s(ui::l("温度 ", "Temp "));
    if s.temp_valid() {
        let t = s.temperature_c;
        if t < 0 {
            tb.s("-").num((-t) as u32);
        } else {
            tb.num(t as u32);
        }
        tb.s(" C");
    } else {
        tb.s("--");
    }
    let temp_color = if s.temp_valid() && s.temperature_c >= 60 {
        ui::warn()
    } else {
        ui::dim()
    };
    win.text(cx + 12, y + 16, temp_color, tb.str());

    let mut pb = ui::Buf::new();
    pb.s(ui::l("通电 ", "Power "));
    if (s.flags & sinfo::SMART_INFO_POWER_ON_VALID) != 0 {
        pb.num(s.power_on_hours).s("h");
    } else {
        pb.s("--");
    }
    win.text(cx + 140, y + 16, ui::dim(), pb.str());

    let mut wb = ui::Buf::new();
    wb.s(ui::l("寿命 ", "Wear "));
    if (s.flags & sinfo::SMART_INFO_WEAR_VALID) != 0 {
        wb.num(s.wear_percent).s("%");
    } else {
        wb.s("--");
    }
    win.text(cx + 270, y + 16, ui::dim(), wb.str());

    if s.crc_errors > 0 {
        let mut cb = ui::Buf::new();
        cb.s("CRC ").num(s.crc_errors);
        win.text(cx + 380, y + 16, ui::warn(), ui::fit(cb.str(), 196));
    }

    /* 第三行：坏扇区预警。把重映射 / 待定 / 不可修正分开列出，
     * 避免只给一个笼统的“警告”。 */
    if s.status == sinfo::SMART_STATUS_UNSUPPORTED {
        win.text(cx + 12, y + 32, ui::dim(),
                 ui::l("SMART 不可用（设备未启用或不支持）",
                       "SMART unavailable on this device"));
        return;
    }
    if s.status == sinfo::SMART_STATUS_ERROR {
        win.text(cx + 12, y + 32, ui::danger(),
                 ui::l("SMART 读取失败", "SMART read failed"));
        return;
    }
    let bad_mask = sinfo::SMART_WARN_REALLOCATED
        | sinfo::SMART_WARN_PENDING
        | sinfo::SMART_WARN_UNCORRECTABLE
        | sinfo::SMART_WARN_MEDIA;
    if (s.warning_flags & bad_mask) != 0 {
        let mut b = ui::Buf::new();
        b.s(ui::l("坏扇区预警 ", "Bad sectors "));
        b.s(ui::l("重映射 ", "realloc ")).num(s.reallocated_sectors);
        b.s(ui::l(" 待定 ", " pending ")).num(s.pending_sectors);
        b.s(ui::l(" 不可修正 ", " uncorr ")).num(s.uncorrectable_sectors);
        if (s.warning_flags & sinfo::SMART_WARN_MEDIA) != 0
            && s.media_errors != s.uncorrectable_sectors
        {
            b.s(ui::l(" 介质 ", " media ")).num(s.media_errors);
        }
        win.text(cx + 12, y + 32, ui::danger(), ui::fit(b.str(), w - 24));
    } else if (s.warning_flags & sinfo::SMART_WARN_THRESHOLD) != 0 {
        win.text(cx + 12, y + 32, ui::danger(),
                 ui::l("SMART 阈值超限，请尽快备份数据",
                       "SMART threshold exceeded; back up now"));
    } else if (s.warning_flags
        & (sinfo::SMART_WARN_TEMPERATURE | sinfo::SMART_WARN_WEAR | sinfo::SMART_WARN_CRC))
        != 0
    {
        let mut b = ui::Buf::new();
        b.s(ui::l("注意 ", "Note "));
        if (s.warning_flags & sinfo::SMART_WARN_TEMPERATURE) != 0 {
            b.s(ui::l("温度偏高 ", "high temp "));
        }
        if (s.warning_flags & sinfo::SMART_WARN_WEAR) != 0 {
            b.s(ui::l("磨损较高 ", "high wear "));
        }
        if (s.warning_flags & sinfo::SMART_WARN_CRC) != 0 {
            b.s(ui::l("CRC 错误 ", "CRC errors "));
        }
        win.text(cx + 12, y + 32, ui::warn(), ui::fit(b.str(), w - 24));
    } else {
        win.text(cx + 12, y + 32, ui::good(),
                 ui::l("坏扇区：无预警", "Bad sectors: none"));
    }
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("磁盘管理", "Disk Management"),
             ui::l("卷、块设备与 SMART 健康监控",
                   "Volumes, block devices and SMART health"));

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
    ui::card(win, cx, 226, ui::content_w(), 136);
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
        if y2 > 350 {
            break;
        }
    }
    if st.dev_n == 0 {
        win.text(cx + 12, y2, ui::dim(), ui::l("设备表不可用", "Device table unavailable"));
    }

    /* SMART 健康卡片。 */
    let sy = 374;
    let sh = CH - sy - 36;
    ui::card(win, cx, sy, ui::content_w(), sh);
    win.text(cx + 12, sy + 8, ui::accent(),
             ui::l("SMART 健康监控", "SMART health"));
    win.text(cx + ui::content_w() - 160, sy + 8, ui::dim(),
             ui::l("每 10 秒刷新 · F5", "10s refresh · F5"));
    let mut ry = sy + 32;
    let mut any = false;
    for i in 0..SMART_MAX {
        if let Some(s) = st.smart[i] {
            draw_smart_row(win, &s, cx, ry, ui::content_w());
            ry += 50;
            any = true;
        }
    }
    if !any {
        win.text(cx + 12, sy + 36, ui::dim(),
                 if st.smart_total == 0 {
                     ui::l("没有块设备", "No block devices")
                 } else {
                     ui::l("未检测到支持 SMART 的磁盘",
                           "No SMART-capable disks detected")
                 });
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
    st.reload_smart(sys_port);
    draw(&mut win, &st, accent);

    let mut idle = 0u32;
    let mut smart_idle = 0u32;
    loop {
        let mut redraw = false;
        let mut quit = false;
        let mut force = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => quit = true,
                wm::Ev::Key(k, _) if k == wm::KEY_F5 => force = true,
                _ => {}
            }
        }
        if quit {
            win.destroy();
            sys::exit(0);
        }
        if force {
            st.reload(sys_port);
            st.reload_smart(sys_port);
            idle = 0;
            smart_idle = 0;
            redraw = true;
        }
        idle += 1;
        smart_idle += 1;
        if idle >= 200 {
            idle = 0;
            st.reload(sys_port);
            redraw = true;
        }
        if smart_idle >= SMART_REFRESH_TICKS {
            smart_idle = 0;
            st.reload_smart(sys_port);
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
