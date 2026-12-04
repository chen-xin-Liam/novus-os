//! Novus OS - task manager.

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const MAX_ROWS: usize = 64;
const VISIBLE_ROWS: usize = 11;
const GRAPH_SAMPLES: usize = 60;

/// One task row, measured from the top of the client area.
fn row_y(i: i16) -> i16 { ui::px(108) + i * ui::px(ui::ROW_H) }
/// The button band below the task list.
fn toolbar_y() -> i16 { ui::px(370) }

#[derive(Clone, Copy)]
struct Row {
    pid: u64,
    ticks: u32,
    state: u8,
    slice: u8,
    name: [u8; 14],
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
                2 => rows[i].ticks < rows[i + 1].ticks,
                _ => rows[i].name() > rows[i + 1].name(),
            };
            if swap {
                rows.swap(i, i + 1);
            }
        }
    }
}

fn sample_cpu(rows: &[Row; MAX_ROWS], n: usize, previous: &[Row; MAX_ROWS], elapsed_ticks: u64) -> u32 {
    if elapsed_ticks == 0 {
        return 0;
    }
    let mut active_delta = 0u64;
    for i in 0..n {
        let mut old_ticks = None;
        for old in previous {
            if old.pid == rows[i].pid {
                old_ticks = Some(old.ticks);
                break;
            }
        }
        let Some(old_ticks) = old_ticks else { continue };
        let delta = rows[i].ticks.wrapping_sub(old_ticks) as u64;
        if rows[i].name() != "idle" {
            active_delta += delta;
        }
    }
    ((active_delta.saturating_mul(100) / elapsed_ticks).min(100)) as u32
}

/* CPU usage is derived from per-task tick deltas between snapshots rather
 * than a hardware counter. Matching by PID avoids attributing a recycled
 * scheduler slot to the task that occupied it in the previous sample. */
fn draw_processes(
    w: &mut wm::Win,
    rows: &[Row; MAX_ROWS],
    n: usize,
    page: usize,
    selected: usize,
    cpu: u32,
    total: u16,
    accent: u32,
    message: &str,
) {
    w.text(ui::px(12), ui::px(89), ui::dim(), "名称");
    w.text(ui::px(216), ui::px(89), ui::dim(), "状态      PID       CPU ticks    时间片");
    let start = page * VISIBLE_ROWS;
    let end = (start + VISIBLE_ROWS).min(n);
    for i in start..end {
        let r = &rows[i];
        let y = row_y((i - start) as i16);
        let mut b = [0u8; 12];
        let mut details = ui::Buf::new();
        w.fill(ui::px(6), y, ui::cw() - ui::px(12), ui::px(ui::ROW_H) - 1,
               if i == selected { ui::row_sel() } else { ui::row_bg() });
        w.text(ui::px(14), y + ui::px(5), state_color(r.state), r.name());
        details.s(state_name(r.state)).s("  #").s(ui::fmt_u32(r.pid as u32, &mut b))
            .s("  ").s(ui::fmt_u32(r.ticks, &mut b)).s(" ticks  ").s(ui::fmt_u32(r.slice as u32, &mut b));
        w.text(ui::px(216), y + ui::px(5), state_color(r.state), details.str());
    }
    if n == 0 {
        w.text(ui::px(14), ui::px(116), ui::dim(), "当前没有可显示的任务");
    }
    ui::button(w, ui::px(10), toolbar_y(), ui::px(92), ui::px(26), "结束任务", accent);
    ui::button(w, ui::px(110), toolbar_y(), ui::px(74), ui::px(26), "刷新", accent);
    ui::button(w, ui::cw() - ui::px(166), toolbar_y(), ui::px(66), ui::px(26), "上页", accent);
    ui::button(w, ui::cw() - ui::px(92), toolbar_y(), ui::px(66), ui::px(26), "下页", accent);
    w.text(ui::px(10), ui::px(405), ui::dim(), message);
    let mut status = ui::Buf::new();
    status.s("进程: ").num(n as u32).s(" / ").num(total as u32).s("    CPU: ").num(cpu).s("%");
    /* Anchored to the right edge like the page buttons above it: a bare 390
     * is a 640-wide design constant, so on a 1024-wide window it landed under
     * the left-hand message instead of opposite it. */
    w.text(ui::cw() - ui::px(250), ui::px(405), ui::dim(), status.str());
}

