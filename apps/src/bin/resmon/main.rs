//! Novus OS - 资源监视器。
//!
//! 四张实时曲线面板：CPU、内存、磁盘读/写、网络收/发。数据全部来自
//! `sinfo::monitor` 的累计计数，经 `resmon_core::Tracker` 转成百分比和
//! KiB/s，再由 `resmon_core::History` 保存最近 17 个采样点（约 8 秒，
//! 500 ms 采样一次），以折线绘制。空格暂停/继续，R 清空曲线重新基线，
//! Esc 关闭。
//!
//! 形状预算：页面 3 + 卡片 8 + 图框/网格 8 + 6 条曲线 * 16 段 = 115，
//! 低于 WM 的 120 条上限。

#![no_std]
#![no_main]

use novus_apps::{ipc, resmon_core, sinfo, sys, ui, wm};
use resmon_core::{Counters, History, Reading, Tracker, HISTORY};

const CW: i16 = 600;
const CH: i16 = 430;

const SAMPLE_LOOPS: u32 = 50;

const CARD_W: i16 = 284;
const CARD_H: i16 = 168;
const CARD_X: [i16; 2] = [10, 306];
const CARD_Y: [i16; 2] = [74, 250];

const PLOT_DX: i16 = 12;
const PLOT_DY: i16 = 64;
const PLOT_W: i16 = 260;
const PLOT_H: i16 = 90;

struct State {
    tracker: Tracker,
    hist: History,
    reading: Reading,
    paused: bool,
}

impl State {
    fn new() -> State {
        State {
            tracker: Tracker::new(),
            hist: History::new(),
            reading: Tracker::new().last(),
            paused: false,
        }
    }

    fn read_sample(&mut self, port: u64) -> bool {
        let Some(c) = read_counters(port) else {
            return false;
        };
        let r = self.tracker.observe(c);
        self.reading = r;
        self.hist.push(r.sample);
        true
    }

    fn restart(&mut self, port: u64) {
        self.hist.clear();
        self.tracker.reset();
        self.read_sample(port);
    }
}

fn read_counters(port: u64) -> Option<Counters> {
    let m = sinfo::monitor(port)?;
    Some(Counters {
        uptime: m.uptime,
        cpu_busy_ticks: m.cpu_busy_ticks,
        mem_total_kb: m.mem_total_kb,
        mem_free_kb: m.mem_free_kb,
        disk_read_bytes: m.disk_read_bytes,
        disk_write_bytes: m.disk_write_bytes,
        net_rx_bytes: m.net_rx_bytes,
        net_tx_bytes: m.net_tx_bytes,
        cpu_count: m.cpu_count,
        net_speed_mbps: m.net_speed_mbps,
        net_link: m.net_link,
        net_state: m.net_state,
    })
}

fn draw_series(
    win: &mut wm::Win,
    vals: &[u32; HISTORY],
    n: usize,
    gx: i16,
    gy: i16,
    gw: i16,
    gh: i16,
    max: u32,
    color: u32,
) {
    let mut pts = [(0i16, 0i16); HISTORY];
    let k = resmon_core::chart_points(vals, n, gw, gh, max, &mut pts);
    if k == 0 {
        return;
    }
    if k == 1 {
        let px = (gx + pts[0].0 - 1).clamp(gx + 1, gx + gw - 2);
        let py = (gy + pts[0].1 - 1).clamp(gy + 1, gy + gh - 2);
        win.fill(px, py, 2, 2, color);
        return;
    }
    for i in 1..k {
        let (px, py) = pts[i - 1];
        let (nx, ny) = pts[i];
        win.shape(
            wm::OP_LINE,
            gx + px,
            gy + py,
            nx - px,
            ny - py,
            color,
        );
    }
}

fn draw_graph_frame(win: &mut wm::Win, x: i16, y: i16) {
    let gx = x + PLOT_DX;
    let gy = y + PLOT_DY;
    win.frame(gx, gy, PLOT_W, PLOT_H, ui::line());
    win.fill(gx + 1, gy + PLOT_H / 2, PLOT_W - 2, 1, ui::line());
}

