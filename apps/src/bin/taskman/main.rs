//! Novus OS - task manager.

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const MAX_ROWS: usize = 64;
const GRAPH_SAMPLES: usize = 60;
const CHART_POINTS: usize = 12;
const CORE_CHART_POINTS: usize = 6;
const MAX_CORES: usize = 4;
const SAMPLE_LOOPS: u32 = 100;
const NAME_MAX: usize = 10;
const CMD_MAX: usize = 16;
const COLLAPSED_MAX: usize = 12;

/* ---- design-space layout (client area 640x430) --------------------------- */
fn nav_y(i: usize) -> i16 { ui::px(10) + (i as i16) * ui::px(42) }
fn list_top() -> i16 { ui::px(64) }
fn list_h() -> i16 { ui::px(354) }
fn visible_rows() -> usize { (list_h() / ui::ROW_H) as usize }

#[derive(Clone, Copy)]
struct Row {
    pid: u32,
    ppid: u32,
    cpu_ticks: u32,
    mem_pages: u32,
    disk_kb: u32,
    net_rx_kb: u32,
    net_tx_kb: u32,
    state: u8,
    cpu_pct: u32,
    expanded: bool,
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

fn state_name(s: u8) -> &'static str {
    match s {
        1 => "就绪",
        2 => "运行",
        3 => "退出",
        4 => "等待",
        5 => "暂停",
        _ => "空闲",
    }
}

fn state_color(s: u8) -> u32 {
    match s {
        2 => ui::good(),
        3 => ui::dim(),
        4 => ui::warn(),
        _ => ui::text(),
    }
}

fn sort_rows(rows: &mut [Row; MAX_ROWS], n: usize, mode: u8) {
    for end in (1..n).rev() {
        for i in 0..end {
            let swap = match mode {
                1 => rows[i].pid > rows[i + 1].pid,
                2 => rows[i].cpu_ticks < rows[i + 1].cpu_ticks,
                _ => rows[i].name() > rows[i + 1].name(),
            };
            if swap {
                rows.swap(i, i + 1);
            }
        }
    }
}

/* ---- identity helpers ---------------------------------------------------- */

fn find_pid(rows: &[Row], n: usize, pid: u32) -> Option<usize> {
    (0..n).find(|&i| rows[i].pid == pid)
}

fn is_collapsed(list: &[u32; COLLAPSED_MAX], count: usize, pid: u32) -> bool {
    (0..count).any(|i| list[i] == pid)
}

/* Remember the user's collapse. A long session that collapses more nodes than
 * the table holds evicts the oldest one: the node it forgets simply comes back
 * expanded, the newest collapse still sticks. */
fn set_collapsed(list: &mut [u32; COLLAPSED_MAX], count: &mut usize, pid: u32, on: bool) {
    match (0..*count).find(|&i| list[i] == pid) {
        Some(p) if !on => {
            for i in p..*count - 1 {
                list[i] = list[i + 1];
            }
            *count -= 1;
        }
        Some(_) => {}
        None if on => {
            if *count >= COLLAPSED_MAX {
                for i in 1..COLLAPSED_MAX {
                    list[i - 1] = list[i];
                }
                *count = COLLAPSED_MAX - 1;
            }
            list[*count] = pid;
            *count += 1;
        }
        None => {}
    }
}

/* load() reports every task expanded. Replaying the collapses here is what
 * keeps a tree the user closed from reopening on the next snapshot. */
fn apply_collapsed(rows: &mut [Row; MAX_ROWS], n: usize, list: &[u32; COLLAPSED_MAX],
                   count: usize) {
    for i in 0..n {
        rows[i].expanded = !is_collapsed(list, count, rows[i].pid);
    }
}

/* Which sort a column header asks for: name, CPU, and anything else in the
 * band falls back to PID order. */
fn header_sort(x: i32) -> u8 {
    if x < ui::px(280) as i32 {
        0
    } else if x < ui::px(395) as i32 {
        2
    } else {
        1
    }
}

/* One process's share of the interval between two snapshots. */
fn per_row_cpu(row: &Row, previous: &[Row], elapsed: u64) -> u32 {
    if elapsed == 0 || row.name() == "idle" {
        return 0;
    }
    let Some(old_ticks) = previous
        .iter()
        .find(|old| old.pid == row.pid)
        .map(|old| old.cpu_ticks)
    else {
        return 0;
    };
    let delta = row.cpu_ticks.wrapping_sub(old_ticks) as u64;
    ((delta.saturating_mul(100) / elapsed).min(100)) as u32
}

/* Cumulative byte delta -> KiB/s, using the scheduler tick delta as the
 * elapsed clock (100 ticks per second). */
fn bytes_to_kibs(delta: u64, tick_delta: u64) -> u32 {
    if tick_delta == 0 {
        return 0;
    }
    let kib = delta
        .saturating_mul(100)
        .saturating_div(tick_delta.saturating_mul(1024));
    kib.min(u32::MAX as u64) as u32
}

fn cstr(bytes: &[u8]) -> &str {
    let mut n = 0;
    while n < bytes.len() && bytes[n] != 0 {
        n += 1;
    }
    core::str::from_utf8(&bytes[..n]).unwrap_or("")
}

/* Live performance monitor state: device labels, latest readouts and 60 s
 * of history for the line graphs. */
struct PerfState {
    cpu_hist: [u8; GRAPH_SAMPLES],
    mem_hist: [u8; GRAPH_SAMPLES],
    core_hist: [[u8; GRAPH_SAMPLES]; MAX_CORES],
    disk_r_hist: [u32; GRAPH_SAMPLES],
    disk_w_hist: [u32; GRAPH_SAMPLES],
    net_rx_hist: [u32; GRAPH_SAMPLES],
    net_tx_hist: [u32; GRAPH_SAMPLES],
    count: usize,
    head: usize,
    cpu: u32,
    core: [u32; MAX_CORES],
    mem_used_kb: u64,
    mem_total_kb: u64,
    disk_r_kbs: u32,
    disk_w_kbs: u32,
    net_rx_kbs: u32,
    net_tx_kbs: u32,
    cpu_count: u32,
    prev: Option<sinfo::Monitor>,
    gpu: [u8; 24],
    cpu_brand: [u8; 32],
    net_model: [u8; 32],
    net_speed_mbps: u32,
    net_link: u8,
    net_state: u8,
    disp_w: u32,
    disp_h: u32,
}

