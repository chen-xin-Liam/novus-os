//! Novus OS - unified permission prompt (permdlg).
//!
//! A modal sheet raised by the kernel when an application first asks for
//! file, network or camera access (or explicitly calls SYS_PERM REQUEST).
//! One dialog handles every category and provides four choices: allow for
//! this session, always allow, deny once and always deny. The decision is
//! sent back through SYS_PERM DECIDE; the waiting application resumes in the
//! kernel service hander.

#![no_main]
#![no_std]

use novus_apps::{ipc, perm, perm_dialog, sys, ui, wm};

const DW: i16 = 560;
const DH: i16 = 360;

const _: () = {
    assert!(perm_dialog::KEY_ESC == wm::KEY_ESC);
    assert!(perm_dialog::KEY_LEFT == wm::KEY_LEFT);
    assert!(perm_dialog::KEY_RIGHT == wm::KEY_RIGHT);
    assert!(perm_dialog::KEY_TAB == wm::KEY_TAB);
    assert!(perm_dialog::KEY_ENTER == wm::KEY_ENTER);
    assert!(perm_dialog::MOD_SHIFT == 0x01);
};

fn but_x(i: usize) -> i16 {
    let bw = (ui::cw() - 40 - 3 * 8) / 4;
    20 + i as i16 * (bw + 8)
}

fn but_w() -> i16 {
    (ui::cw() - 40 - 3 * 8) / 4
}

fn button_rects() -> [(i16, i16, i16, i16); perm_dialog::BUTTON_COUNT] {
    let bw = but_w();
    let y = ui::ch() - 84;
    [
        (but_x(0), y, bw, 34),
        (but_x(1), y, bw, 34),
        (but_x(2), y, bw, 34),
        (but_x(3), y, bw, 34),
    ]
}

fn draw_button(w: &mut wm::Win, i: usize, decision: u32, selected: bool, accent: u32) {
    let (x, y, bw, bh) = button_rects()[i];
    let (zh, en) = perm_dialog::decision_labels(decision);
    let label = ui::l(zh, en);

    if decision == perm_dialog::ALLOW_ALWAYS {
        w.round_fill(x, y, bw, bh, 6, accent);
        let tw = ui::width(label);
        w.text(x + (bw - tw) / 2, y + 10, ui::on_color(accent), label);
    } else if decision == perm_dialog::DENY_ALWAYS {
        w.round_fill(x, y, bw, bh, 6, ui::card_bg());
        w.round_frame(x, y, bw, bh, 6, ui::danger());
        let tw = ui::width(label);
        w.text(x + (bw - tw) / 2, y + 10, ui::danger(), label);
    } else {
        w.round_fill(x, y, bw, bh, 6, ui::card_bg());
        w.round_frame(x, y, bw, bh, 6, ui::line());
        let tw = ui::width(label);
        w.text(x + (bw - tw) / 2, y + 10, ui::text(), label);
    }
    if selected {
        w.round_frame(x - 2, y - 2, bw + 4, bh + 4, 8, ui::accent());
    }
}

fn draw(win: &mut wm::Win, prompt: &perm::Prompt, selected: usize, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());

    let bits = perm_dialog::mask_bits(prompt.perm).max(1) as i16;
    let card_x: i16 = 20;
    let card_y: i16 = 84;
    let card_w: i16 = ui::cw() - 40;
    let card_h: i16 = bits * 44 + 12;

    /* Header: tile + title + requesting app. */
    let first_bit = if (prompt.perm & perm::PERM_FILE) != 0 {
        perm::PERM_FILE
    } else if (prompt.perm & perm::PERM_NET) != 0 {
        perm::PERM_NET
    } else if (prompt.perm & perm::PERM_CAMERA) != 0 {
        perm::PERM_CAMERA
    } else {
        0
    };
    let badge = if first_bit != 0 { perm_dialog::permission_color(first_bit) } else { accent };
    win.round_fill(24, 20, 46, 46, 10, badge);
    let tag = perm_dialog::permission_tag(first_bit);
    win.text_big(24 + (46 - ui::width_big(tag)) / 2, 31, ui::on_color(badge), tag);
    win.text(84, 20, ui::text(), ui::l("应用请求权限", "Permission request"));
    let app = prompt.app_str();
    let app = if app.is_empty() { "unknown" } else { app };
    let mut sub = ui::Buf::new();
    sub.s(ui::fit(app, 200));
    sub.s(" ");
    sub.s(ui::l("请求访问以下权限", "is requesting the following permission(s)"));
    win.text(84, 46, ui::dim(), sub.str());

    /* Permission card: one row per requested category. */
    ui::card(win, card_x, card_y, card_w, card_h);
    let mut y = card_y + 8;
    let mut i = 0usize;
    while i < perm::PERM_KIND_COUNT {
        let bit = perm_dialog::bit_at(i);
        if (prompt.perm & bit) != 0 {
            let color = perm_dialog::permission_color(bit);
            win.round_fill(card_x + 14, y + 6, 28, 28, 7, color);
            win.text(card_x + 14 + (28 - ui::width(perm_dialog::permission_tag(bit))) / 2,
                     y + 13, ui::on_color(color), perm_dialog::permission_tag(bit));
            let (tz, te) = perm_dialog::permission_title(bit);
            let (dz, de) = perm_dialog::permission_desc(bit);
            win.text(card_x + 52, y + 3, ui::text(), ui::l(tz, te));
            win.text(card_x + 52, y + 20, ui::dim(),
                     ui::fit(ui::l(dz, de), card_w - 66));
            y += 44;
        }
        i += 1;
    }

    /* Optional reason supplied by the requesting app or the shell. */
    let reason = prompt.reason_str();
    let reason_y = card_y + card_h + 14;
    if !reason.is_empty() && reason_y + 34 < ui::ch() - 88 {
        win.text(card_x + 4, reason_y, ui::dim(), ui::l("原因", "Reason"));
        win.text(card_x + 4, reason_y + 16, ui::text(),
                 ui::fit(reason, card_w - 8));
    }

    /* Four buttons. */
    let mut i = 0usize;
    while i < perm_dialog::BUTTON_COUNT {
        draw_button(win, i, i as u32, i == selected, accent);
        i += 1;
    }
    win.text(card_x + 4, ui::ch() - 34, ui::dim(),
             ui::l("←/→ 或 Tab 选择 · Enter 确认 · Esc 拒绝",
                   "←/→ or Tab to choose · Enter confirms · Esc denies"));
    win.invalidate();
}

