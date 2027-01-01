//! Novus OS - 关于本机。
//!
//! 版本页：系统名与版本号（NOVUS_VERSION_* 宏，与内核同源）、
//! 运行时间、内存、窗口数与内核组件数量。全部来自 sysinfo 真实
//! 数据，没有任何硬编码的假指标。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 420;
const CH: i16 = 330;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] winver up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("关于本机", "About"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let stats = sinfo::stats(sys_port);
    let uptime = stats.as_ref().map(|s| s.uptime).unwrap_or(0);
    let tasks = stats.as_ref().map(|s| s.tasks).unwrap_or(0);
    let windows = stats.as_ref().map(|s| s.windows).unwrap_or(0);
    let total_kb = stats.as_ref().map(|s| s.total_kb).unwrap_or(0);
    let free_kb = stats.as_ref().map(|s| s.free_kb).unwrap_or(0);

    let mut comps = 0u32;
    let mut i = 0u32;
    while i < 64 {
        match sinfo::component(sys_port, i) {
            Some(c) => {
                if c.id_str().is_empty() {
                    break;
                }
                comps += 1;
                i += 1;
            }
            None => break,
        }
    }

    draw(&mut win, accent, uptime, tasks, windows, total_kb, free_kb, comps);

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
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, uptime, tasks, windows, total_kb, free_kb, comps);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, uptime: u64, tasks: u32, windows: u32,
        total_kb: u64, free_kb: u64, comps: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());

    /* 头部。 */
    win.fill(0, 0, ui::cw(), 96, accent);
    win.text_big(24, 24, ui::on_color(accent), "Novus OS");
    let mut version = ui::Buf::new();
    version.s(env!("NOVUS_VERSION")).s(" / ").s(env!("NOVUS_BUILD_ID"));
    win.text(24, 62, ui::on_color(accent), version.str());

    /* 信息卡。 */
    ui::card(win, 16, 108, ui::cw() - 32, 150);
    let cx = 28;
    let mut y = 120;
    let mut ub = [0u8; 14];
    let us = ui::fmt_u32((uptime / 100) as u32, &mut ub);
    let mut ucat = [0u8; 20];
    let mut un = 0;
    for &c in us.as_bytes() { next(&mut ucat, &mut un, c); }
    for &c in b" s" { next(&mut ucat, &mut un, c); }
    row(win, cx, &mut y, ui::l("运行时间", "Uptime"),
        core::str::from_utf8(&ucat[..un]).unwrap_or(""));
    row_kb(win, cx, &mut y, ui::l("内存总量", "Total memory"), total_kb);
    row_kb(win, cx, &mut y, ui::l("内存可用", "Free memory"), free_kb);
    row_u32(win, cx, &mut y, ui::l("任务数", "Tasks"), tasks);
    row_u32(win, cx, &mut y, ui::l("窗口数", "Windows"), windows);
    row_u32(win, cx, &mut y, ui::l("内核组件", "Components"), comps);

    win.text(16, CH - 34, ui::dim(),
             ui::l("Esc 或关闭按钮退出", "Esc or the close button quits"));
    win.invalidate();
}

fn next(buf: &mut [u8], n: &mut usize, b: u8) {
    if *n < buf.len() {
        buf[*n] = b;
        *n += 1;
    }
}

fn row(win: &mut wm::Win, x: i16, y: &mut i16, label: &str, value: &str) {
    win.text(x, *y, ui::dim(), label);
    win.text(x + 130, *y, ui::text(), value);
    *y += 24;
}

fn row_u32(win: &mut wm::Win, x: i16, y: &mut i16, label: &str, v: u32) {
    let mut b = [0u8; 12];
    let s = ui::fmt_u32(v, &mut b);
    row(win, x, y, label, s);
}

fn row_kb(win: &mut wm::Win, x: i16, y: &mut i16, label: &str, kb: u64) {
    let mut b = [0u8; 14];
    let s = ui::fmt_u32((kb / 1024) as u32, &mut b);
    let mut cat = [0u8; 20];
    let mut n = 0;
    for &c in s.as_bytes() { next(&mut cat, &mut n, c); }
    for &c in b" MiB" { next(&mut cat, &mut n, c); }
    row(win, x, y, label, core::str::from_utf8(&cat[..n]).unwrap_or(""));
}