impl PerfState {
    fn new() -> PerfState {
        PerfState {
            cpu_hist: [0; GRAPH_SAMPLES],
            mem_hist: [0; GRAPH_SAMPLES],
            core_hist: [[0; GRAPH_SAMPLES]; MAX_CORES],
            disk_r_hist: [0; GRAPH_SAMPLES],
            disk_w_hist: [0; GRAPH_SAMPLES],
            net_rx_hist: [0; GRAPH_SAMPLES],
            net_tx_hist: [0; GRAPH_SAMPLES],
            count: 0,
            head: 0,
            cpu: 0,
            core: [0; MAX_CORES],
            mem_used_kb: 0,
            mem_total_kb: 0,
            disk_r_kbs: 0,
            disk_w_kbs: 0,
            net_rx_kbs: 0,
            net_tx_kbs: 0,
            cpu_count: 1,
            prev: None,
            gpu: [0; 24],
            cpu_brand: [0; 32],
            net_model: [0; 32],
            net_speed_mbps: 0,
            net_link: 0,
            net_state: 0,
            disp_w: 0,
            disp_h: 0,
        }
    }

    fn load_devices(&mut self, port: u64) {
        if let Some(d) = sinfo::display(port) {
            self.gpu = d.gpu;
            let mut picked = None;
            for i in 0..d.count.min(4) as usize {
                if d.out[i].primary() {
                    picked = Some(d.out[i]);
                    break;
                }
            }
            if picked.is_none() && d.count > 0 {
                picked = Some(d.out[0]);
            }
            if let Some(o) = picked {
                self.disp_w = if o.width != 0 { o.width } else { o.pref_width };
                self.disp_h = if o.height != 0 { o.height } else { o.pref_height };
            }
        }
        if let Some(n) = sinfo::net(port) {
            self.net_model = n.model;
            self.net_speed_mbps = n.speed_mbps as u32;
            self.net_link = n.link;
            self.net_state = n.state;
        }
        /* The device tree carries the CPUID brand string on its Processor
         * node; walk the paged list once at startup. */
        let mut idx = 0u16;
        while idx < 64 {
            let Some(page) = sinfo::devices(port, idx) else {
                break;
            };
            let mut found = false;
            for i in 0..page.h.n.min(sinfo::DEV_RECS as u8) as usize {
                if page.rec[i].kind == 6 {
                    self.cpu_brand = page.rec[i].name;
                    found = true;
                    break;
                }
            }
            let n = page.h.n as u16;
            if found || n == 0 {
                break;
            }
            idx = idx.saturating_add(n);
            if idx >= page.h.total {
                break;
            }
        }
    }

    fn baseline(&mut self, m: sinfo::Monitor) {
        self.mem_total_kb = m.mem_total_kb;
        self.mem_used_kb = m.mem_total_kb.saturating_sub(m.mem_free_kb);
        self.cpu_count = m.cpu_count.max(1);
        self.net_speed_mbps = if m.net_speed_mbps != 0 {
            m.net_speed_mbps
        } else {
            self.net_speed_mbps
        };
        self.net_link = m.net_link;
        self.net_state = m.net_state;
        self.prev = Some(m);
    }

    fn push_sample(&mut self, mem_pct: u8) {
        let idx = self.head;
        self.cpu_hist[idx] = self.cpu.min(100) as u8;
        self.mem_hist[idx] = mem_pct.min(100);
        for i in 0..MAX_CORES {
            self.core_hist[i][idx] = self.core[i].min(100) as u8;
        }
        self.disk_r_hist[idx] = self.disk_r_kbs;
        self.disk_w_hist[idx] = self.disk_w_kbs;
        self.net_rx_hist[idx] = self.net_rx_kbs;
        self.net_tx_hist[idx] = self.net_tx_kbs;
        self.head = (idx + 1) % GRAPH_SAMPLES;
        if self.count < GRAPH_SAMPLES {
            self.count += 1;
        }
    }

    fn sample(&mut self, m: sinfo::Monitor) {
        let Some(prev) = self.prev else {
            self.baseline(m);
            return;
        };
        let dt = m.uptime.saturating_sub(prev.uptime);
        self.mem_total_kb = m.mem_total_kb;
        self.cpu_count = m.cpu_count.max(1);
        if m.net_speed_mbps != 0 {
            self.net_speed_mbps = m.net_speed_mbps;
        }
        self.net_link = m.net_link;
        self.net_state = m.net_state;
        self.mem_used_kb = m.mem_total_kb.saturating_sub(m.mem_free_kb);
        if dt == 0 {
            self.prev = Some(m);
            return;
        }
        let busy_delta = m.cpu_busy_ticks.saturating_sub(prev.cpu_busy_ticks);
        self.cpu = (busy_delta.saturating_mul(100) / dt).min(100) as u32;
        for i in 0..MAX_CORES {
            if (i as u32) < m.cpu_count.max(1) {
                let d = m.core_busy[i].saturating_sub(prev.core_busy[i]);
                self.core[i] = (d.saturating_mul(100) / dt).min(100) as u32;
            } else {
                self.core[i] = 0;
            }
        }
        self.disk_r_kbs = bytes_to_kibs(
            m.disk_read_bytes.saturating_sub(prev.disk_read_bytes),
            dt,
        );
        self.disk_w_kbs = bytes_to_kibs(
            m.disk_write_bytes.saturating_sub(prev.disk_write_bytes),
            dt,
        );
        self.net_rx_kbs = bytes_to_kibs(
            m.net_rx_bytes.saturating_sub(prev.net_rx_bytes),
            dt,
        );
        self.net_tx_kbs = bytes_to_kibs(
            m.net_tx_bytes.saturating_sub(prev.net_tx_bytes),
            dt,
        );
        let mem_pct = if m.mem_total_kb > 0 {
            (self.mem_used_kb.min(m.mem_total_kb).saturating_mul(100)
                / m.mem_total_kb) as u8
        } else {
            0
        };
        self.prev = Some(m);
        self.push_sample(mem_pct);
    }
}