fn run_prompt(wm_port: u64, sys_port: u64, prompt: &perm::Prompt) {
    let (x, y, cw, ch) = ui::window_size(sys_port, DW, DH);
    let Some(mut win) = wm::Win::create_ex(
        wm_port,
        x as i32,
        y as i32,
        cw as i32 + 2,
        ch as i32 + wm::FRAME_H,
        ui::l("权限请求", "Permission request"),
        wm::CREATE_MODAL,
    ) else {
        let _ = perm::decide(prompt.id, perm_dialog::DENY_ONCE);
        return;
    };
    ui::set_layout(cw, ch, DW, DH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut selected = perm_dialog::DEFAULT_SELECTED;
    let mut chosen: Option<u32> = None;

    draw(&mut win, prompt, selected, accent);

    while chosen.is_none() {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    chosen = Some(perm_dialog::DENY_ONCE);
                }
                wm::Ev::Key(k, mods) => {
                    if let Some(d) = perm_dialog::handle_key(k, mods, &mut selected) {
                        chosen = Some(d);
                    } else {
                        draw(&mut win, prompt, selected, accent);
                    }
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(i) = perm_dialog::hit_button(m.x, m.y, &button_rects()) {
                        selected = i as usize;
                        draw(&mut win, prompt, selected, accent);
                        chosen = Some(i);
                    }
                }
                _ => {}
            }
        }
        if chosen.is_none() {
            match perm::prompt_state(prompt.id) {
                Ok(s) if s == perm::PROMPT_PENDING => {}
                _ => break, /* cancelled by timeout or answered elsewhere */
            }
            if ui::poll(sys_port) {
                accent = ui::accent();
                draw(&mut win, prompt, selected, accent);
            }
            sys::sleep_ticks(1);
        }
    }
    if let Some(d) = chosen {
        let _ = perm::decide(prompt.id, d);
    }
    win.destroy();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] permdlg up\n");
    let wm_port = ipc::lookup(wm::PORT_NAME);
    let sys_port = ipc::lookup(novus_apps::sinfo::PORT_NAME);
    let (Some(wm_port), Some(sys_port)) = (wm_port, sys_port) else {
        /* Console/server session without a compositor: there is no way to
         * present the sheet, so deny the pending request immediately instead
         * of leaving the caller to wait for its timeout. */
        let mut p = perm::Prompt::zeroed();
        if let Ok(true) = perm::poll(&mut p) {
            let _ = perm::decide(p.id, perm_dialog::DENY_ONCE);
        }
        sys::exit(1);
    };

    loop {
        let mut prompt = perm::Prompt::zeroed();
        match perm::poll(&mut prompt) {
            Ok(true) => {
                run_prompt(wm_port, sys_port, &prompt);
            }
            Ok(false) => {
                /* Nothing pending: wait a tick and re-check twice so a request
                 * that arrived while the sheet was being destroyed is picked
                 * up before this short-lived helper exits. The kernel also
                 * re-kicks the dialog periodically while a wait is active. */
                sys::sleep_ticks(2);
                let mut again = perm::Prompt::zeroed();
                match perm::poll(&mut again) {
                    Ok(true) => {
                        run_prompt(wm_port, sys_port, &again);
                    }
                    Ok(false) => break,
                    Err(_) => {
                        sys::sleep_ticks(2);
                    }
                }
            }
            Err(_) => {
                sys::sleep_ticks(4);
            }
        }
    }
    sys::exit(0);
}
