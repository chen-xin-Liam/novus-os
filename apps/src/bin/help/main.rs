//! Novus OS - 应用中心（软件全家桶索引）。
//!
//! 内置应用索引 + 过滤：键入字母做子序列过滤，↑↓ 选择，回车经
//! SYS_EXECVE 用 /Novus/bin/<name>.nuc 直接拉起该应用（当前镜像被
//! 替换，与 nsh 的 run 语义一致）。数据是静态索引表，不重复内核
//! g_apps 表（blob 顺序以内核为准）。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 460;
const CH: i16 = 380;

/* (启动名, 中文名, 英文名) */
const APPS: [(&str, &str, &str); 52] = [
    ("fileman", "文件管理器", "Files"),
    ("taskman", "任务管理器", "Task Manager"),
    ("settings", "设置", "Settings"),
    ("netman", "网络管理", "Network"),
    ("session", "会话管理器", "Session"),
    ("setup", "安装向导", "Setup"),
    ("nsh", "终端", "Shell"),
    ("devmgmt", "设备管理器", "Device Manager"),
    ("novusd", "NovusDefender", "Defender"),
    ("dwm", "合成器", "Compositor"),
    ("hello", "示例程序", "Hello"),
    ("imgview", "图片查看器", "Image Viewer"),
    ("pdfview", "PDF 查看器", "PDF Viewer"),
    ("sudoku", "数独", "Sudoku"),
    ("memory", "记忆翻牌", "Memory"),
    ("graph", "函数绘图", "Graph"),
    ("password", "密码生成器", "Passwords"),
    ("oobe", "首次开机向导", "OOBE"),
    ("browser", "浏览器", "Browser"),
    ("calc", "计算器", "Calculator"),
    ("notepad", "记事本", "Notepad"),
    ("paint", "画图", "Paint"),
    ("charmap", "字符映射表", "Character Map"),
    ("fontview", "字体查看器", "Font Viewer"),
    ("clock", "时钟", "Clock"),
    ("perfmon", "性能监视器", "Performance"),
    ("eventvwr", "事件查看器", "Event Viewer"),
    ("resmon", "资源监视器", "Resource Monitor"),
    ("services", "服务", "Services"),
    ("regedit", "注册表", "Registry"),
    ("diskmgmt", "磁盘管理", "Disk Management"),
    ("cleandisk", "清理磁盘", "Disk Cleanup"),
    ("cmd", "命令提示符", "Command Prompt"),
    ("control", "控制台", "Control Panel"),
    ("winver", "关于本机", "About"),
    ("taskbar", "任务栏", "Taskbar"),
    ("calendar", "日历", "Calendar"),
    ("dxdiag", "系统诊断", "Diagnostics"),
    ("unitconv", "单位换算", "Unit Converter"),
    ("stopwatch", "秒表", "Stopwatch"),
    ("worldclock", "世界时钟", "World Clock"),
    ("colorpick", "调色板", "Color Picker"),
    ("game2048", "2048", "2048"),
    ("minesweeper", "扫雷", "Minesweeper"),
    ("hashtool", "哈希计算器", "Hash Tool"),
    ("base64tool", "Base64 工具", "Base64 Tool"),
    ("timer", "倒计时", "Timer"),
    ("display", "显示设置", "Display"),
    ("sudoku", "数独", "Sudoku"),
    ("memory", "记忆翻牌", "Memory"),
    ("graph", "函数绘图", "Graph"),
    ("password", "密码生成器", "Passwords"),
];

