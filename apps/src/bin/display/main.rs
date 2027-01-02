//! Novus OS - 显示设置。
//!
//! 多显示器控制面板：sysinfo 0x032F/0x0330 查询并修改内核多显示器拓扑
//! （graphics/nd_multimon.c），0x0331/0x0332 分页读取每个输出的模式表。
//!
//! 快捷键：
//!   1 镜像   2 扩展   Tab 选择输出   Esc 退出
//!   e 启用/停用输出   p 设为主屏   m 切换分辨率+刷新率   f 同分辨率切换刷新率
//!   l/r/u/d 把所选输出放到主屏左/右/上/下   a 自动排列   方向键 自由移动   0 重置
//!
//! 所有修改立即下发给内核 HAL 并在下一次 draw 中回读真实状态。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const W: i16 = 560;
const H: i16 = 404;

fn cfg(sys_port: u64) -> Option<sinfo::DisplayCfg> {
    sinfo::display_cfg(sys_port, sinfo::DCFG_OP_QUERY, 0, 0, 0, 0)
}

fn mode_at(sys_port: u64, index: u32, k: u32) -> Option<sinfo::DisplayMode> {
    let base = (k / sinfo::DISPLAY_MODE_PAGE as u32) * sinfo::DISPLAY_MODE_PAGE as u32;
    let r = sinfo::display_modes(sys_port, index, base)?;
    if r.status != 0 || k < base || k >= r.total {
        return None;
    }
    let off = (k - base) as usize;
    if off >= sinfo::DISPLAY_MODE_PAGE {
        return None;
    }
    Some(r.modes[off])
}

fn refresh_str(b: &mut ui::Buf, mhz: u32) {
    if mhz == 0 {
        b.s("--");
        return;
    }
    b.num(mhz / 1000);
    let frac = (mhz % 1000) / 10;
    if frac != 0 {
        b.s(".");
        if frac < 10 {
            b.s("0");
        }
        b.num(frac);
    }
    b.s("Hz");
}

/// Append a signed decimal coordinate to a UI string buffer.
fn push_i32(b: &mut ui::Buf, v: i32) {
    if v < 0 {
        b.s("-");
        b.num((-v) as u32);
    } else {
        b.num(v as u32);
    }
}

/// Cycle to the next (resolution, refresh) entry in the output's mode list.
fn cycle_mode(sys_port: u64, sel: u32, o: &sinfo::DisplayCfgOut) -> bool {
    let total = o.mode_count;
    if total == 0 {
        return false;
    }
    let mut cur = 0u32;
    let mut k = 0u32;
    while k < total {
        if let Some(m) = mode_at(sys_port, sel, k) {
            if m.width == o.width && m.height == o.height {
                cur = k;
                if m.refresh_mhz == o.refresh_mhz {
                    break;
                }
            }
        }
        k += 1;
    }
    let next = (cur + 1) % total;
    let Some(m) = mode_at(sys_port, sel, next) else { return false };
    sinfo::display_cfg(sys_port, sinfo::DCFG_OP_SET_RESOLUTION, sel,
                       m.width, m.height, m.refresh_mhz).is_some()
}

