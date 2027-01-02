//! Novus OS - 系统诊断（软件全家桶新增，dxdiag 风格）。
//!
//! 三个标签页（按 1/2/3 切换，Esc 退出），全部数据来自真实内核接口：
//!   [1] 系统：/proc/meminfo、/proc/cpuinfo、sysinfo 运行时间
//!   [2] 显示：sys::dwm_query 的分辨率/主输出/DWM 模式与窗口数、/proc/version
//!   [3] 设备与中断：/proc/irq、/proc/mounts、sys::process_list 进程表
//! 读 /proc 走普通文件 syscall，顺带端到端验证 A9-1 合成文件系统。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 520;
const CH: i16 = 396;
const LINE_H: i16 = 18;
const MAX_LINES: usize = 16;
const LINE_MAX: usize = 96;

type Lines = [[u8; LINE_MAX]; MAX_LINES];

fn put(lines: &mut Lines, n: &mut usize, s: &str) {
    if *n >= MAX_LINES {
        return;
    }
    let mut len = 0usize;
    for &b in s.as_bytes() {
        if len + 1 >= LINE_MAX { break; }
        lines[*n][len] = b;
        len += 1;
    }
    lines[*n][len] = 0;
    *n += 1;
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] dxdiag up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("系统诊断", "DirectX Diagnostics"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut tab = 0u32;

    draw(&mut win, accent, tab, sys_port);

    loop {
        let mut redraw = false;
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
                    } else if k == b'1' as u32 {
                        tab = 0;
                        redraw = true;
                    } else if k == b'2' as u32 {
                        tab = 1;
                        redraw = true;
                    } else if k == b'3' as u32 {
                        tab = 2;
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
        if redraw {
            draw(&mut win, accent, tab, sys_port);
        }
        sys::sleep_ticks(1);
    }
}

/// Read up to `buf.len()` bytes of a generated /proc file through the VFS.
fn proc_read(path: &str, buf: &mut [u8]) -> usize {
    let Some(fd) = fs::open(path, false) else { return 0 };
    let n = fs::read(fd, buf);
    fs::close(fd);
    if n > 0 && (n as usize) <= buf.len() {
        n as usize
    } else {
        0
    }
}

fn proc_lines(path: &str, lines: &mut Lines, n: &mut usize) {
    let mut buf = [0u8; 512];
    let len = proc_read(path, &mut buf);
    let text = core::str::from_utf8(&buf[..len]).unwrap_or("");
    for line in text.split('\n') {
        if !line.is_empty() {
            put(lines, n, line);
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, tab: u32, sys_port: u64) {
    let mut lines: Lines = [[0u8; LINE_MAX]; MAX_LINES];
    let mut n = 0usize;
    let stats = sinfo::stats(sys_port);

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 76, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("系统诊断", "DirectX Diagnostics"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("1 系统 · 2 显示 · 3 设备/中断 · Esc 退出",
                   "1 System  2 Display  3 Devices/IRQ  Esc quit"));

    for i in 0..3u32 {
        let x = 16 + i as i16 * 110;
        win.fill(x, 84, 102, 20, if tab == i { accent } else { ui::card_bg() });
        let label = match i {
            0 => ui::l("系统", "System"),
            1 => ui::l("显示", "Display"),
            _ => ui::l("设备", "Devices"),
        };
        win.text(x + 10, 88, if tab == i { ui::on_color(accent) } else { ui::dim() },
                 label);
    }

    match tab {
        0 => {
            proc_lines("/proc/meminfo", &mut lines, &mut n);
            proc_lines("/proc/cpuinfo", &mut lines, &mut n);
            if let Some(s) = stats.as_ref() {
                let mut b = ui::Buf::new();
                b.s(ui::l("运行时间: ", "Uptime: ")).num((s.uptime / 100) as u32)
                 .s(" s");
                put(&mut lines, &mut n, b.str());
            }
        }
        1 => {
            let mut q = sys::DwmQuery {
                mode: 0, count: 0, desktop_width: 0, desktop_height: 0,
                out: [sys::DwmOutput { width: 0, height: 0, primary: 0,
                                       available: 0, pad: [0; 2],
                                       refresh_mhz: 0, x: 0, y: 0,
                                       phys_width: 0, phys_height: 0,
                                       enabled: 0, pad2: [0; 3] }; 4],
            };
            if sys::dwm_query(&mut q) == 0 {
                let mut b = ui::Buf::new();
                b.s(ui::l("DWM 模式: ", "DWM mode: ")).num(q.mode);
                put(&mut lines, &mut n, b.str());
                let mut b2 = ui::Buf::new();
                b2.s(ui::l("输出数量: ", "Outputs: ")).num(q.count);
                put(&mut lines, &mut n, b2.str());
                let mut i = 0usize;
                while i < 4 && i < q.count as usize {
                    let o = q.out[i];
                    let mut b3 = ui::Buf::new();
                    b3.s(if o.primary != 0 { "* " } else { "  " })
                      .s(ui::l("输出 ", "Output ")).num(i as u32)
                      .s(": ").num(o.width).s("x").num(o.height);
                    put(&mut lines, &mut n, b3.str());
                    i += 1;
                }
            }
            if let Some(s) = stats.as_ref() {
                let mut b = ui::Buf::new();
                b.s(ui::l("活动窗口: ", "Windows: ")).num(s.windows);
                put(&mut lines, &mut n, b.str());
            }
            proc_lines("/proc/version", &mut lines, &mut n);
        }
        _ => {
            proc_lines("/proc/irq", &mut lines, &mut n);
            proc_lines("/proc/mounts", &mut lines, &mut n);
            let empty = sys::ProcessInfo { pid: 0, ppid: 0, state: 0, name: [0u8; 16] };
            let mut procs = [empty; 6];
            let got = sys::process_list(&mut procs);
            for i in 0..got.min(6) as usize {
                let p = &procs[i];
                let mut nb = [0u8; 16];
                let mut nl = 0usize;
                for &c in p.name.iter() {
                    if c == 0 || nl >= 15 { break; }
                    nb[nl] = c;
                    nl += 1;
                }
                let name = core::str::from_utf8(&nb[..nl]).unwrap_or("");
                let mut b = ui::Buf::new();
                b.s("PID ").num(p.pid as u32).s(" ").s(name);
                put(&mut lines, &mut n, b.str());
            }
        }
    }

    let mut y: i16 = 110;
    for i in 0..n {
        if let Ok(s) = core::str::from_utf8(&lines[i]) {
            win.text(18, y, ui::text(), s);
            y += LINE_H;
        }
    }
    win.invalidate();
}
