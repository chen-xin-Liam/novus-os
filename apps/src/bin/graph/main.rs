//! Novus OS - 函数绘图（软件全家桶新增）。
//!
//! 在 320×240 绘图区里画 y=f(x)：左右键切换函数（正弦/余弦/衰减
//! 正弦/方波），上下键缩放，R 随机相位，Esc 退出。全部整数运算：
//! 正弦取自带符号 64 级查找表，缩放为 2 的幂移位，不依赖浮点。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 340;
/* 绘图区 */
const PX: i16 = 20;
const PY: i16 = 76;
const PW: i16 = 340;
const PH: i16 = 190;

/* 有符号正弦表：sin(2πi/64) * 1000，i = 0..64。 */
const SIN1000: [i32; 65] = [
    0, 98, 195, 290, 383, 471, 556, 634, 707, 774, 831, 882, 924, 957, 976,
    988, 1000, 988, 976, 957, 924, 882, 831, 774, 707, 634, 556, 471, 383,
    290, 195, 98, 0, -98, -195, -290, -383, -471, -556, -634, -707, -774,
    -831, -882, -924, -957, -976, -988, -1000, -988, -976, -957, -924, -882,
    -831, -774, -707, -634, -556, -471, -383, -290, -195, -98, 0,
];

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] graph up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("函数绘图", "Graph"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut func = 0u32; /* 0 sin 1 cos 2 衰减正弦 3 方波 */
    let mut zoom = 2u32; /* 1..8，2 的幂：每格 8px 对应 64 级表的 zoom 步 */
    let mut phase = 0i32;
    let mut entropy: u64 = sys::sleep_ticks(0) as u64 | 1;

    draw(&mut win, accent, func, zoom, phase);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    let k32 = k as u32;
                    entropy = entropy
                        .wrapping_mul(6364136223846793005)
                        .wrapping_add(k32 as u64 | 1);
                    if k32 == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    } else if k32 == wm::KEY_LEFT {
                        func = (func + 3) % 4;
                        redraw = true;
                    } else if k32 == wm::KEY_RIGHT {
                        func = (func + 1) % 4;
                        redraw = true;
                    } else if k32 == wm::KEY_UP && zoom < 8 {
                        zoom *= 2;
                        redraw = true;
                    } else if k32 == wm::KEY_DOWN && zoom > 1 {
                        zoom /= 2;
                        redraw = true;
                    } else if k32 == b'R' as u32 || k32 == b'r' as u32 {
                        entropy = entropy
                            .wrapping_mul(6364136223846793005)
                            .wrapping_add(1442695040888963407);
                        phase = ((entropy >> 33) as i32) % 64;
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
            draw(&mut win, accent, func, zoom, phase);
        }
        sys::sleep_ticks(1);
    }
}

/* y = f(x)：x 与返回值都以绘图区像素为尺度（0 居中，负上正下）。 */
fn f_at(func: u32, px: i32, zoom: u32, phase: i32) -> i32 {
    /* 采样点 -> 64 级表索引：zoom 每翻倍，波形周期缩短一半。 */
    let idx = ((px * (zoom as i32) + phase) % 64 + 64) % 64;
    let s = SIN1000[idx as usize];
    match func {
        0 => (s * (PH / 2 - 10) as i32) / 1000,
        1 => -(s * (PH / 2 - 10) as i32) / 1000,
        2 => {
            /* 衰减正弦：幅度随 |px| 线性下降。 */
            let damp = 100 - (px.abs() * 100 / (PW as i32 / 2));
            (s * damp as i32 / 100) * (PH / 2 - 10) as i32 / 1000
        }
        _ => {
            /* 方波：符号函数。 */
            if s >= 0 {
                (PH / 2 - 20) as i32
            } else {
                -((PH / 2 - 20) as i32)
            }
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, func: u32, zoom: u32, phase: i32) {
    const NAMES_ZH: [&str; 4] = ["正弦 sin", "余弦 cos", "衰减正弦", "方波 square"];
    const NAMES_EN: [&str; 4] = ["sine", "cosine", "damped sine", "square"];

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 48, accent);
    win.text_big(20, 12, ui::on_color(accent), ui::l("函数绘图", "Graph"));
    win.text(ui::cw() - 20 - ui::width(ui::l(NAMES_ZH[func as usize],
                                             NAMES_EN[func as usize])), 18,
             ui::on_color(accent),
             ui::l(NAMES_ZH[func as usize], NAMES_EN[func as usize]));

    /* 绘图区底与坐标轴 */
    win.fill(PX, PY, PW, PH, ui::card_bg());
    win.frame(PX, PY, PW, PH, ui::line());
    let midy = PY + PH / 2;
    win.fill(PX, midy, PW, 1, ui::line());
    for t in 1..8u32 {
        let x = PX + (PW as u32 * t / 8) as i16;
        win.fill(x, midy - 3, 1, 7, ui::line());
    }

    /* 曲线：逐像素列采样，相邻点用竖线连接。 */
    let mut prev = 0i16;
    for p in 0..PW as i32 {
        let y = (midy as i32 + f_at(func, p - PW as i32 / 2, zoom, phase)) as i16;
        if p == 0 {
            prev = y;
            continue;
        }
        let x = PX + p as i16;
        let (a, b) = if prev < y { (prev, y) } else { (y, prev) };
        if b - a <= 1 {
            win.fill(x, y, 1, 1, ui::good());
        } else {
            win.fill(x, a, 1, b - a + 1, ui::good());
        }
        prev = y;
    }

    win.text(16, CH - 44, ui::dim(),
             ui::l("左右键换函数 · 上下键缩放（当前 ×）",
                   "Left/Right func  Up/Down zoom"));
    let mut tb = ui::Buf::new();
    tb.clear().s("x").num(zoom);
    win.text(16, CH - 28, ui::dim(), tb.str());
    win.text(ui::cw() - 16 - ui::width(ui::l("R 随机相位 · Esc 退出",
                                             "R phase  Esc quit")),
             CH - 28, ui::dim(),
             ui::l("R 随机相位 · Esc 退出", "R phase  Esc quit"));
    win.invalidate();
}