fn hist_u8(hist: &[u8; GRAPH_SAMPLES], head: usize, count: usize,
           slot: usize, total: usize) -> u8 {
    if count == 0 || total == 0 || slot >= total {
        return 0;
    }
    let span = count.min(GRAPH_SAMPLES);
    let start = (head + GRAPH_SAMPLES - span) % GRAPH_SAMPLES;
    let off = if total <= 1 {
        0
    } else {
        slot * (span - 1) / (total - 1)
    };
    hist[(start + off) % GRAPH_SAMPLES]
}

fn hist_u32(hist: &[u32; GRAPH_SAMPLES], head: usize, count: usize,
            slot: usize, total: usize) -> u32 {
    if count == 0 || total == 0 || slot >= total {
        return 0;
    }
    let span = count.min(GRAPH_SAMPLES);
    let start = (head + GRAPH_SAMPLES - span) % GRAPH_SAMPLES;
    let off = if total <= 1 {
        0
    } else {
        slot * (span - 1) / (total - 1)
    };
    hist[(start + off) % GRAPH_SAMPLES]
}

/* Plot one polyline into a box using OP_LINE. `vals[0..points]` are already
 * in draw order (oldest to newest), 0..=maxv. One shape per segment. */
fn draw_series(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16,
               vals: &[i32], points: usize, maxv: i32, color: u32) {
    let n = points.min(vals.len());
    if n < 2 || cw <= 1 || ch <= 1 || maxv <= 0 {
        return;
    }
    let denom = maxv.max(1);
    let mut px = x;
    let mut py = y + ch - 1 - (vals[0].clamp(0, denom) * (ch as i32 - 1) / denom) as i16;
    for i in 1..n {
        let nx = x + (i as i32 * (cw as i32 - 1) / (n as i32 - 1)) as i16;
        let ny = y + ch - 1
            - (vals[i].clamp(0, denom) * (ch as i32 - 1) / denom) as i16;
        w.shape(wm::OP_LINE, px, py, nx - px, ny - py, color);
        px = nx;
        py = ny;
    }
}

/* ---- process tree -------------------------------------------------------- */

#[derive(Clone, Copy)]
struct Vis {
    idx: usize,
    depth: i16,
    has_child: bool,
}

fn has_child(rows: &[Row], n: usize, pid: u32) -> bool {
    (0..n).any(|j| rows[j].ppid == pid)
}

/* Depth-first expand: roots are tasks with no parent in the snapshot. */
fn build_visible(rows: &[Row], n: usize, vis: &mut [Vis]) -> usize {
    let mut count = 0usize;

    fn walk(rows: &[Row], n: usize, vis: &mut [Vis], count: &mut usize, pid: u32, depth: i16) {
        if *count >= MAX_ROWS {
            return;
        }
        for j in 0..n {
            if rows[j].ppid != pid {
                continue;
            }
            if *count >= MAX_ROWS {
                return;
            }
            let child = has_child(rows, n, rows[j].pid);
            vis[*count] = Vis { idx: j, depth, has_child: child };
            *count += 1;
            if rows[j].expanded {
                walk(rows, n, vis, count, rows[j].pid, depth + 1);
            }
        }
    }

    /* ppid == 0 is a boot task; a parent missing from the snapshot also roots. */
    for i in 0..n {
        let parent_known = (0..n).any(|j| rows[j].pid == rows[i].ppid);
        if rows[i].ppid != 0 && parent_known {
            continue;
        }
        if count >= MAX_ROWS {
            break;
        }
        let child = has_child(rows, n, rows[i].pid);
        vis[count] = Vis { idx: i, depth: 0, has_child: child };
        count += 1;
        if rows[i].expanded {
            walk(rows, n, vis, &mut count, rows[i].pid, 1);
        }
    }
    count
}

/* ---- data load ----------------------------------------------------------- */

fn load(port: u64, out: &mut [Row; MAX_ROWS]) -> (usize, u16) {
    let mut n = 0;
    let mut total = 0u16;
    let mut index = 0u16;

    while n < MAX_ROWS {
        let Some(page) = sinfo::tasks2(port, index) else {
            break;
        };
        total = page.total;
        if page.n == 0 {
            break;
        }
        for i in 0..page.n as usize {
            if n >= MAX_ROWS {
                break;
            }
            let r = &page.rec[i];
            let mut name = [0u8; NAME_MAX];
            let src = r.name();
            let nlen = src.len().min(NAME_MAX);
            name[..nlen].copy_from_slice(&src.as_bytes()[..nlen]);
            out[n] = Row {
                pid: r.pid,
                ppid: r.ppid,
                cpu_ticks: r.cpu_ticks,
                mem_pages: r.mem_pages,
                disk_kb: r.disk_kb,
                net_rx_kb: r.net_rx_kb,
                net_tx_kb: r.net_tx_kb,
                state: r.state,
                cpu_pct: 0,
                expanded: true,
                name,
            };
            n += 1;
        }
        index += page.n as u16;
        if index >= page.total {
            break;
        }
    }
    (n, total)
}

/* ---- list state ----------------------------------------------------------- */

/* The list survives a refresh by identity, not by index. Every reload rebuilds
 * `rows` in kernel order and `sort_rows` reorders it again, so an index saved
 * before either one addresses a different task afterwards: the highlight walked
 * off the selected task after a sort and "结束任务" killed whatever inherited
 * the number. Selection is therefore remembered as a PID - the one thing the
 * kernel does not reuse for a live task - and resolved after every rebuild; a
 * task that exited falls back to the clamped index. */