fn draw_performance(w: &mut wm::Win, history: &[u8; GRAPH_SAMPLES], count: usize, head: usize, cpu: u32, tasks: usize, total: u16, accent: u32) {
    w.text(18, ui::px(92), ui::text(), "CPU 使用率");
    /* The graph sits between the caption above it and the readout below,
     * so its box has to be scaled like both of them: at 1.56x the bare
     * y=112 put the top of the panel above the caption at px(92)=144 and
     * the fixed 230 height left the bottom two thirds of the page empty. */
    let x = ui::px(130);
    let y = ui::px(112);
    let width = ui::cw() - ui::px(154);
    let height = ui::px(230);
    w.fill(x, y, width, height, ui::row_bg());
    for i in 0..=4 {
        let gy = y + (height - 1) * i / 4;
        w.shape(wm::OP_HLINE, x, gy, width, 1, ui::line());
    }
    let visible = count.min(27);
    for i in 0..visible {
        let sample_offset = if visible <= 1 { 0 } else {
            i * count.min(GRAPH_SAMPLES).saturating_sub(1) / (visible - 1)
        };
        let index = (head + GRAPH_SAMPLES - count.min(GRAPH_SAMPLES) + sample_offset) % GRAPH_SAMPLES;
        let value = history[index] as i16;
        let bar_h = (height - ui::px(10)) * value / 100;
        let bx = x + ui::px(4) + i as i16 * (width - ui::px(8)) / visible.max(1) as i16;
        w.fill(bx, y + height - ui::px(5) - bar_h, ui::px(4), bar_h.max(1), accent);
    }
    let mut line = ui::Buf::new();
    line.s("当前 ").num(cpu).s("%     历史采样");
    w.text(18, ui::px(365), ui::text(), line.str());
    w.text(18, ui::px(396), ui::dim(), "CPU 占用按采样周期内非 idle 任务 tick 计算");
    let mut status = ui::Buf::new();
    status.s("进程: ").num(tasks as u32).s(" / ").num(total as u32).s("    CPU: ").num(cpu).s("%");
    w.text(ui::cw() - ui::px(250), ui::px(405), ui::dim(), status.str());
}

fn draw(
    w: &mut wm::Win,
    rows: &[Row; MAX_ROWS],
    n: usize,
    total: u16,
    page: usize,
    selected: usize,
    tab: u8,
    cpu: u32,
    history: &[u8; GRAPH_SAMPLES],
    history_count: usize,
    history_head: usize,
    accent: u32,
    message: &str,
    menu: &ui::Menu,
) {
    w.clear();
    ui::shell(w, ui::cw(), ui::ch(), "任务管理器", accent);
    w.text(10, ui::px(38), ui::dim(), "文件    选项    查看");
    w.fill(0, ui::px(60), ui::cw(), ui::px(26), ui::card_bg());
    w.fill(if tab == 0 { 10 } else { 104 }, ui::px(84), 82, 2, accent);
    w.text(18, ui::px(69), if tab == 0 { ui::text() } else { ui::dim() }, "进程");
    w.text(112, ui::px(69), if tab == 1 { ui::text() } else { ui::dim() }, "性能");
    if tab == 0 {
        draw_processes(w, rows, n, page, selected, cpu, total, accent, message);
    } else {
        draw_performance(w, history, history_count, history_head, cpu, n, total, accent);
    }
    menu.draw(w);
    w.invalidate();
}

/* Task records arrive three at a time because each response must fit the
 * bounded IPC payload. The total comes from the service; the returned count
 * controls advancement so this snapshot follows the exact paging contract. */
fn load(port: u64, out: &mut [Row; MAX_ROWS]) -> (usize, u16) {
    let mut n = 0;
    let mut total = 0u16;
    let mut index = 0u16;

    while n < MAX_ROWS {
        let Some(page) = sinfo::tasks(port, index) else {
            break;
        };
        total = page.h.total;
        if page.h.n == 0 {
            break;
        }
        for i in 0..page.h.n as usize {
            if n < MAX_ROWS {
                out[n] = Row {
                    pid: page.rec[i].pid,
                    ticks: page.rec[i].ticks,
                    state: page.rec[i].state,
                    slice: page.rec[i].slice,
                    name: page.rec[i].name,
                };
                n += 1;
            }
        }
        index += page.h.n as u16;
        if index >= page.h.total {
            break;
        }
    }
    (n, total)
}

