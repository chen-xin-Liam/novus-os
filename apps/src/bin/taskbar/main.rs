//! Novus OS - 开始菜单 / 任务栏。
//!
//! WM 在屏幕底部预留了 NWM_BAR_H 的浮动任务栏带（nwm.c:49），此前
//! 一直空着。这个应用把自己钉在带宽里：左侧「开始」按钮展开/收起
//! 应用磁贴网格（与控制面板同一份清单），点磁贴经 sysinfo 的
//! spawn_name 拉起应用。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

/* 客户区：收起时只有一行按钮条。展开后由 WM 自动加高不现实
 * （尺寸固定），所以直接给足两行磁贴 + 按钮条的高度。 */
const CW: i16 = 720;
const CH: i16 = 130;

const BAR_H: i16 = 30;

const COLS: usize = 6;
const CELL_W: i16 = 112;
const CELL_H: i16 = 30;

/* 与控制面板同一份清单。 */
const APPS: [(&str, &str); 25] = [
    ("文件资源管理器", "fileman"),
    ("任务管理器", "taskman"),
    ("设置", "settings"),
    ("网络管理", "netman"),
    ("设备管理器", "devmgmt"),
    ("媒体播放器", "imgview"),
    ("PDF 查看器", "pdfview"),
    ("录音机", "recorder"),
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
    ("控制面板", "control"),
];

const ROWS: usize = (APPS.len() + COLS - 1) / COLS;

fn start_rect() -> (i16, i16, i16, i16) { (8, 4, 76, BAR_H - 8) }

fn cell_rect(i: usize) -> (i16, i16, i16, i16) {
    let col = (i % COLS) as i16;
    let row = (i / COLS) as i16;
    (94 + col * (CELL_W + 6), BAR_H + 4 + row * (CELL_H + 4), CELL_W, CELL_H)
}

fn draw(win: &mut wm::Win, open: bool, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    /* 按钮条。 */
    win.fill(0, 0, ui::cw(), BAR_H, ui::card_bg());
    ui::button(win, start_rect().0, start_rect().1, start_rect().2, start_rect().3,
               if open { ui::l("收起 ▲", "Close ▲") } else { ui::l("开始 ▼", "Start ▼") },
               accent);
    /* 收起状态下的快捷磁贴：前三个常用应用。 */
    if !open {
        for i in 0..3 {
            let (label, _) = APPS[i];
            let (x, y, w, h) = cell_rect(i);
            ui::ghost(win, x, 4, w, BAR_H - 8, label);
        }
    } else {
        for (i, (label, _)) in APPS.iter().enumerate() {
            let (x, y, w, h) = cell_rect(i);
            win.fill(x, y, w, h, ui::card_bg());
            win.frame(x, y, w, h, ui::line());
            win.text(x + 10, y + (h - 12) / 2, ui::text(), ui::fit(label, w - 20));
        }
    }
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] taskbar up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    /* 钉在屏幕底部：WM 给任务栏带留了 NWM_BAR_H。 */
    let (dw, dh) = ui::display_size(sys_port);
    let x = ((dw as i32) - (CW as i32)) / 2;
    let y = (dh as i32) - (CH as i32) - 6;
    let Some(mut win) = wm::Win::create(
        wm_port, x.max(0), y.max(0), CW as i32 + 2, CH as i32 + wm::FRAME_H,
        ui::l("开始", "Start"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(CW, CH, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut open = false;
    win.raise();
    draw(&mut win, open, accent);

    loop {
        let mut redraw = false;
        let mut quit = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Focus(_) => {
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    if ui::inside(start_rect(), mx, my) {
                        open = !open;
                        redraw = true;
                    } else {
                        let mut hit = usize::MAX;
                        for (i, _) in APPS.iter().enumerate() {
                            if ui::inside(cell_rect(i), mx, my) {
                                hit = i;
                                break;
                            }
                        }
                        if hit != usize::MAX && (open || hit < 3) {
                            let (_, name) = APPS[hit];
                            let _ = sinfo::spawn_name(sys_port, name);
                            if open {
                                open = false;
                            }
                            redraw = true;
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
            draw(&mut win, open, accent);
        }
        sys::sleep_ticks(1);
    }
}
