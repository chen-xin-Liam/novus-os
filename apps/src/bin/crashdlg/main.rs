//! Novus OS - friendly crash dialog (`crashdlg`).
//!
//! The kernel crash worker launches this modal window after an unhandled
//! user exception or crash signal. It shows a plain-language message first,
//! a details page with the captured signal/registers/log path on demand,
//! and refreshes itself when another crash is recorded while it is open.

#![no_std]
#![no_main]

use novus_apps::crashfmt::{self, CrashRecord, CrashStats};
use novus_apps::{ipc, sinfo, sys, ui, wm};

const W: i16 = 520;
const H: i16 = 360;

fn put_hex(buf: &mut [u8; 24], v: u64) -> &str {
    let mut n = 0usize;
    let _ = crashfmt::push_hex64(buf, &mut n, v);
    core::str::from_utf8(&buf[..n]).unwrap_or("0x0")
}

fn put_num(buf: &mut [u8; 24], v: u64) -> &str {
    let mut n = 0usize;
    let _ = crashfmt::push_u64(buf, &mut n, v);
    core::str::from_utf8(&buf[..n]).unwrap_or("0")
}

fn draw_header(win: &mut wm::Win, accent: u32) {
    win.fill(0, 0, ui::cw(), 62, accent);
    win.text_big(22, 14, ui::on_color(accent), ui::l("程序崩溃", "Application Crash"));
    win.text(24, 42, ui::on_color(accent),
             ui::l("崩溃现场已捕获 · Novus OS", "Crash captured · Novus OS"));
}

fn draw_summary(win: &mut wm::Win, rec: Option<CrashRecord>, accent: u32) {
    ui::card(win, 14, 74, ui::cw() - 28, 154);
    win.round_fill(28, 90, 36, 36, 8, accent);
    win.text(41, 99, ui::on_color(accent), "!");
    let Some(r) = rec else {
        win.text(76, 92, ui::text(), ui::l("没有崩溃记录", "No crash recorded"));
        win.text(76, 114, ui::dim(),
                 ui::l("系统目前没有需要处理的程序崩溃。", "There is no application crash to report."));
        return;
    };
    win.text(76, 90, ui::text(), ui::l("很抱歉，程序遇到问题并停止运行", "Sorry, the program stopped unexpectedly"));
    let mut b = ui::Buf::new();
    b.s(ui::l("程序 ", "Program ")).s(r.name_str())
        .s(ui::l("（PID ", " (PID ")).num(r.pid as u32).s(")");
    win.text(76, 112, ui::text(), b.str());
    win.text(30, 142, ui::dim(),
             ui::l("系统已捕获崩溃现场并生成崩溃日志，其他程序不受影响。",
                   "The crash was captured and a crash log was saved; other apps are unaffected."));
    let mut b = ui::Buf::new();
    b.s(ui::l("原因：信号 ", "Reason: signal "))
        .s(crashfmt::signal_name(r.signal))
        .s(" (").num(r.signal).s(")");
    win.text(30, 162, ui::text(), b.str());
    let mut b = ui::Buf::new();
    if r.log_state == crashfmt::CRASH_LOG_WRITTEN {
        b.s(ui::l("崩溃日志已保存：", "Crash log saved: ")).s(r.log_path_str());
        win.text(30, 184, ui::dim(), b.str());
    } else if r.log_state == crashfmt::CRASH_LOG_FAILED {
        win.text(30, 184, ui::warn(),
                 ui::l("日志未能写入磁盘，崩溃记录仍保留在内存中。",
                       "The log could not be written; the crash record is kept in memory."));
    } else {
        win.text(30, 184, ui::dim(),
                 ui::l("崩溃日志正在生成…", "Saving the crash log…"));
    }
    win.text(30, 206, ui::dim(),
             ui::l("按 D 查看详情，按 Esc 或 Enter 关闭此窗口。",
                   "Press D for details, Esc or Enter to close."));
}

