//! Novus OS - 密码生成器（软件全家桶新增）。
//!
//! 本地 LCG（熵源：调度器单调 tick ^ 按键计数）生成随机密码：上下键
//! 调整字符集（数字 / 大小写+数字 / 全字符），左右键调整长度 8..32，
//! 空格重新生成；强度条按长度与字符类别数显示。Esc 退出。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 300;
const DIGITS: &[u8] = b"0123456789";
const LOWER: &[u8] = b"abcdefghijklmnopqrstuvwxyz";
const UPPER: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZ";
const SYMBOLS: &[u8] = b"!@#$%^&*()-_=+[]{};:,.?/";

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] password up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("密码生成器", "Passwords"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut len = 16u32;
    let mut class = 2u32; /* 0 数字 1 大小写+数字 2 +符号 */
    let mut entropy: u64 = sys::sleep_ticks(0) as u64 | 1;
    let mut presses: u64 = 0;
    let mut pwd = ui::Buf::new();
    let mut have = false;
    generate(len, class, &mut entropy, &mut pwd);
    have = true;

    draw(&mut win, accent, len, class, pwd.str(), have);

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
                    presses = presses.wrapping_add(1);
                    entropy = entropy
                        .wrapping_mul(6364136223846793005)
                        .wrapping_add((k32 as u64) << (presses % 17) | 1);
                    if k32 == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    } else if k32 == wm::KEY_LEFT && len > 8 {
                        len -= 2;
                        redraw = true;
                    } else if k32 == wm::KEY_RIGHT && len < 32 {
                        len += 2;
                        redraw = true;
                    } else if k32 == wm::KEY_UP && class < 2 {
                        class += 1;
                        redraw = true;
                    } else if k32 == wm::KEY_DOWN && class > 0 {
                        class -= 1;
                        redraw = true;
                    } else if k32 == b' ' as u32 || k32 == wm::KEY_ENTER {
                        generate(len, class, &mut entropy, &mut pwd);
                        have = true;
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
            draw(&mut win, accent, len, class, pwd.str(), have);
        }
        sys::sleep_ticks(1);
    }
}

fn charset(class: u32) -> ([&'static [u8]; 4], usize) {
    match class {
        0 => ([DIGITS, DIGITS, DIGITS, DIGITS], 1),
        1 => ([LOWER, UPPER, DIGITS, DIGITS], 3),
        _ => ([LOWER, UPPER, DIGITS, SYMBOLS], 4),
    }
}

fn generate(len: u32, class: u32, entropy: &mut u64, out: &mut ui::Buf) {
    let (sets, kinds) = charset(class);
    out.clear();
    for i in 0..len as usize {
        /* 每位从四组字符表等概率取（最后一组与前三组相同时等价重复），
         * 再对组内取模，组合分布足够均匀用于口令。 */
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        let g = ((*entropy >> 33) as usize) % kinds;
        *entropy = entropy
            .wrapping_mul(6364136223846793005)
            .wrapping_add((*entropy >> 7) | 1);
        let set = sets[g];
        let j = ((*entropy >> 33) as usize) % set.len();
        out.byte(set[j]);
        if i + 1 == len as usize {
            break;
        }
    }
}

/* 强度 0..5：长度与字符类别数共同决定。 */
fn strength(len: u32, class: u32) -> u32 {
    let mut s = match class {
        0 => 1,
        1 => 2,
        _ => 3,
    };
    if len >= 12 {
        s += 1;
    }
    if len >= 20 {
        s += 1;
    }
    s
}

fn draw(win: &mut wm::Win, accent: u32, len: u32, class: u32, pwd: &str,
        have: bool) {
    let mut tb = ui::Buf::new();
    let class_names: [&str; 3] = [
        ui::l("数字 0-9", "Digits 0-9"),
        ui::l("大小写 + 数字", "Letters + digits"),
        ui::l("大小写 + 数字 + 符号", "Letters + digits + symbols"),
    ];

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 48, accent);
    win.text_big(20, 12, ui::on_color(accent), ui::l("密码生成器", "Passwords"));

    /* 长度行 */
    ui::card(win, 16, 64, ui::cw() - 32, 44);
    win.text(28, 78, ui::dim(), ui::l("长度", "Length"));
    tb.clear().num(len);
    win.text_big(96, 70, ui::text(), tb.str());
    win.fill(150, 82, (len as i16) * 5, 6, accent);

    /* 字符集行 */
    ui::card(win, 16, 114, ui::cw() - 32, 44);
    win.text(28, 128, ui::dim(), ui::l("字符集", "Charset"));
    win.text(96, 128, ui::text(), class_names[class as usize]);

    /* 密码框 */
    ui::card(win, 16, 164, ui::cw() - 32, 52);
    if have {
        let shown = ui::fit(pwd, ui::cw() - 48);
        win.text_big(28, 176, ui::good(), shown);
    } else {
        win.text(28, 176, ui::dim(),
                 ui::l("按空格生成", "Press space to generate"));
    }

    /* 强度条 */
    let s = strength(len, class);
    for b in 0..5u32 {
        let color = if (b as u32) < s {
            if s <= 2 { ui::danger() } else if s == 3 { ui::warn() } else { ui::good() }
        } else {
            ui::subtle()
        };
        win.fill(28 + b as i16 * 26, 228, 20, 8, color);
    }
    let strength_txt: [&str; 6] = [
        ui::l("极弱", "Very weak"),
        ui::l("弱", "Weak"),
        ui::l("一般", "Fair"),
        ui::l("良好", "Good"),
        ui::l("强", "Strong"),
        ui::l("极强", "Excellent"),
    ];
    win.text(28, 242, ui::dim(), strength_txt[s as usize]);

    win.text(16, CH - 22, ui::dim(),
             ui::l("左右长度 · 上下字符集 · 空格生成 · Esc 退出",
                   "Left/Right len  Up/Down charset  Space gen  Esc quit"));
    win.invalidate();
}