struct List {
    rows: [Row; MAX_ROWS],
    n: usize,
    vis: [Vis; MAX_ROWS],
    vis_n: usize,
    selected: usize,
    sel_pid: Option<u32>,
    scroll: usize,
    sort: u8,
    collapsed: [u32; COLLAPSED_MAX],
    collapsed_n: usize,
}

impl List {
    fn new() -> Self {
        List {
            rows: [Row {
                pid: 0,
                ppid: 0,
                cpu_ticks: 0,
                mem_pages: 0,
                disk_kb: 0,
                net_rx_kb: 0,
                net_tx_kb: 0,
                state: 0,
                cpu_pct: 0,
                expanded: true,
                name: [0; NAME_MAX],
            }; MAX_ROWS],
            n: 0,
            vis: [Vis { idx: 0, depth: 0, has_child: false }; MAX_ROWS],
            vis_n: 0,
            selected: 0,
            sel_pid: None,
            scroll: 0,
            /* Kernel order (ascending PID) until the user picks a column. */
            sort: 1,
            collapsed: [0; COLLAPSED_MAX],
            collapsed_n: 0,
        }
    }

    /* Everything a rebuild must redo: collapse replay, sort order, selection
     * identity, the visible tree, and the scroll bounds. */
    fn settle(&mut self) {
        apply_collapsed(&mut self.rows, self.n, &self.collapsed, self.collapsed_n);
        sort_rows(&mut self.rows, self.n, self.sort);
        if self.n == 0 {
            self.selected = 0;
        } else {
            if let Some(pid) = self.sel_pid {
                if let Some(i) = find_pid(&self.rows, self.n, pid) {
                    self.selected = i;
                }
            }
            if self.selected >= self.n {
                self.selected = self.n - 1;
            }
        }
        self.vis_n = build_visible(&self.rows, self.n, &mut self.vis);
        /* The list scrolls over the visible tree, not over every task: a
         * collapsed parent hides its children, and clamping to `n` let the view
         * start past the last visible row - a blank list with no hint that the
         * real bottom had already been reached. */
        if self.scroll + visible_rows() > self.vis_n {
            self.scroll = self.vis_n.saturating_sub(visible_rows());
        }
    }

    fn reload(&mut self, port: u64) {
        let (a, _total) = load(port, &mut self.rows);
        self.n = a;
        self.settle();
    }

    /* Sorting is a view mode, not a one-shot reorder: the next snapshot used to
     * put the kernel's order back within ~1.5 s, silently undoing the sort. */
    fn sort_by(&mut self, mode: u8) {
        self.sort = mode;
        self.settle();
    }

    fn select(&mut self, idx: usize) {
        if idx < self.n {
            self.selected = idx;
            self.sel_pid = Some(self.rows[idx].pid);
        }
    }

    fn toggle(&mut self, idx: usize) {
        if idx >= self.n || !has_child(&self.rows, self.n, self.rows[idx].pid) {
            return;
        }
        let pid = self.rows[idx].pid;
        let open = self.rows[idx].expanded;
        set_collapsed(&mut self.collapsed, &mut self.collapsed_n, pid, open);
        self.settle();
    }

    fn kill(&mut self, port: u64) {
        if self.selected >= self.n {
            return;
        }
        let pid = self.rows[self.selected].pid;
        if pid as u64 == sys::getpid() {
            return;
        }
        let _ = sinfo::kill(port, pid as u64);
        /* The task is gone, so its PID cannot be reselected: keep the slot and
         * let the reload show the list as it is now. */
        self.sel_pid = None;
        self.reload(port);
    }
}

/* ---- drawing ------------------------------------------------------------- */

fn draw_processes(w: &mut wm::Win, list: &List, accent: u32) {
    /* Toolbar: run new task (ghost) + end task (primary), right aligned. */
    ui::ghost(w, ui::px(328), ui::px(16), ui::px(92), ui::px(26), ui::l("运行新任务", "Run new task"));
    ui::button(w, ui::px(428), ui::px(16), ui::px(92), ui::px(26), ui::l("结束任务", "End task"), accent);

    /* Column headers. The active sort carries a mark, so a click on the header
       is visible in the result. */
    let hy = ui::px(44);
    w.text(ui::px(122), hy, ui::dim(),
           if list.sort == 0 { "名称 ▲" } else { "名称" });
    w.text(ui::px(280), hy, ui::dim(), "状态");
    w.text(ui::px(350), hy, ui::dim(),
           if list.sort == 2 { "CPU ▲" } else { "CPU" });
    w.text(ui::px(395), hy, ui::dim(), "内存");
    w.text(ui::px(455), hy, ui::dim(), "磁盘");
    w.text(ui::px(528), hy, ui::dim(), "网络");

    let top = list_top();
    let rh = ui::ROW_H;
    /* Only rows inside the list's visible band are painted; rows scrolled
       past the bottom edge must not leave a clipped background block behind. */
    let limit = list.vis_n.min(visible_rows());
    for v in 0..limit {
        let row_slot = list.scroll + v;
        if row_slot >= list.vis_n {
            break;
        }
        let vis_row = list.vis[row_slot];
        let r = &list.rows[vis_row.idx];
        let y = top + (v as i16) * rh;
        let sel = vis_row.idx == list.selected;

        w.fill(
            ui::px(6),
            y,
            ui::cw() - ui::px(12),
            rh - 1,
            if sel { ui::row_sel() } else { ui::row_bg() },
        );

        let indent = ui::px(24) + vis_row.depth * ui::px(16);
        if vis_row.has_child {
            let arrow = if r.expanded { "▼" } else { "▶" };
            w.text(ui::px(12), y + ui::px(5), ui::dim(), arrow);
        }
        w.text(indent, y + ui::px(5), state_color(r.state), r.name());

        w.text(ui::px(280), y + ui::px(5), state_color(r.state), state_name(r.state));

        let mut b = [0u8; 12];
        let mut buf = ui::Buf::new();
        buf.num(r.cpu_pct).s("%");
        w.text(ui::px(376), y + ui::px(5), ui::text(), buf.str());

        let mem_kb = r.mem_pages * 4;
        let s = ui::fmt_u32(mem_kb, &mut b);
        let mut buf = ui::Buf::new();
        buf.s(s).s(" KB");
        w.text(ui::px(395), y + ui::px(5), ui::text(), buf.str());

        let mut buf = ui::Buf::new();
        buf.num(r.disk_kb).s(" KB");
        w.text(ui::px(455), y + ui::px(5), ui::text(), buf.str());

        let net_total = r.net_rx_kb + r.net_tx_kb;
        let mut buf = ui::Buf::new();
        buf.num(net_total).s(" KB");
        w.text(ui::px(528), y + ui::px(5), ui::text(), buf.str());
    }
}