fn kill_selected(
    sys_port: u64,
    rows: &mut [Row; MAX_ROWS],
    n: &mut usize,
    total: &mut u16,
    selected: &mut usize,
    page: &mut usize,
    message: &mut &'static str,
) {
    if *selected >= *n || rows[*selected].pid == sys::getpid() {
        *message = "不能结束任务管理器自身";
        return;
    }
    match sinfo::kill(sys_port, rows[*selected].pid) {
        Some(0) => *message = "任务已结束",
        Some(-2) => *message = "系统任务受保护，无法结束",
        Some(-3) => *message = "任务正在退出",
        _ => *message = "结束失败：任务不存在或权限不足",
    }
    let (a, b) = load(sys_port, rows);
    *n = a;
    *total = b;
    if *selected >= *n && *n > 0 {
        *selected = *n - 1;
    }
    *page = *selected / VISIBLE_ROWS;
}

fn taskman_menu(
    menu: &mut ui::Menu,
    x: i32,
    y: i32,
    rows: &[Row; MAX_ROWS],
    n: usize,
    selected: usize,
    page: usize,
) -> usize {
    let self_pid = sys::getpid();
    let top = row_y(0) as i32;
    let on_row = y >= top && y < top + VISIBLE_ROWS as i32 * ui::px(ui::ROW_H) as i32;
    let row_index = if on_row {
        page * VISIBLE_ROWS + (y - top) as usize / ui::px(ui::ROW_H) as usize
    } else {
        usize::MAX
    };

    if on_row && row_index < n {
        let kill_flags = if rows[row_index].pid == self_pid { ui::MENU_DISABLED } else { ui::MENU_DANGER };
        menu.set(&[
            ui::MenuItem::new(ui::l("结束任务", "End task"), 1, kill_flags),
            ui::MenuItem::new(ui::l("属性", "Properties"), 6, 0),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new(ui::l("刷新", "Refresh"), 2, 0),
            ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 3, 0),
        ]);
    } else if y >= ui::px(88) as i32 && y < ui::px(108) as i32 {
        menu.set(&[
            ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 3, 0),
            ui::MenuItem::new(ui::l("按 PID 排序", "Sort by PID"), 4, 0),
            ui::MenuItem::new(ui::l("按 CPU 排序", "Sort by CPU"), 5, 0),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new(ui::l("刷新", "Refresh"), 2, 0),
        ]);
    } else {
        menu.set(&[
            ui::MenuItem::new(ui::l("刷新", "Refresh"), 2, 0),
            ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 3, 0),
            ui::MenuItem::new(ui::l("性能", "Performance"), 7, 0),
        ]);
    }
    let _ = selected;
    menu.open(x, y, ui::cw(), ui::ch());
    if row_index < n { row_index } else { usize::MAX }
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
    let mut accent = ui::accent();
    let mut rows = [Row {
        pid: 0,
        ticks: 0,
        state: 0,
        slice: 0,
        name: [0; 14],
    }; MAX_ROWS];
    let (mut n, mut total) = load(sys_port, &mut rows);
    let mut previous = rows;
    let mut previous_uptime = sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(0);
    let mut cpu = 0u32;
    let mut history = [0u8; GRAPH_SAMPLES];
    let mut history_count = 0usize;
    let mut history_head = 0usize;
    let mut selected = 0usize;
    let mut page = 0usize;
    let mut tab = 0u8;
    let mut message = "选择一个进程以结束任务";
    let mut menu = ui::Menu::new();
    draw(&mut win, &rows, n, total, page, selected, tab, cpu, &history, history_count, history_head, accent, message, &menu);

    let mut idle = 0u32;
    let mut redraw = false;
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
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    let hit = taskman_menu(&mut menu, m.x, m.y, &rows, n, selected, page);
                    if hit < n {
                        selected = hit;
                    }
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        match action {
                            1 => kill_selected(sys_port, &mut rows, &mut n, &mut total,
                                               &mut selected, &mut page, &mut message),
                            2 => {
                                let (a, b) = load(sys_port, &mut rows);
                                n = a;
                                total = b;
                            }
                            3 => sort_rows(&mut rows, n, 0),
                            4 => sort_rows(&mut rows, n, 1),
                            5 => sort_rows(&mut rows, n, 2),
                            6 => message = "进程属性：选中项已在列表中标记",
                            7 => tab = 1,
                            _ => {}
                        }
                    } else {
                        menu.close();
                    }
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    let hit = taskman_menu(&mut menu, m.x, m.y, &rows, n, selected, page);
                    if hit < n {
                        selected = hit;
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, _)
                    if k == wm::KEY_ESC && menu.is_open() =>
                {
                    menu.close();
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if !menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    redraw = true;
                    if m.y >= ui::px(60) as i32 && m.y < ui::px(86) as i32 {
                        /* The labels sit at their design x (18 / 112) and only
                         * their baseline is scaled, so the split is the design
                         * midpoint too - scaling x here would push the right
                         * half of the "性能" label back onto "进程". */
                        tab = if m.x < 100 { 0 } else { 1 };
                    } else if tab == 0 && m.y >= row_y(0) as i32
                        && m.y < row_y(VISIBLE_ROWS as i16) as i32 {
                        let row = page * VISIBLE_ROWS
                            + (m.y as usize - row_y(0) as usize)
                                / ui::px(ui::ROW_H) as usize;
                        if row < n {
                            selected = row;
                        }
                    } else if tab == 0 && m.y >= toolbar_y() as i32
                        && m.y < (toolbar_y() + ui::px(30)) as i32 && m.x < ui::px(104) as i32 {
                        kill_selected(sys_port, &mut rows, &mut n, &mut total,
                                      &mut selected, &mut page, &mut message);
                    } else if tab == 0 && m.y >= toolbar_y() as i32
                        && m.y < (toolbar_y() + ui::px(30)) as i32 && m.x < ui::px(194) as i32 {
                        let (a, b) = load(sys_port, &mut rows);
                        n = a;
                        total = b;
                    } else if tab == 0 && m.y >= ui::px(88) as i32 && m.y < ui::px(108) as i32 {
                        let mode = if m.x < ui::px(210) as i32 { 0 } else if m.x < ui::px(350) as i32 { 1 } else { 2 };
                        sort_rows(&mut rows, n, mode);
                    } else if tab == 0 && m.y >= toolbar_y() as i32
                        && m.y < (toolbar_y() + ui::px(30)) as i32
                        && m.x >= ui::cw() as i32 - ui::px(166) as i32
                        && m.x < ui::cw() as i32 - ui::px(100) as i32 {
                        page = page.saturating_sub(1);
                        selected = page * VISIBLE_ROWS;
                    } else if tab == 0 && m.y >= toolbar_y() as i32
                        && m.y < (toolbar_y() + ui::px(30)) as i32
                        && m.x >= ui::cw() as i32 - ui::px(100) as i32 {
                        if (page + 1) * VISIBLE_ROWS < n {
                            page += 1;
                            selected = page * VISIBLE_ROWS;
                        }
                    }
                }
                _ => {}
            }
        }
        idle += 1;
        if idle >= 40 {
            idle = 0;
            let old = previous;
            let uptime = sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(previous_uptime);
            let (a, b) = load(sys_port, &mut rows);
            n = a;
            total = b;
            cpu = sample_cpu(&rows, n, &old, uptime.wrapping_sub(previous_uptime));
            previous_uptime = uptime;
            previous = rows;
            history[history_head] = cpu.min(100) as u8;
            history_head = (history_head + 1) % GRAPH_SAMPLES;
            history_count = (history_count + 1).min(GRAPH_SAMPLES);
            if n > 0 && selected >= n { selected = n - 1; }
            page = if n == 0 { 0 } else { (selected / VISIBLE_ROWS).min((n - 1) / VISIBLE_ROWS) };
            redraw = true;
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, &rows, n, total, page, selected, tab, cpu, &history, history_count, history_head, accent, message, &menu);
            redraw = false;
        }
        /* B-39: one tick per iteration. With yield_now() the `idle >= 40`
         * sampling counter above counted loop iterations, so the window
         * re-read the task table and repainted the whole list thousands of
         * times a second - the graph and every row are shapes and text
         * runs, so each repaint pushed ~100 IPC messages at a WM that
         * serves ~640/s, and the surplus showed up as 13k IPC_EBUSY
         * refusals per second in the kernel's counters. */
        sys::sleep_ticks(1);
    }
}