fn draw_details(win: &mut wm::Win, rec: Option<CrashRecord>, stats: Option<CrashStats>) {
    ui::card(win, 14, 74, ui::cw() - 28, 218);
    let Some(r) = rec else {
        win.text(30, 90, ui::text(), ui::l("没有崩溃记录", "No crash recorded"));
        return;
    };
    let mut y = 88i16;

    /* Process line. */
    let mut b = ui::Buf::new();
    b.s(ui::l("程序 ", "Process ")).s(r.name_str())
        .s("  pid=").num(r.pid as u32)
        .s("  tid=").num(r.tid as u32)
        .s("  uid=").num(r.uid);
    win.text(30, y, ui::text(), b.str());
    y += 18;

    /* Signal / kind. */
    let mut b = ui::Buf::new();
    b.s(ui::l("信号 ", "Signal ")).s(crashfmt::signal_name(r.signal))
        .s("(").num(r.signal).s(")  ")
        .s(ui::l("类型 ", "kind ")).s(r.kind_name());
    win.text(30, y, ui::text(), b.str());
    y += 18;

    /* Exception vector / error code. */
    let mut hx = [0u8; 24];
    let mut b = ui::Buf::new();
    if r.is_exception() {
        b.s(ui::l("异常 ", "Exception ")).s(crashfmt::vector_name(r.vector))
            .s(" (").num(r.vector).s(")  ");
        b.s(ui::l("错误码 ", "err ")).s(put_hex(&mut hx, r.errcode));
    } else {
        b.s(ui::l("由信号投递触发（无 CPU 异常向量）",
                  "Raised by signal delivery (no CPU vector)"));
    }
    win.text(30, y, ui::text(), b.str());
    y += 18;

    /* Fault address. */
    let mut b = ui::Buf::new();
    b.s(ui::l("故障地址 ", "Fault address "))
        .s(put_hex(&mut hx, r.cr2));
    win.text(30, y, if r.is_exception() { ui::warn() } else { ui::dim() }, b.str());
    y += 18;

    /* RIP / RSP / RFLAGS. */
    let mut b = ui::Buf::new();
    b.s("RIP ").s(put_hex(&mut hx, r.rip))
        .s("  RSP ").s(put_hex(&mut hx, r.rsp));
    win.text(30, y, ui::text(), b.str());
    y += 18;

    /* General registers, three per line to fit 520px. */
    let regs: [( &str, u64); 15] = [
        ("RAX", r.rax), ("RBX", r.rbx), ("RCX", r.rcx), ("RDX", r.rdx),
        ("RSI", r.rsi), ("RDI", r.rdi), ("RBP", r.rbp), ("R8 ", r.r8),
        ("R9 ", r.r9), ("R10", r.r10), ("R11", r.r11), ("R12", r.r12),
        ("R13", r.r13), ("R14", r.r14), ("R15", r.r15),
    ];
    let mut idx = 0usize;
    while idx < regs.len() {
        let mut b = ui::Buf::new();
        let mut col = 0;
        while col < 3 && idx + col < regs.len() {
            let (name, val) = regs[idx + col];
            b.s(name).s("=").s(put_hex(&mut hx, val));
            if col != 2 && idx + col + 1 < regs.len() {
                b.s("  ");
            }
            col += 1;
        }
        win.text(30, y, ui::dim(), b.str());
        y += 18;
        idx += 3;
    }

    /* Log line. */
    let mut b = ui::Buf::new();
    b.s(ui::l("日志 ", "Log ")).s(r.log_state_name())
        .s(" (").s(put_num(&mut hx, r.log_bytes as u64)).s(" B)  ")
        .s(r.log_path_str());
    win.text(30, y, ui::text(), b.str());
    y += 18;

    /* Record counters / uptime. */
    let mut b = ui::Buf::new();
    b.s(ui::l("记录 #", "Record #")).num(r.seq as u32)
        .s(ui::l(" · 崩溃后运行 ", " · uptime ")).s(put_num(&mut hx, r.uptime_ms / 1000))
        .s("s");
    if let Some(st) = stats {
        b.s(ui::l(" · 累计 ", " · total ")).num(st.count)
            .s(ui::l(" 次，已写入日志 ", " crashes, logs ")).num(st.log_ok_count);
    }
    win.text(30, y, ui::dim(), b.str());
}

fn draw(win: &mut wm::Win, rec: Option<CrashRecord>, stats: Option<CrashStats>,
        details: bool, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    draw_header(win, accent);
    if details {
        draw_details(win, rec, stats);
    } else {
        draw_summary(win, rec, accent);
    }

    /* Detail toggle + close buttons sit at the bottom right. */
    let by = ui::ch() - 48;
    let close_x = ui::cw() - 16 - 92;
    let detail_x = close_x - 10 - 126;
    ui::ghost(win, detail_x, by, 126, 28,
              if details { ui::l("返回摘要", "Summary") } else { ui::l("查看详情", "Details") });
    ui::button(win, close_x, by, 92, 28, ui::l("关闭", "Close"), accent);
    win.invalidate();
}

fn hit(x: i32, y: i32, rx: i16, ry: i16, rw: i16, rh: i16) -> bool {
    x >= rx as i32 && y >= ry as i32 &&
        x < (rx + rw) as i32 && y < (ry + rh) as i32
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] crashdlg up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, W, H);
    let Some(mut win) = wm::Win::create_ex(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("程序崩溃", "Application Crash"), wm::CREATE_MODAL,
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, W, H);
    ui::init(sys_port);

    let mut accent = ui::accent();
    let mut rec = sys::crash_last();
    let mut stats = sys::crash_stats();
    let mut last_seq = rec.map_or(0, |r| r.seq);
    let mut details = false;
    let mut refresh = 0u32;
    draw(&mut win, rec, stats, details, accent);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC || k == wm::KEY_ENTER {
                        win.destroy();
                        sys::exit(0);
                    }
                    if k == b'd' as u32 || k == b'D' as u32 || k == b'?' as u32 {
                        details = !details;
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_DOWN &&
                                     m.button == wm::BUTTON_LEFT => {
                    let by = ui::ch() - 48;
                    let close_x = ui::cw() - 16 - 92;
                    let detail_x = close_x - 10 - 126;
                    if hit(m.x, m.y, close_x, by, 92, 28) {
                        win.destroy();
                        sys::exit(0);
                    }
                    if hit(m.x, m.y, detail_x, by, 126, 28) {
                        details = !details;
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
        /* Pick up another crash while this dialog stays open. */
        refresh += 1;
        if refresh >= 30 {
            refresh = 0;
            let new_rec = sys::crash_last();
            let new_stats = sys::crash_stats();
            let seq = new_rec.map_or(0, |r| r.seq);
            if seq != last_seq {
                last_seq = seq;
                rec = new_rec;
                stats = new_stats;
                redraw = true;
            } else if let Some(s) = new_stats {
                if s.log_ok_count != stats.map_or(0, |o| o.log_ok_count) {
                    stats = Some(s);
                    rec = new_rec;
                    redraw = true;
                }
            }
        }
        if redraw {
            draw(&mut win, rec, stats, details, accent);
        }
        sys::sleep_ticks(1);
    }
}
