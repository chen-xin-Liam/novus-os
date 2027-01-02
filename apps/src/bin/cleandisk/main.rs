//! Novus OS - 临时文件清理（磁盘清理）。
//!
//! 策略、计数器和实际扫描都在内核 temp_clean 模块里；本应用是一个
//! 纯 ring-3 客户端：通过 sysinfo 查询策略/上次清理结果，逐项开关
//! 自动清理、开机清理、/tmp、/temp、~/.cache、递归、启动槽保护与
//! 空目录回收，调整周期间隔、单次文件数与单次释放上限，并可立即
//! 清理或恢复默认策略。配置文件在 /Novus/kernel/core/cleanup.cfg。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 720;
const CH: i16 = 560;
const TOG_Y: i16 = 150;
const TOG_H: i16 = 24;
const TOG_N: usize = 8;
const NUM_Y: i16 = 366;
const NUM_H: i16 = 26;
const NUM_N: usize = 3;
const BYTE_STEP: u32 = 256 * 1024;

struct Line {
    b: [u8; 256],
    n: usize,
}

impl Line {
    fn new() -> Line {
        Line { b: [0; 256], n: 0 }
    }

    fn s(&mut self, text: &str) {
        for &c in text.as_bytes() {
            if self.n + 1 >= self.b.len() {
                break;
            }
            self.b[self.n] = c;
            self.n += 1;
        }
    }

    fn u(&mut self, mut v: u64) {
        let mut tmp = [0u8; 20];
        let mut k = 0usize;
        if v == 0 {
            self.s("0");
            return;
        }
        while v > 0 && k < tmp.len() {
            tmp[k] = b'0' + (v % 10) as u8;
            v /= 10;
            k += 1;
        }
        while k > 0 {
            k -= 1;
            self.s(core::str::from_utf8(&tmp[k..k + 1]).unwrap_or(""));
        }
    }

    fn bytes(&mut self, v: u64) {
        if v < 1024 {
            self.u(v);
            self.s(" B");
        } else if v < 1024 * 1024 {
            self.u(v / 1024);
            self.s(" KB");
        } else {
            self.u(v / (1024 * 1024));
            self.s(" MB");
        }
    }

    fn text(&self) -> &str {
        core::str::from_utf8(&self.b[..self.n]).unwrap_or("")
    }
}

struct State {
    rsp: sinfo::CleanRsp,
    have: bool,
    note: &'static str,
}

impl State {
    fn new(port: u64) -> State {
        let mut st = State {
            rsp: sinfo::CleanRsp::default(),
            have: false,
            note: "",
        };
        st.refresh(port);
        st
    }

    fn refresh(&mut self, port: u64) {
        match sinfo::clean_query(port) {
            Some(r) => {
                self.rsp = r;
                self.have = true;
                self.note = "";
            }
            None => {
                self.note = ui::l("无法连接系统服务", "sysinfo unavailable");
            }
        }
    }

    fn apply(&mut self, port: u64, req: &sinfo::CleanReq) {
        match sinfo::clean_apply(port, req) {
            Some(r) => {
                let ok = r.status == sinfo::CLEAN_STATUS_OK;
                self.rsp = r;
                self.have = true;
                self.note = if ok {
                    ui::l("策略已保存", "Policy saved")
                } else if r.status == sinfo::CLEAN_STATUS_INVALID {
                    ui::l("策略无效，未保存", "Invalid policy")
                } else {
                    ui::l("保存失败", "Save failed")
                };
            }
            None => {
                self.note = ui::l("保存失败", "Save failed");
            }
        }
    }

    fn toggle(&mut self, port: u64, row: usize) {
        if !self.have {
            return;
        }
        let mut req = self.rsp.policy();
        match row {
            0 => req.auto_enabled ^= 1,
            1 => req.run_on_boot ^= 1,
            2 => req.clean_tmp ^= 1,
            3 => req.clean_temp ^= 1,
            4 => req.clean_cache ^= 1,
            5 => req.recurse ^= 1,
            6 => req.keep_slots ^= 1,
            7 => req.remove_empty_dirs ^= 1,
            _ => return,
        }
        self.apply(port, &req);
    }

    fn adjust(&mut self, port: u64, row: usize, plus: bool) {
        if !self.have {
            return;
        }
        let mut req = self.rsp.policy();
        match row {
            0 => {
                if plus {
                    req.interval_min = if req.interval_min + 15 > 1440 {
                        1440
                    } else {
                        req.interval_min + 15
                    };
                } else {
                    req.interval_min = req.interval_min.saturating_sub(15);
                }
            }
            1 => {
                if plus {
                    req.max_files = if req.max_files + 16 > 512 {
                        512
                    } else {
                        req.max_files + 16
                    };
                } else {
                    req.max_files = if req.max_files <= 17 {
                        1
                    } else {
                        req.max_files - 16
                    };
                }
            }
            2 => {
                if plus {
                    req.max_bytes = if req.max_bytes == 0 {
                        BYTE_STEP
                    } else {
                        req.max_bytes.saturating_add(BYTE_STEP)
                    };
                } else {
                    req.max_bytes = if req.max_bytes <= BYTE_STEP {
                        0
                    } else {
                        req.max_bytes - BYTE_STEP
                    };
                }
            }
            _ => return,
        }
        self.apply(port, &req);
        self.note = ui::l("已保存", "Saved");
    }