/* 子序列匹配：过滤词的字符按序出现在名字里即命中（大小写不敏感）。 */
fn subseq(name: &str, filter: &[u8]) -> bool {
    if filter.is_empty() {
        return true;
    }
    let mut fi = 0usize;
    for c in name.as_bytes() {
        if fi < filter.len()
            && c.to_ascii_lowercase() == filter[fi].to_ascii_lowercase()
        {
            fi += 1;
        }
    }
    fi == filter.len()
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] help up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("应用中心", "App Hub"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut filter = [0u8; 16];
    let mut fn_ = 0usize;
    let mut sel = 0usize;
    let mut scroll = 0usize;

    draw(&mut win, accent, &filter, fn_, sel, scroll);

    loop {
        let mut redraw = false;
        let mut launch: Option<&'static str> = None;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    } else if k == wm::KEY_BACK {
                        if fn_ > 0 {
                            fn_ -= 1;
                            filter[fn_] = 0;
                            sel = 0;
                            scroll = 0;
                        }
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        sel = sel.saturating_sub(1);
                        if sel < scroll {
                            scroll = sel;
                        }
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        sel += 1;
                        if sel < APPS.len() && sel >= scroll + 10 {
                            scroll = sel - 9;
                        }
                        if sel >= APPS.len() {
                            sel = APPS.len() - 1;
                        }
                        redraw = true;
                    } else if k == wm::KEY_ENTER {
                        /* 过滤后的第 sel 项。 */
                        let mut idx = 0usize;
                        for a in APPS.iter() {
                            if subseq(a.0, &filter[..fn_]) {
                                if idx == sel {
                                    launch = Some(a.0);
                                    break;
                                }
                                idx += 1;
                            }
                        }
                    } else if k == wm::KEY_DELETE {
                        filter = [0; 16];
                        fn_ = 0;
                        sel = 0;
                        scroll = 0;
                        redraw = true;
                    } else if (0x20..=0x7E).contains(&k) {
                        if fn_ + 1 < 16 {
                            filter[fn_] = k as u8;
                            fn_ += 1;
                            filter[fn_] = 0;
                            sel = 0;
                            scroll = 0;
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
        if let Some(name) = launch {
            /* SYS_EXECVE：以 /Novus/bin/<name>.nuc 替换当前镜像。 */
            let mut path = [0u8; 48];
            let prefix = b"/Novus/bin/";
            let mut n = 0usize;
            for &c in prefix.iter() {
                path[n] = c;
                n += 1;
            }
            for &c in name.as_bytes() {
                path[n] = c;
                n += 1;
            }
            for &c in b".nuc" {
                path[n] = c;
                n += 1;
            }
            path[n] = 0;
            let _ = sys::call(50, path.as_ptr() as u64, 0, 0, 0);
            /* execve 失败（镜像缺失）：留在本应用。 */
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, &filter, fn_, sel, scroll);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, filter: &[u8], fn_: usize,
        sel: usize, scroll: usize) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("应用中心", "App Hub"));
    let mut sb = ui::Buf::new();
    let mut matches = 0usize;
    for a in APPS.iter() {
        if subseq(a.0, &filter[..fn_]) {
            matches += 1;
        }
    }
    sb.s(ui::l("共 ", "Total ")).num(matches as u32)
      .s(ui::l(" 个 · 回车 启动 · Del 清过滤", " apps  Enter launch  Del clear"));
    win.text(190, 28, ui::on_color(accent), sb.str());

    /* 过滤输入行。 */
    win.frame(12, 74, ui::cw() - 24, 24, accent);
    let mut shown = [0u8; 18];
    let mut sn = 0usize;
    for &c in filter[..fn_].iter() {
        if sn + 1 < shown.len() {
            shown[sn] = c;
            sn += 1;
        }
    }
    if sn < shown.len() {
        shown[sn] = b'_';
        sn += 1;
    }
    win.text(20, 78, ui::text(),
             core::str::from_utf8(&shown[..sn]).unwrap_or(""));

    /* 列表（可见 10 行）。 */
    let mut idx = 0usize;
    let mut y: i16 = 108;
    let mut shown_n = 0usize;
    for a in APPS.iter() {
        if subseq(a.0, &filter[..fn_]) {
            if idx >= scroll && shown_n < 10 {
                if idx == sel {
                    win.fill(12, y - 3, ui::cw() - 24, 22, ui::card_bg());
                }
                let selected = idx == sel;
                win.text(16, y, if selected { accent } else { ui::text() },
                         a.0);
                win.text(150, y, if selected { ui::text() } else { ui::dim() },
                         a.1);
                win.text(280, y, ui::dim(), a.2);
                shown_n += 1;
                y += 24;
            }
            idx += 1;
        }
    }
    if matches == 0 {
        win.text(20, 108, ui::dim(),
                 ui::l("（无匹配）", "(no match)"));
    }

    win.text(16, CH - 22, ui::dim(),
             ui::l("键入过滤 · ↑↓ 选择 · 回车 启动 · Del 清过滤 · Esc 退出",
                   "Type to filter  Up/Down  Enter launch  Del clear  Esc quit"));
    win.invalidate();
}
