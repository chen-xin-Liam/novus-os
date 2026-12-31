//! Novus OS - 性能监视器。
//!
//! 每 40 tick 采样一次：CPU% 来自非 idle 进程的 tick 增量（与任务
//! 管理器同一口径），内存占用来自 sysinfo 的 free/total。两条 48 点
//! 直方图，一个图一个 shape 预算内。侧栏给出任务数、窗口数、IPC
//! 收发/丢弃与运行时间。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 600;
const CH: i16 = 430;

const MAX_ROWS: usize = 64;
const SAMPLES: usize = 48;
const SAMPLE_MS: u64 = 40; /* 采样间隔，tick 数（1 tick = 10ms） */

const GRAPH_H: i16 = 96;
const GRAPH_W: i16 = 300;

const NAME_MAX: usize = 10;

#[derive(Clone, Copy)]
struct Row {
    pid: u32,
    ticks: u32,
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

fn sample_cpu(rows: &[Row], n: usize, old: &[Row], old_n: usize, elapsed: u64) -> u32 {
    if elapsed == 0 {
        return 0;
    }
    let mut active = 0u64;
    for i in 0..n {
        let mut ot = None;
        for j in 0..old_n {
            if old[j].pid == rows[i].pid {
                ot = Some(old[j].ticks);
                break;
            }
        }
        let Some(ot) = ot else { continue };
        let d = rows[i].ticks.wrapping_sub(ot) as u64;
        if rows[i].name() != "idle" {
            active += d;
        }
    }
    ((active.saturating_mul(100) / elapsed).min(100)) as u32
}

struct State {
    cpu_hist: [u8; SAMPLES],
    cpu_n: usize,
    mem_hist: [u8; SAMPLES],
    mem_n: usize,
    cpu: u32,
    mem_pct: u32,
    mem_used_kb: u32,
    mem_total_kb: u32,
    tasks: u32,
    windows: u32,
    ipc_sent: u32,
    ipc_drop: u32,
    uptime: u64,
}

impl State {
    fn new() -> State {
        State {
            cpu_hist: [0; SAMPLES], cpu_n: 0,
            mem_hist: [0; SAMPLES], mem_n: 0,
            cpu: 0, mem_pct: 0, mem_used_kb: 0, mem_total_kb: 0,
            tasks: 0, windows: 0, ipc_sent: 0, ipc_drop: 0, uptime: 0,
        }
    }

    fn push_cpu(&mut self, v: u32) {
        if self.cpu_n < SAMPLES {
            self.cpu_hist[self.cpu_n] = v.min(100) as u8;
            self.cpu_n += 1;
        } else {
            self.cpu_hist.copy_within(1.., 0);
            self.cpu_hist[SAMPLES - 1] = v.min(100) as u8;
        }
    }

    fn push_mem(&mut self, v: u32) {
        if self.mem_n < SAMPLES {
            self.mem_hist[self.mem_n] = v.min(100) as u8;
            self.mem_n += 1;
        } else {
            self.mem_hist.copy_within(1.., 0);
            self.mem_hist[SAMPLES - 1] = v.min(100) as u8;
        }
    }
}

fn graph(win: &mut wm::Win, x: i16, y: i16, hist: &[u8; SAMPLES], n: usize, color: u32) {
    win.frame(x, y, GRAPH_W, GRAPH_H, ui::line());
    /* 50% 基准虚线：一条 frame 即可。 */
    win.shape(wm::OP_HLINE, x, y + GRAPH_H / 2, GRAPH_W, 1, ui::line());
    let bar_w = GRAPH_W / SAMPLES as i16;
    for i in 0..n {
        let v = hist[i] as i16;
        if v == 0 {
            continue;
        }
        let h = (v * (GRAPH_H - 4)) / 100;
        let bx = x + 2 + (i as i16) * bar_w;
        win.fill(bx, y + GRAPH_H - 2 - h, bar_w - 2, h, color);
    }
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("性能监视器", "Performance Monitor"),
             ui::l("CPU 与内存采样", "CPU and memory sampling"));

    /* CPU 卡。 */
    let cx = ui::content_x();
    ui::card(win, cx, 64, GRAPH_W + 24, GRAPH_H + 44);
    win.text(cx + 12, 72, ui::dim(), ui::l("CPU", "CPU"));
    let mut cb = [0u8; 12];
    let cs = ui::fmt_u32(st.cpu, &mut cb);
    let mut pct = [0u8; 3];
    pct[0] = b'%';
    win.text_big(cx + 60, 70, ui::text(), cs);
    win.text(cx + 60 + ui::width_big(cs) + 4, 78, ui::dim(), "%");
    graph(win, cx + 12, 92, &st.cpu_hist, st.cpu_n, accent);

    /* 内存卡。 */
    ui::card(win, cx, 64 + GRAPH_H + 56, GRAPH_W + 24, GRAPH_H + 44);
    win.text(cx + 12, 64 + GRAPH_H + 64, ui::dim(), ui::l("内存", "Memory"));
    let mut mb = [0u8; 8];
    let ms = ui::fmt_u32(st.mem_pct, &mut mb);
    win.text_big(cx + 60, 64 + GRAPH_H + 62, ui::text(), ms);
    win.text(cx + 60 + ui::width_big(ms) + 4, 64 + GRAPH_H + 70, ui::dim(), "%");
    graph(win, cx + 12, 64 + GRAPH_H + 84, &st.mem_hist, st.mem_n, ui::good());

