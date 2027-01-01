//! Novus OS - BMI 计算器（软件全家桶新增）。
//!
//! 体重(kg) ←→、身高(cm) ↑↓，BMI = kg / m²（×100 定点显示）。
//! 分类：偏瘦 <18.5 / 正常 18.5-24 / 超重 24-28 / 肥胖 ≥28（中国
//! 成人标准），结果条颜色随分类变化。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 380;
const CH: i16 = 240;

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] bmi up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("BMI 计算器", "BMI"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut weight_kg_x100: u32 = 6500; /* 65.00 kg */
    let mut height_cm: u32 = 170;

    draw(&mut win, accent, weight_kg_x100, height_cm);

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
                    } else if k == wm::KEY_RIGHT {
                        weight_kg_x100 = (weight_kg_x100 + 100).min(30000);
                        redraw = true;
                    } else if k == wm::KEY_LEFT {
                        weight_kg_x100 = weight_kg_x100.saturating_sub(100).max(1000);
                        redraw = true;
                    } else if k == wm::KEY_UP {
                        height_cm = (height_cm + 1).min(220);
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        height_cm = height_cm.saturating_sub(1).max(80);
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
            draw(&mut win, accent, weight_kg_x100, height_cm);
        }
        sys::sleep_ticks(1);
    }
}

fn draw(win: &mut wm::Win, accent: u32, weight_kg_x100: u32, height_cm: u32) {
    /* BMI = kg / m² = (kg*10000) / cm²  ×100 显示两位小数。 */
    let h2 = height_cm as u64 * height_cm as u64;
    let bmi_x100 = if h2 == 0 {
        0u64
    } else {
        weight_kg_x100 as u64 * 10000 * 100 / (h2 * 100)
    };
    let cat = if bmi_x100 < 1850 {
        (ui::l("偏瘦", "Underweight"), 0x42A5F5)
    } else if bmi_x100 < 2400 {
        (ui::l("正常", "Normal"), 0x43A047)
    } else if bmi_x100 < 2800 {
        (ui::l("超重", "Overweight"), 0xFB8C00)
    } else {
        (ui::l("肥胖", "Obese"), ui::danger())
    };

    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 68, accent);
    win.text_big(20, 20, ui::on_color(accent), ui::l("BMI 计算器", "BMI"));
    win.text(20, 52, ui::on_color(accent),
             ui::l("←→ 体重 ±1kg · ↑↓ 身高 ±1cm · Esc 退出",
                   "L/R weight  Up/Down height  Esc quit"));

    ui::card(win, 16, 84, ui::cw() - 32, 56);
    let mut wb = [0u8; 12];
    let ws = ui::fmt_u32(weight_kg_x100 / 100, &mut wb);
    let mut hb = [0u8; 12];
    let hs = ui::fmt_u32(height_cm, &mut hb);
    win.text(28, 94, ui::dim(), ui::l("体重", "Weight"));
    win.text(110, 94, ui::text(),
             ui::fit(ws, 60));
    win.text(28, 116, ui::dim(), ui::l("身高", "Height"));
    win.text(110, 116, ui::text(), hs);
    win.text(170, 94, ui::dim(), "kg");
    win.text(170, 116, ui::dim(), "cm");

    ui::card(win, 16, 152, ui::cw() - 32, 60);
    win.text(28, 162, ui::dim(), "BMI");
    let mut b = ui::Buf::new();
    b.num((bmi_x100 / 100) as u32).s(".").num((bmi_x100 % 100) as u32);
    win.text_big(70, 178, ui::text(), b.str());
    win.fill(170, 176, 90, 30, cat.1);
    win.text(182, 184, ui::on_color(cat.1), cat.0);
    win.invalidate();
}