    fn run_now(&mut self, port: u64) {
        match sinfo::clean_run(port) {
            Some(r) => {
                let st = r.status;
                self.rsp = r;
                self.have = true;
                self.note = if st == sinfo::CLEAN_STATUS_OK {
                    ui::l("清理完成", "Cleanup done")
                } else if st == sinfo::CLEAN_STATUS_BUSY {
                    ui::l("清理正在进行", "Cleanup busy")
                } else {
                    ui::l("清理失败", "Cleanup failed")
                };
            }
            None => {
                self.note = ui::l("清理请求失败", "Cleanup request failed");
            }
        }
    }

    fn reset(&mut self, port: u64) {
        match sinfo::clean_reset(port) {
            Some(r) => {
                self.rsp = r;
                self.have = true;
                self.note = ui::l("已恢复默认策略", "Defaults restored");
            }
            None => {
                self.note = ui::l("恢复失败", "Reset failed");
            }
        }
    }
}

fn toggle_rect(i: usize) -> (i16, i16, i16, i16) {
    (16, TOG_Y + i as i16 * TOG_H, CW - 32, 22)
}

fn minus_rect(i: usize) -> (i16, i16, i16, i16) {
    (580, NUM_Y + i as i16 * NUM_H, 32, 22)
}

fn plus_rect(i: usize) -> (i16, i16, i16, i16) {
    (660, NUM_Y + i as i16 * NUM_H, 32, 22)
}

const TOGGLE_LABELS: [[&str; 2]; TOG_N] = [
    ["自动清理总开关", "Auto cleanup"],
    ["开机自动清理", "Clean on boot"],
    ["清理临时目录 /tmp", "Clean /tmp"],
    ["清理持久临时目录 /temp", "Clean /temp"],
    ["清理用户缓存 ~/.cache", "Clean ~/.cache"],
    ["递归子目录（最多 8 层）", "Recurse subdirectories"],
    ["保护 /temp 启动与服务槽", "Protect /temp slots"],
    ["清理后移除空目录", "Remove empty dirs"],
];