fn draw_performance(w: &mut wm::Win, p: &PerfState, accent: u32) {
    let x0 = ui::px(122);
    let top = ui::px(36);
    let gap = ui::px(8);
    let total_w = (ui::cw() - x0 - ui::px(10)).max(ui::px(120));
    let col_w = (total_w - gap) / 2;
    let row_h = ((ui::ch() - top - gap - ui::px(8)) / 2).max(ui::px(120));

    let mut cb = ui::Buf::new();
    cb.s("CPU: ");
    if cstr(&p.cpu_brand).is_empty() {
        cb.s("未识别");
    } else {
        cb.s(cstr(&p.cpu_brand));
    }
    cb.s(" · ").num(p.cpu_count.max(1)).s(" 核");
    w.text(x0, ui::px(6), ui::text(), ui::fit(cb.str(), total_w));

    let mut hb = ui::Buf::new();
    hb.s("GPU: ");
    if cstr(&p.gpu).is_empty() {
        hb.s("未检测到");
    } else {
        hb.s(cstr(&p.gpu));
    }
    hb.s(" · 显示 ");
    if p.disp_w > 0 && p.disp_h > 0 {
        hb.num(p.disp_w).s("x").num(p.disp_h);
    } else {
        hb.s("未知");
    }
    hb.s(" · 网卡: ");
    if cstr(&p.net_model).is_empty() {
        hb.s("未检测到");
    } else {
        hb.s(cstr(&p.net_model));
    }
    if p.net_speed_mbps > 0 {
        hb.s(" ").num(p.net_speed_mbps).s("M");
    }
    w.text(x0, ui::px(20), ui::dim(), ui::fit(hb.str(), total_w));

    let mx = x0 + col_w + gap;
    let by = top + row_h + gap;

    draw_cpu_panel(w, x0, top, col_w, row_h, p, accent);
    draw_mem_panel(w, mx, top, col_w, row_h, p, accent);
    draw_disk_panel(w, x0, by, col_w, row_h, p, accent);
    draw_net_panel(w, mx, by, col_w, row_h, p, accent);
}

fn panel_box(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16) {
    w.round_fill(x, y, cw, ch, 8, ui::card_bg());
    w.round_frame(x, y, cw, ch, 8, ui::line());
}

fn draw_cpu_panel(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16,
                  p: &PerfState, accent: u32) {
    panel_box(w, x, y, cw, ch);
    w.text(x + ui::px(12), y + ui::px(10), ui::text(), "CPU 使用率");
    let mut b = ui::Buf::new();
    b.num(p.cpu).s("%");
    w.text(x + cw - ui::px(50), y + ui::px(10), accent, b.str());

    let mut sb = ui::Buf::new();
    sb.num(p.cpu_count.max(1)).s(" 核");
    if p.cpu_count > MAX_CORES as u32 {
        sb.s(" · 显示前 4 核");
    }
    sb.s(" · 最近 60 秒");
    w.text(x + ui::px(12), y + ui::px(28), ui::dim(), ui::fit(sb.str(), cw - ui::px(24)));

    let gx = x + ui::px(12);
    let gw = cw - ui::px(24);
    let gy = y + ui::px(46);
    let gh = ui::px(72);
    w.shape(wm::OP_HLINE, gx, gy + gh / 2, gw, 1, ui::line());
    w.shape(wm::OP_HLINE, gx, gy + gh - 1, gw, 1, ui::line());
    let mut vals = [0i32; CHART_POINTS];
    let points = p.count.min(CHART_POINTS);
    for i in 0..points {
        vals[i] = hist_u8(&p.cpu_hist, p.head, p.count, i, points) as i32;
    }
    draw_series(w, gx, gy, gw, gh, &vals, points, 100, accent);

    let ncores = (p.cpu_count.max(1) as usize).min(MAX_CORES);
    let core_colors = [accent, ui::good(), ui::warn(), ui::danger()];
    let cgap = ui::px(6);
    let mw = ((gw - cgap * (ncores as i16 - 1)) / ncores as i16).max(ui::px(16));
    let my = y + ui::px(140);
    let mh = ui::px(38);
    let cpoints = p.count.min(CORE_CHART_POINTS);
    for i in 0..ncores {
        let cx = gx + i as i16 * (mw + cgap);
        let mut cb = ui::Buf::new();
        cb.s("C").num(i as u32).s(" ").num(p.core[i]).s("%");
        w.text(cx, y + ui::px(122), core_colors[i], ui::fit(cb.str(), mw));
        w.shape(wm::OP_HLINE, cx, my + mh - 1, mw, 1, ui::line());
        let mut cv = [0i32; CORE_CHART_POINTS];
        for k in 0..cpoints {
            cv[k] = hist_u8(&p.core_hist[i], p.head, p.count, k, cpoints) as i32;
        }
        draw_series(w, cx, my, mw, mh, &cv, cpoints, 100, core_colors[i]);
    }
}

