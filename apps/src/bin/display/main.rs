//! Novus OS - 显示设置（软件全家桶新增）。
//!
//! 真实 syscall 驱动：sys::dwm_query() 枚举所有输出（分辨率、主/副、
//! 可用性），sys::set_mode() 在 CLONE（镜像）与 EXTEND（扩展）两种
//! CRTC 排列间切换（drivers/gpu/drm/crtc.h 的两种模式）。1/2 切换
//! 模式并即时生效，Esc 退出。窗口布局自适应当前主输出宽度。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

fn outputs() -> [(u32, u32, bool); 4] {
    let mut q = sys::DwmQuery {
        mode: 0,
        count: 0,
        out: [sys::DwmOutput { width: 0, height: 0, primary: 0,
                               available: 0, pad: [0; 2] }; 4],
    };
    let _ = sys::dwm_query(&mut q);
    let mut out = [(0u32, 0u32, false); 4];
    let mut i = 0usize;
    while i < 4 && i < q.count as usize {
        out[i] = (q.out[i].width, q.out[i].height, q.out[i].primary != 0);
        i += 1;
    }
    out
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] display up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, 400, 260);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("显示设置", "Display"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, 400, 260);
    ui::init(sys_port);
    let mut accent = ui::accent();

    /* 当前 CRTC 排列模式，从 dwm_query 的 mode 字段回读。 */
    let mut q = sys::DwmQuery {
        mode: 0,
        count: 0,
        out: [sys::DwmOutput { width: 0, height: 0, primary: 0,
                               available: 0, pad: [0; 2] }; 4],
    };
    let _ = sys::dwm_query(&mut q);
    let mut mode = q.mode;

    draw(&mut win, accent, mode, sys_port);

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
                        if sys::set_mode(0) == 0 {
                            mode = 0;
                        }
                        redraw = true;
                    } else if k == b'2' as u32 {
                        if sys::set_mode(1) == 0 {
                            mode = 1;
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
        if redraw {
            /* 模式切换后输出分辨率可能变化，重查一次。 */
            let mut q2 = sys::DwmQuery {
                mode: 0,
                count: 0,
                out: [sys::DwmOutput { width: 0, height: 0, primary: 0,
                                       available: 0, pad: [0; 2] }; 4],
            };
            let _ = sys::dwm_query(&mut q2);
            mode = q2.mode;
            draw(&mut win, accent, mode, sys_port);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, mode: u32, sys_port: u64) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("显示设置", "Display"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("1 镜像 · 2 扩展 · Esc 退出",
                   "1 clone  2 extend  Esc quit"));

    /* 模式选择。 */
    let labels = [ui::l("镜像 (clone)", "Clone"), ui::l("扩展 (extend)", "Extend")];
    for i in 0..2u32 {
        let x = 16 + i as i16 * 180;
        win.fill(x, 84, 172, 24, if mode == i { accent } else { ui::card_bg() });
        win.text(x + 14, 88, if mode == i { ui::on_color(accent) } else { ui::dim() },
                 labels[i as usize]);
    }

    /* 输出列表。 */
    ui::card(win, 16, 122, ui::cw() - 32, 96);
    win.text(28, 132, ui::dim(), ui::l("输出", "Outputs"));
    let outs = outputs();
    let mut y: i16 = 152;
    let mut i = 0usize;
    while i < 4 {
        let (w, h, primary) = outs[i];
        if w == 0 {
            i += 1;
            continue;
        }
        let mut b = ui::Buf::new();
        b.s(if primary { "* " } else { "  " })
         .s(ui::l("输出 ", "Output ")).num(i as u32)
         .s(": ").num(w).s("x").num(h)
         .s(if primary { ui::l("  (主)", "  (primary)") } else { "" });
        win.text(28, y, ui::text(), b.str());
        y += 20;
        i += 1;
    }
    if y == 152 {
        win.text(28, 152, ui::dim(),
                 ui::l("仅一个输出", "Single output"));
    }

    /* 运行状态。 */
    if let Some(s) = sinfo::stats(sys_port) {
        let mut b = ui::Buf::new();
        b.s(ui::l("活动窗口: ", "Windows: ")).num(s.windows);
        win.text(16, 232, ui::dim(), b.str());
    }
    win.invalidate();
}