fn draw_title(win: &mut wm::Win, x: i16, y: i16, title: &str) {
    win.text(x + 12, y + 10, ui::dim(), title);
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    let subtitle = if st.paused {
        ui::l(
            "实时曲线 · 已暂停（空格继续，R 重置）",
            "Live charts · Paused (Space resume, R reset)",
        )
    } else {
        ui::l(
            "实时曲线 · 500 ms 采样（空格暂停，R 重置）",
            "Live charts · 500 ms samples (Space pause, R reset)",
        )
    };
    ui::page(
        win,
        ui::cw(),
        ui::ch(),
        ui::l("资源监视器", "Resource Monitor"),
        subtitle,
    );

    let (ordered, n) = st.hist.ordered();
    let mut cpu_v = [0u32; HISTORY];
    let mut mem_v = [0u32; HISTORY];
    let mut disk_r = [0u32; HISTORY];
    let mut disk_w = [0u32; HISTORY];
    let mut net_rx = [0u32; HISTORY];
    let mut net_tx = [0u32; HISTORY];
    for i in 0..n {
        let s = ordered[i];
        cpu_v[i] = s.cpu_pct as u32;
        mem_v[i] = s.mem_pct as u32;
        disk_r[i] = s.disk_r_kib;
        disk_w[i] = s.disk_w_kib;
        net_rx[i] = s.net_rx_kib;
        net_tx[i] = s.net_tx_kib;
    }

    let cur = st.reading.sample;
    let peak_cpu = st.hist.peak_cpu();
    let peak_mem = st.hist.peak_mem();
    let peak_dr = st.hist.peak_disk_r();
    let peak_dw = st.hist.peak_disk_w();
    let peak_rx = st.hist.peak_net_rx();
    let disk_max = resmon_core::axis_scale(peak_dr.max(peak_dw));
    let net_max = resmon_core::axis_scale(peak_rx.max(st.hist.peak_net_tx()));

    /* ---- CPU ------------------------------------------------------------ */
    let x = CARD_X[0];
    let y = CARD_Y[0];
    ui::card(win, x, y, CARD_W, CARD_H);
    draw_title(win, x, y, "CPU");
    let mut b1 = [0u8; 12];
    let mut b2 = [0u8; 12];
    let cur_cpu = ui::fmt_u32(cur.cpu_pct as u32, &mut b1);
    win.text_big(x + 12, y + 27, ui::text(), cur_cpu);
    win.text_big(x + 12 + ui::width_big(cur_cpu) + 3, y + 27, ui::dim(), "%");
    let pc = ui::fmt_u32(peak_cpu, &mut b2);
    win.text(x + 12, y + 48, ui::dim(), ui::l("峰值", "Peak"));
    win.text(x + 58, y + 48, ui::text(), pc);
    win.text(x + 58 + ui::width(pc) + 2, y + 48, ui::dim(), "%");
    let cc = ui::fmt_u32(st.reading.cpu_count, &mut b1);
    win.text(x + 160, y + 48, ui::dim(), ui::l("核心", "Cores"));
    win.text(x + 236, y + 48, ui::text(), cc);
    draw_graph_frame(win, x, y);
    draw_series(
        win,
        &cpu_v,
        n,
        x + PLOT_DX,
        y + PLOT_DY,
        PLOT_W,
        PLOT_H,
        100,
        accent,
    );

    /* ---- 内存 ----------------------------------------------------------- */
    let x = CARD_X[1];
    let y = CARD_Y[0];
    ui::card(win, x, y, CARD_W, CARD_H);
    draw_title(win, x, y, ui::l("内存", "Memory"));
    let cur_mem = ui::fmt_u32(cur.mem_pct as u32, &mut b1);
    win.text_big(x + 12, y + 27, ui::text(), cur_mem);
    win.text_big(x + 12 + ui::width_big(cur_mem) + 3, y + 27, ui::dim(), "%");
    let pm = ui::fmt_u32(peak_mem, &mut b2);
    win.text(x + 12, y + 48, ui::dim(), ui::l("峰值", "Peak"));
    win.text(x + 58, y + 48, ui::text(), pm);
    win.text(x + 58 + ui::width(pm) + 2, y + 48, ui::dim(), "%");
    let used_mb = (st.reading.mem_used_kb / 1024).min(u32::MAX as u64) as u32;
    let total_mb = (st.reading.mem_total_kb / 1024).min(u32::MAX as u64) as u32;
    let us = ui::fmt_u32(used_mb, &mut b1);
    win.text(x + 160, y + 48, ui::text(), us);
    let ux = x + 160 + ui::width(us) + 3;
    win.text(ux, y + 48, ui::dim(), "/");
    let ts = ui::fmt_u32(total_mb, &mut b2);
    win.text(ux + 8, y + 48, ui::text(), ts);
    win.text(ux + 8 + ui::width(ts) + 3, y + 48, ui::dim(), "MiB");
    draw_graph_frame(win, x, y);
    draw_series(
        win,
        &mem_v,
        n,
        x + PLOT_DX,
        y + PLOT_DY,
        PLOT_W,
        PLOT_H,
        100,
        ui::good(),
    );

    /* ---- 磁盘 ----------------------------------------------------------- */
    let x = CARD_X[0];
    let y = CARD_Y[1];
    ui::card(win, x, y, CARD_W, CARD_H);
    draw_title(win, x, y, ui::l("磁盘", "Disk"));
    let rd = ui::fmt_u32(cur.disk_r_kib, &mut b1);
    win.text_big(x + 12, y + 27, ui::text(), rd);
    win.text_big(
        x + 12 + ui::width_big(rd) + 4,
        y + 27,
        ui::dim(),
        ui::l("KiB/s 读", "KiB/s read"),
    );
    win.text(x + 12, y + 48, ui::dim(), ui::l("写", "Write"));
    let wr = ui::fmt_u32(cur.disk_w_kib, &mut b2);
    win.text(x + 52, y + 48, ui::text(), wr);
    win.text(x + 52 + ui::width(wr) + 3, y + 48, ui::dim(), "KiB/s");
    let pdr = ui::fmt_u32(peak_dr, &mut b1);
    win.text(x + 168, y + 48, ui::dim(), ui::l("峰值", "Peak"));
    win.text(x + 212, y + 48, ui::text(), pdr);
    win.text(x + 212 + ui::width(pdr) + 3, y + 48, ui::dim(), "KiB/s");
    draw_graph_frame(win, x, y);
    draw_series(
        win,
        &disk_r,
        n,
        x + PLOT_DX,
        y + PLOT_DY,
        PLOT_W,
        PLOT_H,
        disk_max,
        accent,
    );
    draw_series(
        win,
        &disk_w,
        n,
        x + PLOT_DX,
        y + PLOT_DY,
        PLOT_W,
        PLOT_H,
        disk_max,
        ui::warn(),
    );

    /* ---- 网络 ----------------------------------------------------------- */
    let x = CARD_X[1];
    let y = CARD_Y[1];
    ui::card(win, x, y, CARD_W, CARD_H);
    draw_title(win, x, y, ui::l("网络", "Network"));
    if st.reading.net_speed_mbps != 0 {
        let sp = ui::fmt_u32(st.reading.net_speed_mbps, &mut b1);
        let sx = x + CARD_W - 12 - ui::width(sp) - 28;
        win.text(sx, y + 10, ui::dim(), sp);
        win.text(sx + ui::width(sp) + 3, y + 10, ui::dim(), "Mbps");
    }
    let rx = ui::fmt_u32(cur.net_rx_kib, &mut b1);
    win.text_big(x + 12, y + 27, ui::text(), rx);
    win.text_big(
        x + 12 + ui::width_big(rx) + 4,
        y + 27,
        ui::dim(),
        ui::l("KiB/s 收", "KiB/s down"),
    );
    win.text(x + 12, y + 48, ui::dim(), ui::l("发", "Up"));
    let tx = ui::fmt_u32(cur.net_tx_kib, &mut b2);
    win.text(x + 52, y + 48, ui::text(), tx);
    win.text(x + 52 + ui::width(tx) + 3, y + 48, ui::dim(), "KiB/s");
    let prx = ui::fmt_u32(peak_rx, &mut b1);
    win.text(x + 168, y + 48, ui::dim(), ui::l("峰值", "Peak"));
    win.text(x + 212, y + 48, ui::text(), prx);
    win.text(x + 212 + ui::width(prx) + 3, y + 48, ui::dim(), "KiB/s");
    draw_graph_frame(win, x, y);
    draw_series(
        win,
        &net_rx,
        n,
        x + PLOT_DX,
        y + PLOT_DY,
        PLOT_W,
        PLOT_H,
        net_max,
        ui::good(),
    );
    draw_series(
        win,
        &net_tx,
        n,
        x + PLOT_DX,
        y + PLOT_DY,
        PLOT_W,
        PLOT_H,
        net_max,
        ui::warn(),
    );

    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] resmon up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else {
        sys::exit(1)
    };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else {
        sys::exit(2)
    };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port,
        wx as i32,
        wy as i32,
        cw as i32 + 2,
        ch as i32 + wm::FRAME_H,
        ui::l("资源监视器", "Resource Monitor"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new();
    st.read_sample(sys_port);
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
                wm::Ev::Key(k, _) if k == b' ' as u32 || k == b'p' as u32 || k == b'P' as u32 => {
                    st.paused = !st.paused;
                    if !st.paused {
                        st.tracker.reset();
                        if let Some(c) = read_counters(sys_port) {
                            st.reading = st.tracker.observe(c);
                        }
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, _) if k == b'r' as u32 || k == b'R' as u32 => {
                    st.restart(sys_port);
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
        if idle >= SAMPLE_LOOPS {
            idle = 0;
            if !st.paused {
                st.read_sample(sys_port);
            }
            redraw = true;
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