fn draw_mem_panel(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16,
                  p: &PerfState, accent: u32) {
    panel_box(w, x, y, cw, ch);
    w.text(x + ui::px(12), y + ui::px(10), ui::text(), "内存");
    let used_mb = p.mem_used_kb / 1024;
    let total_mb = p.mem_total_kb / 1024;
    let pct = if p.mem_total_kb > 0 {
        (p.mem_used_kb.min(p.mem_total_kb).saturating_mul(100) / p.mem_total_kb) as u32
    } else {
        0
    };
    let mut pb = ui::Buf::new();
    pb.num(pct).s("%");
    w.text(x + cw - ui::px(50), y + ui::px(10), accent, pb.str());

    let mut b = ui::Buf::new();
    b.s("已用 ").num(used_mb.min(u32::MAX as u64) as u32)
        .s(" MB / ").num(total_mb.min(u32::MAX as u64) as u32).s(" MB");
    w.text(x + ui::px(12), y + ui::px(28), ui::text(), ui::fit(b.str(), cw - ui::px(24)));
    let free_mb = total_mb.saturating_sub(used_mb);
    let mut b2 = ui::Buf::new();
    b2.s("空闲 ").num(free_mb.min(u32::MAX as u64) as u32).s(" MB");
    w.text(x + ui::px(12), y + ui::px(44), ui::dim(), ui::fit(b2.str(), cw - ui::px(24)));

    let gx = x + ui::px(12);
    let gw = cw - ui::px(24);
    let gy = y + ui::px(66);
    let gh = ch - ui::px(66) - ui::px(14);
    w.shape(wm::OP_HLINE, gx, gy + gh / 2, gw, 1, ui::line());
    w.shape(wm::OP_HLINE, gx, gy + gh - 1, gw, 1, ui::line());
    let mut vals = [0i32; CHART_POINTS];
    let points = p.count.min(CHART_POINTS);
    for i in 0..points {
        vals[i] = hist_u8(&p.mem_hist, p.head, p.count, i, points) as i32;
    }
    draw_series(w, gx, gy, gw, gh, &vals, points, 100, accent);
}

fn draw_rate_panel(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16,
                   title: &str, left_label: &str, left_kbs: u32, left_hist: &[u32; GRAPH_SAMPLES],
                   right_label: &str, right_kbs: u32, right_hist: &[u32; GRAPH_SAMPLES],
                   p: &PerfState, accent: u32, secondary: u32) {
    panel_box(w, x, y, cw, ch);
    w.text(x + ui::px(12), y + ui::px(10), ui::text(), title);

    let half = (cw - ui::px(24)) / 2;
    let mut lb = ui::Buf::new();
    lb.s(left_label).s(" ").num(left_kbs).s(" KB/s");
    w.text(x + ui::px(12), y + ui::px(28), accent, ui::fit(lb.str(), half));
    let mut rb = ui::Buf::new();
    rb.s(right_label).s(" ").num(right_kbs).s(" KB/s");
    w.text(x + ui::px(16) + half, y + ui::px(28), secondary, ui::fit(rb.str(), half));

    let points = p.count.min(CHART_POINTS);
    let mut lv = [0i32; CHART_POINTS];
    let mut rv = [0i32; CHART_POINTS];
    let mut peak = 0u32;
    for i in 0..points {
        let l = hist_u32(left_hist, p.head, p.count, i, points);
        let r = hist_u32(right_hist, p.head, p.count, i, points);
        lv[i] = l.min(i32::MAX as u32) as i32;
        rv[i] = r.min(i32::MAX as u32) as i32;
        peak = peak.max(l).max(r);
    }
    let mut pb = ui::Buf::new();
    pb.s("峰值 ").num(peak).s(" KB/s · 最近 60 秒");
    w.text(x + ui::px(12), y + ui::px(44), ui::dim(), ui::fit(pb.str(), cw - ui::px(24)));

    let gx = x + ui::px(12);
    let gw = cw - ui::px(24);
    let gy = y + ui::px(66);
    let gh = ch - ui::px(66) - ui::px(14);
    w.shape(wm::OP_HLINE, gx, gy + gh / 2, gw, 1, ui::line());
    w.shape(wm::OP_HLINE, gx, gy + gh - 1, gw, 1, ui::line());
    let scale = peak.max(1).min(i32::MAX as u32) as i32;
    draw_series(w, gx, gy, gw, gh, &lv, points, scale, accent);
    draw_series(w, gx, gy, gw, gh, &rv, points, scale, secondary);
}

fn draw_disk_panel(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16,
                   p: &PerfState, accent: u32) {
    draw_rate_panel(w, x, y, cw, ch, "磁盘吞吐", "读", p.disk_r_kbs, &p.disk_r_hist,
                    "写", p.disk_w_kbs, &p.disk_w_hist, p, accent, ui::warn());
}

fn draw_net_panel(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16,
                  p: &PerfState, accent: u32) {
    draw_rate_panel(w, x, y, cw, ch, "网络吞吐", "↓", p.net_rx_kbs, &p.net_rx_hist,
                    "↑", p.net_tx_kbs, &p.net_tx_hist, p, accent, ui::warn());
}

/* ---- run-new-task dialog -------------------------------------------------- */

fn draw_dialog(w: &mut wm::Win, cmd: &[u8], cmd_len: usize) {
    let cw = ui::cw();
    let ch = ui::ch();
    w.fill(0, 0, cw, ch, ui::dim());
    /* Dim overlay: reuse the line colour at a low contrast is not available as
     * an alpha fill, so a translucent-looking neutral is drawn over the list. */
    let dx = cw / 2 - ui::px(150);
    let dy = ch / 2 - ui::px(70);
    let dw = ui::px(300);
    let dh = ui::px(140);
    w.round_fill(dx, dy, dw, dh, 10, ui::bg());
    w.round_frame(dx, dy, dw, dh, 10, ui::line());
    w.text(dx + ui::px(14), dy + ui::px(12), ui::text(), "运行新任务");

    let ix = dx + ui::px(14);
    let iy = dy + ui::px(42);
    let iw = dw - ui::px(28);
    w.round_frame(ix, iy, iw, ui::px(28), 6, ui::line());
    let shown = core::str::from_utf8(&cmd[..cmd_len]).unwrap_or("");
    if shown.is_empty() {
        w.text(ix + ui::px(8), iy + ui::px(7), ui::dim(), "输入程序名称…");
    } else {
        w.text(ix + ui::px(8), iy + ui::px(7), ui::text(), shown);
    }

    ui::ghost(w, dx + dw - ui::px(118), dy + dh - ui::px(38), ui::px(46), ui::px(26), "取消");
    ui::button(w, dx + dw - ui::px(64), dy + dh - ui::px(38), ui::px(46), ui::px(26), "确定", ui::accent());
}