/// Cycle only the refresh rate among modes that keep the current resolution.
fn cycle_refresh(sys_port: u64, sel: u32, o: &sinfo::DisplayCfgOut) -> bool {
    let total = o.mode_count;
    if total == 0 {
        return false;
    }
    let mut first: Option<sinfo::DisplayMode> = None;
    let mut seen = false;
    let mut pick: Option<sinfo::DisplayMode> = None;
    let mut k = 0u32;
    while k < total {
        if let Some(m) = mode_at(sys_port, sel, k) {
            if m.width == o.width && m.height == o.height {
                if first.is_none() {
                    first = Some(m);
                }
                if m.refresh_mhz == o.refresh_mhz {
                    seen = true;
                } else if seen && pick.is_none() {
                    pick = Some(m);
                }
            }
        }
        k += 1;
    }
    let Some(m) = pick.or(first) else { return false };
    if m.width == o.width && m.height == o.height && m.refresh_mhz == o.refresh_mhz {
        return false;
    }
    sinfo::display_cfg(sys_port, sinfo::DCFG_OP_SET_RESOLUTION, sel,
                       m.width, m.height, m.refresh_mhz).is_some()
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] display up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, W, H);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("显示设置", "Display"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, W, H);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut sel = 0u32;

    draw(&mut win, accent, sys_port, sel);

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
                    } else if k == wm::KEY_TAB {
                        if let Some(c) = cfg(sys_port) {
                            if c.count > 0 {
                                sel = (sel + 1) % c.count;
                            }
                        }
                        redraw = true;
                    } else if k == b'1' as u32 {
                        let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_SET_TOPOLOGY,
                                                   0, sinfo::DTOP_CLONE, 0, 0);
                        redraw = true;
                    } else if k == b'2' as u32 {
                        let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_SET_TOPOLOGY,
                                                   0, sinfo::DTOP_EXTEND, 0, 0);
                        redraw = true;
                    } else if k == b'0' as u32 {
                        let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_RESET, 0, 0, 0, 0);
                        sel = 0;
                        redraw = true;
                    } else if k == b'a' as u32 {
                        let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_AUTO_LAYOUT, 0, 0, 0, 0);
                        redraw = true;
                    } else if let Some(c) = cfg(sys_port) {
                        if sel < c.count {
                            let o = c.out[sel as usize];
                            let mut act = false;
                            if k == b'e' as u32 {
                                let want = if o.enabled() { 0u32 } else { 1u32 };
                                let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_ENABLE,
                                                           sel, want, 0, 0);
                                act = true;
                            } else if k == b'p' as u32 {
                                let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_SET_PRIMARY,
                                                           sel, 0, 0, 0);
                                act = true;
                            } else if k == b'm' as u32 {
                                act = cycle_mode(sys_port, sel, &o);
                            } else if k == b'f' as u32 {
                                act = cycle_refresh(sys_port, sel, &o);
                            } else if k == b'l' as u32 {
                                let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_PLACE,
                                                           sel, sinfo::DREL_LEFT, 0, 0);
                                act = true;
                            } else if k == b'r' as u32 {
                                let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_PLACE,
                                                           sel, sinfo::DREL_RIGHT, 0, 0);
                                act = true;
                            } else if k == b'u' as u32 {
                                let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_PLACE,
                                                           sel, sinfo::DREL_ABOVE, 0, 0);
                                act = true;
                            } else if k == b'd' as u32 {
                                let _ = sinfo::display_cfg(sys_port, sinfo::DCFG_OP_PLACE,
                                                           sel, sinfo::DREL_BELOW, 0, 0);
                                act = true;
                            } else if k == wm::KEY_LEFT || k == wm::KEY_RIGHT ||
                                      k == wm::KEY_UP || k == wm::KEY_DOWN {
                                if c.topology == sinfo::DTOP_EXTEND && o.enabled() {
                                    let (dx, dy): (i32, i32) = if k == wm::KEY_LEFT {
                                        (-16, 0)
                                    } else if k == wm::KEY_RIGHT {
                                        (16, 0)
                                    } else if k == wm::KEY_UP {
                                        (0, -16)
                                    } else {
                                        (0, 16)
                                    };
                                    let nx = (o.x as i32 + dx) as u32;
                                    let ny = (o.y as i32 + dy) as u32;
                                    let _ = sinfo::display_cfg(sys_port,
                                        sinfo::DCFG_OP_SET_POSITION, sel, nx, ny, 0);
                                    act = true;
                                }
                            }
                            if act {
                                redraw = true;
                            }
                        }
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
            if let Some(c) = cfg(sys_port) {
                if sel >= c.count && c.count > 0 {
                    sel = c.count - 1;
                }
            }
            draw(&mut win, accent, sys_port, sel);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, sys_port: u64, sel: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("显示设置", "Display"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("多显示器拓扑 · 分辨率/刷新率 · 布局",
                   "Multi-monitor topology, modes and layout"));

    let Some(c) = cfg(sys_port) else {
        win.text(20, 84, ui::dim(), ui::l("sysinfo 不可用", "sysinfo unavailable"));
        win.invalidate();
        return;
    };
    if c.status != 0 {
        win.text(20, 84, ui::dim(),
                 ui::l("当前构建/机器无显示子系统", "No display stack"));
        win.invalidate();
        return;
    }

    /* 拓扑选择按钮 + 逻辑桌面尺寸。 */
    let labels = [ui::l("1 镜像 (clone)", "1 Clone"), ui::l("2 扩展 (extend)", "2 Extend")];
    for i in 0..2u32 {
        let x = 16 + i as i16 * 190;
        win.fill(x, 80, 182, 24, if c.topology == i { accent } else { ui::card_bg() });
        win.text(x + 12, 84, if c.topology == i { ui::on_color(accent) } else { ui::dim() },
                 labels[i as usize]);
    }
    let mut db = ui::Buf::new();
    db.s(ui::l("桌面 ", "Desktop ")).num(c.desktop_width).s("x").num(c.desktop_height);
    win.text(404, 84, ui::text(), db.str());

    /* 输出列表：每行包含启用、主屏、分辨率、刷新率、桌面位置、模式数。 */
    ui::card(win, 16, 116, ui::cw() - 32, 190);
    win.text(28, 124, ui::dim(),
             ui::l("输出  (Tab 选择)", "Outputs (Tab selects)"));
    let mut i = 0u32;
    let mut y: i16 = 146;
    while i < c.count {
        let o = c.out[i as usize];
        let selected = i == sel;
        if selected {
            win.fill(24, y - 3, ui::cw() - 48, 36, accent);
        }
        let col = if selected { ui::on_color(accent) } else { ui::text() };
        let mut b = ui::Buf::new();
        b.s(if o.primary() { "* " } else { "  " })
         .s(ui::l("输出 ", "Output ")).num(i);
        b.s(if o.enabled() { "" } else { ui::l(" [停用]", " [off]") });
        win.text(32, y, col, b.str());

        let mut d = ui::Buf::new();
        d.num(o.width).s("x").num(o.height).s(" @ ");
        refresh_str(&mut d, o.refresh_mhz);
        d.s("  (");
        push_i32(&mut d, o.x as i32);
        d.s(",");
        push_i32(&mut d, o.y as i32);
        d.s(")  ");
        d.num(o.mode_count).s(ui::l(" 模式", " modes"));
        win.text(170, y + 15, if selected { ui::on_color(accent) } else { ui::dim() },
                 d.str());
        if o.primary() {
            win.text(ui::cw() - 66, y, if selected { ui::on_color(accent) } else { accent },
                     ui::l("主屏", "PRIMARY"));
        }
        y += 40;
        i += 1;
    }
    if c.count == 0 {
        win.text(28, 150, ui::dim(), ui::l("仅一个输出", "Single output"));
    }

    /* 快捷键说明。 */
    win.text(16, 316, ui::dim(),
             ui::l("1 镜像  2 扩展  e 启停  p 主屏  m 分辨率/刷新  f 刷新率",
                   "1 clone  2 extend  e on/off  p primary  m mode  f refresh"));
    win.text(16, 338, ui::dim(),
             ui::l("l/r/u/d 放主屏左/右/上/下  a 自动排列  方向键 自由移动  0 重置",
                   "l/r/u/d place    a auto-layout    arrows move   0 reset"));
    win.text(16, 364, ui::dim(),
             ui::l("Esc 退出 · 修改立即生效并同步到所有应用",
                   "Esc quit · changes apply immediately"));
    win.invalidate();
}
