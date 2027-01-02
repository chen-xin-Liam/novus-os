//! Novus OS - 控制面板。
//!
//! 应用启动网格：点击单元即用 sysinfo 的 spawn_name 拉起对应内建
//! 应用，状态行回报启动结果。列表与 kernel/apps.c 的 g_apps 表保持
//! 一致（缺编译的项 spawn_name 会返回 None，如实提示）。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 640;
const CH: i16 = 560;

const COLS: usize = 4;
const CELL_W: i16 = 150;
const CELL_H: i16 = 56;
const GRID_X: i16 = 14;
const GRID_Y: i16 = 64;

/* (显示名, spawn 名)。 */
const APPS: [(&str, &str); 25] = [
    ("文件资源管理器", "fileman"),
    ("任务管理器", "taskman"),
    ("设置", "settings"),
    ("网络管理", "netman"),
    ("防火墙", "firewall"),
    ("设备管理器", "devmgmt"),
    ("媒体播放器", "imgview"),
    ("PDF 查看器", "pdfview"),
    ("Python 解释器", "nuspython"),
    ("浏览器", "browser"),
    ("计算器", "calc"),
    ("记事本", "notepad"),
    ("画图", "paint"),
    ("字符映射表", "charmap"),
    ("字体查看器", "fontview"),
    ("时钟", "clock"),
    ("性能监视器", "perfmon"),
    ("事件查看器", "eventvwr"),
    ("资源监视器", "resmon"),
    ("服务管理器", "services"),
    ("注册表编辑器", "regedit"),
    ("磁盘管理", "diskmgmt"),
    ("磁盘清理", "cleandisk"),
    ("命令行终端", "cmd"),
    ("示例应用", "hello"),
];

const ROWS: usize = (APPS.len() + COLS - 1) / COLS;

fn cell_rect(i: usize) -> (i16, i16, i16, i16) {
    let col = i % COLS;
    let row = i / COLS;
    (GRID_X + (col as i16) * (CELL_W + 10), GRID_Y + (row as i16) * (CELL_H + 10),
     CELL_W, CELL_H)
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] control up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("控制面板", "Control Panel"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut status = "";

    draw(&mut win, status, accent);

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
                    let mut hit = usize::MAX;
                    for (i, _) in APPS.iter().enumerate() {
                        if ui::inside(cell_rect(i), mx, my) {
                            hit = i;
                            break;
                        }
                    }
                    if hit != usize::MAX {
                        let (_, name) = APPS[hit];
                        match sinfo::spawn_name(sys_port, name) {
                            Some(0) => status = "",
                            Some(rc) => {
                                /* 拉起被拒（未编译/无会话）：如实回报。 */
                                status = ui::l("启动失败", "Launch failed");
                                let _ = rc;
                            }
                            None => {
                                status = ui::l("该应用未安装", "Not installed");
                            }
                        }
                        redraw = true;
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
            draw(&mut win, status, accent);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, status: &str, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("控制面板", "Control Panel"),
             ui::l("点击图标启动应用", "Click a tile to launch"));
    for (i, (label, _)) in APPS.iter().enumerate() {
        let (x, y, w, h) = cell_rect(i);
        win.fill(x, y, w, h, ui::card_bg());
        win.frame(x, y, w, h, ui::line());
        /* 文字图标块。 */
        let mut glyph = [0u8; 2];
        glyph[0] = label.as_bytes()[0];
        let g = core::str::from_utf8(&glyph).unwrap_or("·");
        win.fill(x + 10, y + 10, 36, 36, accent);
        win.text_big(x + 18, y + 14, ui::on_color(accent), g);
        win.text(x + 56, y + 20, ui::text(), ui::fit(label, w - 66));
    }
    if !status.is_empty() {
        let y = GRID_Y + (ROWS as i16) * (CELL_H + 10);
        win.text(GRID_X, y, ui::warn(), status);
    }
    win.invalidate();
}