fn render(
    win: &mut wm::Win,
    list: &List,
    tab: u8,
    perf: &PerfState,
    dlg_open: bool,
    cmd: &[u8],
    cmd_len: usize,
    menu: &mut ui::Menu,
    accent: u32,
) {
    win.clear();
    win.fill(0, 0, ui::px(110), ui::ch(), ui::card_bg());
    win.fill(ui::px(110), 0, ui::cw() - ui::px(110), ui::ch(), ui::bg());
    ui::nav(win, ui::px(6), nav_y(0), ui::px(98), ui::l("进程", "Processes"), tab == 0);
    ui::nav(win, ui::px(6), nav_y(1), ui::px(98), ui::l("性能", "Performance"), tab == 1);

    if tab == 0 {
        draw_processes(win, list, accent);
    } else {
        draw_performance(win, perf, accent);
    }
    if dlg_open {
        draw_dialog(win, cmd, cmd_len);
    }
    menu.draw(win);
    win.invalidate();
}

fn encode_utf8(cp: u32, out: &mut [u8]) -> usize {
    if cp < 0x80 {
        out[0] = cp as u8;
        1
    } else if cp < 0x800 {
        out[0] = (0xC0 | (cp >> 6)) as u8;
        out[1] = (0x80 | (cp & 0x3F)) as u8;
        2
    } else {
        out[0] = (0xE0 | (cp >> 12)) as u8;
        out[1] = (0x80 | ((cp >> 6) & 0x3F)) as u8;
        out[2] = (0x80 | (cp & 0x3F)) as u8;
        3
    }
}

/* ---- context menu --------------------------------------------------------- */

fn taskman_menu(menu: &mut ui::Menu, x: i32, y: i32, list: &List) -> usize {
    let self_pid = sys::getpid();
    let top = list_top() as i32;
    let on_row = y >= top && y < top + visible_rows() as i32 * ui::ROW_H as i32;
    let slot = if on_row { list.scroll + scroll_row(y) } else { usize::MAX };
    let hit = if slot < list.vis_n { list.vis[slot].idx } else { usize::MAX };

    if on_row && hit < list.n {
        let kill_flags = if list.rows[hit].pid as u64 == self_pid { ui::MENU_DISABLED } else { ui::MENU_DANGER };
        menu.set(&[
            ui::MenuItem::new(ui::l("结束任务", "End task"), 1, kill_flags),
            ui::MenuItem::new(ui::l("属性", "Properties"), 6, 0),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 3, 0),
        ]);
    } else if y >= ui::px(44) as i32 && y < ui::px(64) as i32 {
        menu.set(&[
            ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 3, 0),
            ui::MenuItem::new(ui::l("按 PID 排序", "Sort by PID"), 4, 0),
            ui::MenuItem::new(ui::l("按 CPU 排序", "Sort by CPU"), 5, 0),
        ]);
    } else {
        menu.set(&[
            ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 3, 0),
            ui::MenuItem::new(ui::l("性能", "Performance"), 7, 0),
        ]);
    }
    menu.open(x, y, ui::cw(), ui::ch());
    hit
}