    /* 侧栏。 */
    let sx = cx + GRAPH_W + 48;
    let sy = 70;
    let mut nb = [0u8; 12];
    win.text(sx, sy, ui::dim(), ui::l("任务数", "Tasks"));
    win.text(sx + 110, sy, ui::text(), ui::fmt_u32(st.tasks, &mut nb));
    win.text(sx, sy + 24, ui::dim(), ui::l("窗口数", "Windows"));
    let mut wb = [0u8; 12];
    win.text(sx + 110, sy + 24, ui::text(), ui::fmt_u32(st.windows, &mut wb));
    win.text(sx, sy + 48, ui::dim(), ui::l("IPC 发送", "IPC sent"));
    let mut ib = [0u8; 12];
    win.text(sx + 110, sy + 48, ui::text(), ui::fmt_u32(st.ipc_sent, &mut ib));
    win.text(sx, sy + 72, ui::dim(), ui::l("IPC 丢弃", "IPC dropped"));
    let mut db = [0u8; 12];
    win.text(sx + 110, sy + 72, ui::text(), ui::fmt_u32(st.ipc_drop, &mut db));
    win.text(sx, sy + 96, ui::dim(), ui::l("内存", "Memory"));
    let mut ub = [0u8; 12];
    let mut tb = [0u8; 12];
    let us = ui::fmt_u32(st.mem_used_kb / 1024, &mut ub);
    let ts = ui::fmt_u32(st.mem_total_kb / 1024, &mut tb);
    win.text(sx + 110, sy + 96, ui::text(), us);
    win.text(sx + 150, sy + 96, ui::dim(), "/");
    win.text(sx + 162, sy + 96, ui::text(), ts);
    win.text(sx + 200, sy + 96, ui::dim(), "MiB");
    win.text(sx, sy + 120, ui::dim(), ui::l("运行时间", "Uptime"));
    let mut ub2 = [0u8; 16];
    let secs = (st.uptime / 100) as u32;
    let us2 = ui::fmt_u32(secs, &mut ub2);
    win.text(sx + 110, sy + 120, ui::text(), us2);
    win.text(sx + 150, sy + 120, ui::dim(), "s");
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] perfmon up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("性能监视器", "Performance Monitor"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let accent = ui::accent();

    let mut st = State::new();
    let mut old = [Row { pid: 0, ticks: 0, name: [0; NAME_MAX] }; MAX_ROWS];
    let mut old_n = 0usize;
    let mut old_uptime = sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(0);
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
        if idle >= SAMPLE_MS as u32 {
            idle = 0;
            /* 采样。 */
            let mut rows = [Row { pid: 0, ticks: 0, name: [0; NAME_MAX] }; MAX_ROWS];
            let n = {
                let mut cnt = 0usize;
                let mut index = 0u16;
                loop {
                    let Some(page) = sinfo::tasks2(sys_port, index) else { break };
                    if page.n == 0 { break; }
                    for i in 0..page.n as usize {
                        if cnt >= MAX_ROWS { break; }
                        let r = &page.rec[i];
                        let src = r.name();
                        let nl = src.len().min(NAME_MAX);
                        let mut nm = [0u8; NAME_MAX];
                        nm[..nl].copy_from_slice(&src.as_bytes()[..nl]);
                        rows[cnt] = Row { pid: r.pid, ticks: r.cpu_ticks, name: nm };
                        cnt += 1;
                    }
                    index += page.n as u16;
                    if cnt >= MAX_ROWS { break; }
                }
                cnt
            };
            let stats = sinfo::stats(sys_port);
            let uptime = stats.as_ref().map(|s| s.uptime).unwrap_or(old_uptime);
            st.cpu = sample_cpu(&rows, n, &old, old_n, uptime.wrapping_sub(old_uptime));
            st.tasks = stats.as_ref().map(|s| s.tasks).unwrap_or(0);
            st.windows = stats.as_ref().map(|s| s.windows).unwrap_or(0);
            st.ipc_sent = stats.as_ref().map(|s| s.ipc_sent).unwrap_or(0);
            st.ipc_drop = stats.as_ref().map(|s| s.ipc_drop).unwrap_or(0);
            st.uptime = uptime;
            st.mem_total_kb = stats.as_ref().map(|s| s.total_kb as u32).unwrap_or(0);
            st.mem_used_kb = stats
                .as_ref()
                .map(|s| s.total_kb.saturating_sub(s.free_kb) as u32)
                .unwrap_or(0);
            st.mem_pct = if st.mem_total_kb > 0 {
                (st.mem_used_kb.saturating_mul(100) / st.mem_total_kb).min(100)
            } else {
                0
            };
            st.push_cpu(st.cpu);
            st.push_mem(st.mem_pct);
            old.copy_from_slice(&rows);
            old_n = n;
            old_uptime = uptime;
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