fn on_off(v: u32) -> &'static str {
    if v != 0 { "开" } else { "关" }
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(),
             ui::l("临时文件清理", "Temporary Files Cleanup"),
             ui::l("自动清理缓存与临时目录 · 策略持久化到 cleanup.cfg",
                   "Automatic cache/temp cleanup · policy persisted in cleanup.cfg"));
    let r = &st.rsp;

    /* ---- summary card ---- */
    win.fill(16, 66, CW - 32, 76, ui::canvas());
    win.frame(16, 66, CW - 32, 76, ui::line());
    let mut l1 = Line::new();
    l1.s(ui::l("自动清理：", "Auto cleanup: "));
    l1.s(if r.auto_enabled != 0 { ui::l("已开启", "on") } else { ui::l("已关闭", "off") });
    l1.s(ui::l(" · 周期 ", " · every "));
    l1.u(r.interval_min as u64);
    l1.s(ui::l(" 分钟 · 开机清理：", " min · boot: "));
    l1.s(on_off(r.run_on_boot));
    l1.s(ui::l(" · 策略版本 v", " · policy v"));
    l1.u(r.version as u64);
    win.text(26, 74, ui::text(), l1.text());

    let mut l2 = Line::new();
    l2.s(ui::l("上次清理：", "Last run: "));
    l2.s(match r.last_trigger {
        1 => ui::l("开机", "boot"),
        2 => ui::l("定时", "periodic"),
        3 => ui::l("手动", "manual"),
        _ => ui::l("未运行", "never"),
    });
    l2.s(ui::l(" · 删除 ", " · removed "));
    l2.u(r.last_deleted_files as u64);
    l2.s(ui::l(" 文件 / ", " files / "));
    l2.u(r.last_deleted_dirs as u64);
    l2.s(ui::l(" 目录 · 释放 ", " dirs · freed "));
    l2.bytes(r.last_freed_bytes);
    l2.s(" · ");
    l2.u(r.last_duration_ms as u64);
    l2.s(" ms");
    win.text(26, 90, ui::text(), l2.text());

    let mut l3 = Line::new();
    l3.s(ui::l("累计清理 ", "Runs "));
    l3.u(r.runs as u64);
    l3.s(ui::l(" 次 · 共释放 ", " · total freed "));
    l3.bytes(r.total_freed_bytes);
    l3.s(ui::l(" · 上次扫描 ", " · scanned "));
    l3.u(r.last_scanned as u64);
    l3.s(ui::l(" · 跳过 ", " · skipped "));
    l3.u(r.last_skipped as u64);
    win.text(26, 106, ui::dim(), l3.text());

    let mut l4 = Line::new();
    l4.s(ui::l("错误 ", "Errors "));
    l4.u(r.last_errors as u64);
    l4.s(ui::l(" · 达到单次上限：", " · cap reached: "));
    l4.s(if r.last_limit_hit != 0 { ui::l("是", "yes") } else { ui::l("否", "no") });
    l4.s(ui::l(" · 最近运行于开机后 ", " · at uptime "));
    l4.u(r.last_run_uptime_sec as u64);
    l4.s(" s");
    win.text(26, 122, ui::dim(), l4.text());

    if !st.have {
        win.text(26, 138, ui::danger(),
                 ui::l("未读取到策略，点击“刷新”重试", "Policy unavailable; press Refresh"));
    }

    /* ---- policy toggles ---- */
    let vals: [u32; TOG_N] = [
        r.auto_enabled, r.run_on_boot, r.clean_tmp, r.clean_temp, r.clean_cache,
        r.recurse, r.keep_slots, r.remove_empty_dirs,
    ];
    for i in 0..TOG_N {
        let (x, y, w, h) = toggle_rect(i);
        let on = vals[i] != 0;
        if on {
            win.fill(x + 8, y + 5, 12, 12, accent);
        }
        win.frame(x + 8, y + 5, 12, 12, ui::line());
        let mut l = Line::new();
        l.s(ui::l(TOGGLE_LABELS[i][0], TOGGLE_LABELS[i][1]));
        l.s(if on { ui::l("：开", ": on") } else { ui::l("：关", ": off") });
        win.text(x + 30, y + 4, if on { ui::text() } else { ui::dim() }, l.text());
        let _ = (w, h);
    }

    /* ---- numeric policy fields ---- */
    let mut n0 = Line::new();
    n0.s(ui::l("定时清理间隔（分钟，0=关闭）：", "Interval (min, 0=off): "));
    n0.u(r.interval_min as u64);
    win.text(48, NUM_Y + 4, ui::text(), n0.text());
    ui::ghost(win, 580, NUM_Y - 1, 32, 22, "-");
    ui::ghost(win, 660, NUM_Y - 1, 32, 22, "+");

    let mut n1 = Line::new();
    n1.s(ui::l("单次最多删除文件数：", "Max files per run: "));
    n1.u(r.max_files as u64);
    win.text(48, NUM_Y + NUM_H + 4, ui::text(), n1.text());
    ui::ghost(win, 580, NUM_Y + NUM_H - 1, 32, 22, "-");
    ui::ghost(win, 660, NUM_Y + NUM_H - 1, 32, 22, "+");

    let mut n2 = Line::new();
    n2.s(ui::l("单次释放上限（0=不限）：", "Max freed per run (0=unlimited): "));
    if r.max_bytes == 0 {
        n2.s(ui::l("不限", "unlimited"));
    } else {
        n2.u((r.max_bytes / 1024) as u64);
        n2.s(" KB");
    }
    win.text(48, NUM_Y + NUM_H * 2 + 4, ui::text(), n2.text());
    ui::ghost(win, 580, NUM_Y + NUM_H * 2 - 1, 32, 22, "-");
    ui::ghost(win, 660, NUM_Y + NUM_H * 2 - 1, 32, 22, "+");

    /* ---- bottom actions ---- */
    let by = CH - 36;
    ui::button(win, 16, by, 120, 28, ui::l("立即清理", "Clean now"), accent);
    ui::ghost(win, 144, by, 120, 28, ui::l("恢复默认", "Reset defaults"));
    ui::ghost(win, 272, by, 96, 28, ui::l("刷新", "Refresh"));
    win.text(384, by + 7, ui::dim(), ui::fit(st.note, CW - 400));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] cleandisk up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("临时文件清理", "Temporary Files Cleanup"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new(sys_port);
    draw(&mut win, &st, accent);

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
                    if ui::inside((16, CH - 36, 120, 28), mx, my) {
                        st.run_now(sys_port);
                        redraw = true;
                    } else if ui::inside((144, CH - 36, 120, 28), mx, my) {
                        st.reset(sys_port);
                        redraw = true;
                    } else if ui::inside((272, CH - 36, 96, 28), mx, my) {
                        st.refresh(sys_port);
                        redraw = true;
                    } else {
                        let mut hit = false;
                        for i in 0..TOG_N {
                            if ui::inside(toggle_rect(i), mx, my) {
                                st.toggle(sys_port, i);
                                redraw = true;
                                hit = true;
                                break;
                            }
                        }
                        if !hit {
                            for i in 0..NUM_N {
                                if ui::inside(minus_rect(i), mx, my) {
                                    st.adjust(sys_port, i, false);
                                    redraw = true;
                                    hit = true;
                                    break;
                                } else if ui::inside(plus_rect(i), mx, my) {
                                    st.adjust(sys_port, i, true);
                                    redraw = true;
                                    hit = true;
                                    break;
                                }
                            }
                        }
                        let _ = hit;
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
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