/* Resolve a client y to a visible-tree slot index (menu hit path). */
fn scroll_row(y: i32) -> usize {
    let top = list_top() as i32;
    if y < top {
        0
    } else {
        ((y - top) / ui::ROW_H as i32) as usize
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] taskman up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else {
        sys::exit(1);
    };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else {
        sys::exit(2);
    };
    let (wx, wy, cw, ch) = ui::window_size(sys_port, 640, 430);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H, "任务管理器")
    else {
        sys::exit(3);
    };
    ui::set_layout(cw, ch, 640, 430);
    ui::init(sys_port);
    let accent = ui::accent();

    let mut list = List::new();
    list.reload(sys_port);
    let mut previous = list.rows;
    let mut perf = PerfState::new();
    perf.load_devices(sys_port);
    if let Some(m) = sinfo::monitor(sys_port) {
        perf.baseline(m);
    }
    let mut tab = 0u8;
    let mut menu = ui::Menu::new();

    /* Run-new-task dialog state. */
    let mut dlg_open = false;
    let mut cmd = [0u8; CMD_MAX];
    let mut cmd_len = 0usize;

    let mut idle = 0u32;
    let mut redraw = false;

    render(
        &mut win, &list, tab, &perf, dlg_open, &cmd, cmd_len, &mut menu, accent,
    );

    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    menu.motion(m.x, m.y);
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    let hit = taskman_menu(&mut menu, m.x, m.y, &list);
                    if hit < list.n {
                        list.select(hit);
                    }
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        match action {
                            1 => list.kill(sys_port),
                            3 => list.sort_by(0),
                            4 => list.sort_by(1),
                            5 => list.sort_by(2),
                            6 => {}
                            7 => tab = 1,
                            _ => {}
                        }
                    } else {
                        menu.close();
                    }
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if !menu.is_open() && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    let hit = taskman_menu(&mut menu, m.x, m.y, &list);
                    if hit < list.n {
                        list.select(hit);
                    }
                    redraw = true;
                }

                /* Dialog takes over the mouse while open. */
                wm::Ev::Mouse(m)
                    if dlg_open && m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let cw = ui::cw() as i32;
                    let ch = ui::ch() as i32;
                    let dx = cw / 2 - ui::px(150) as i32;
                    let dy = ch / 2 - ui::px(70) as i32;
                    let dw = ui::px(300) as i32;
                    let dh = ui::px(140) as i32;
                    /* Cancel button. */
                    if m.x >= dx + dw - ui::px(118) as i32 && m.x < dx + dw - ui::px(72) as i32
                        && m.y >= dy + dh - ui::px(38) as i32 && m.y < dy + dh - ui::px(12) as i32
                    {
                        dlg_open = false;
                        cmd_len = 0;
                        cmd = [0u8; CMD_MAX];
                    }
                    /* OK button: launch by name. */
                    else if m.x >= dx + dw - ui::px(64) as i32 && m.x < dx + dw - ui::px(18) as i32
                        && m.y >= dy + dh - ui::px(38) as i32 && m.y < dy + dh - ui::px(12) as i32
                    {
                        if cmd_len > 0 {
                            let name = core::str::from_utf8(&cmd[..cmd_len]).unwrap_or("");
                            let _ = sinfo::spawn_name(sys_port, name);
                        }
                        dlg_open = false;
                        cmd_len = 0;
                        cmd = [0u8; CMD_MAX];
                    }
                    redraw = true;
                }

                wm::Ev::Key(key, _) if dlg_open => {
                    if key == wm::KEY_ESC {
                        dlg_open = false;
                        cmd_len = 0;
                        cmd = [0u8; CMD_MAX];
                    } else if key == wm::KEY_ENTER {
                        if cmd_len > 0 {
                            let name = core::str::from_utf8(&cmd[..cmd_len]).unwrap_or("");
                            let _ = sinfo::spawn_name(sys_port, name);
                        }
                        dlg_open = false;
                        cmd_len = 0;
                        cmd = [0u8; CMD_MAX];
                    } else if key == wm::KEY_BACK {
                        if cmd_len > 0 {
                            cmd_len -= 1;
                            cmd[cmd_len] = 0;
                        }
                    } else if key < wm::KEY_BASE && cmd_len < CMD_MAX {
                        let cp = key;
                        let mut tmp = [0u8; 4];
                        let n = encode_utf8(cp, &mut tmp);
                        if cmd_len + n <= CMD_MAX {
                            cmd[cmd_len..cmd_len + n].copy_from_slice(&tmp[..n]);
                            cmd_len += n;
                        }
                    }
                    redraw = true;
                }

                /* Wheel scroll over the process list. */
                wm::Ev::Mouse(m)
                    if !dlg_open && m.kind == wm::MOUSE_WHEEL && tab == 0 =>
                {
                    if m.wheel > 0 {
                        list.scroll = list.scroll.saturating_sub(1);
                    } else if m.wheel < 0 && list.scroll + visible_rows() < list.vis_n {
                        list.scroll += 1;
                    }
                    redraw = true;
                }

                wm::Ev::Mouse(m)
                    if !dlg_open && !menu.is_open() && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    /* Rail tabs. Only the strip above the table belongs to
                       the rail: the old test claimed every click with
                       x < nav width, so the first 110 design px of a process
                       row - the expand arrow included - never reached the
                       list and the arrow could not collapse anything. */
                    let on_rail = m.x < ui::px(110) as i32
                        && m.y >= nav_y(0) as i32
                        && m.y < list_top() as i32;
                    if on_rail {
                        tab = if m.y >= nav_y(1) as i32 { 1 } else { 0 };
                        redraw = true;
                    } else if tab == 0 && m.y >= ui::px(44) as i32 && m.y < list_top() as i32 {
                        /* Column headers sort. The context menu was the only
                           way in, and a header that names a column should
                           behave like one. */
                        list.sort_by(header_sort(m.x));
                        redraw = true;
                    } else if tab == 0 && m.y >= list_top() as i32 && m.y < list_top() as i32 + list_h() as i32 {
                        let slot = list.scroll + scroll_row(m.y);
                        if slot < list.vis_n {
                            let vis_row = list.vis[slot];
                            let arrow_x = ui::px(12) as i32;
                            if vis_row.has_child && m.x >= arrow_x && m.x < arrow_x + ui::px(16) as i32 {
                                list.toggle(vis_row.idx);
                            } else {
                                list.select(vis_row.idx);
                            }
                        }
                        redraw = true;
                    } else if tab == 0 && m.y >= ui::px(16) as i32 && m.y < ui::px(42) as i32 {
                        /* Toolbar buttons. */
                        if m.x >= ui::px(328) as i32 && m.x < ui::px(420) as i32 {
                            dlg_open = true;
                            cmd_len = 0;
                            cmd = [0u8; CMD_MAX];
                        } else if m.x >= ui::px(428) as i32 && m.x < ui::px(520) as i32 {
                            list.kill(sys_port);
                        }
                        redraw = true;
                    }
                }
                /* The WM reports the client area after a maximize or a
                   restore. Adopting it re-scales the layout; the list has to
                   re-clamp its scroll against the new number of visible rows,
                   or a value that was legal in the old geometry scrolls past
                   the last row. */
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        list.settle();
                        redraw = true;
                    }
                }
                _ => {}
            }
        }

        idle += 1;
        if idle >= SAMPLE_LOOPS {
            idle = 0;
            let old = previous;
            list.reload(sys_port);
            let now = sinfo::monitor(sys_port);
            let dt = match (perf.prev, now) {
                (Some(prev), Some(cur)) => cur.uptime.saturating_sub(prev.uptime),
                _ => 0,
            };
            for i in 0..list.n {
                list.rows[i].cpu_pct = per_row_cpu(&list.rows[i], &old, dt);
            }
            if let Some(m) = now {
                perf.sample(m);
            }
            previous = list.rows;
            redraw = true;
        }
        if ui::poll(sys_port) {
            redraw = true;
        }
        if redraw {
            render(
                &mut win, &list, tab, &perf, dlg_open, &cmd, cmd_len, &mut menu, accent,
            );
            redraw = false;
        }
        sys::sleep_ticks(1);
    }
}
