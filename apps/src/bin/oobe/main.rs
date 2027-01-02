//! Novus OS first-boot setup (OOBE).
//!
//! Runs in place of the login window on a persistent root that has no
//! account yet: the kernel only starts `session` there, and `session` used to
//! show a bare "首次启动：创建本地账户" form with two fields. This walks the
//! same first-run questions a desktop setup does - language, time zone,
//! appearance, the account - and creates the account last, because
//! `SESSION_OP_SETUP` starts the desktop as soon as it succeeds.
//!
//! Everything written here goes through real services: the language through
//! SYSINFO_REQ_LANG, the theme mode and accent through SYSINFO_REQ_THEME (the
//! same values the shell's quick settings read), the time zone through SYS_TZ,
//! and the account through SESSION_OP_SETUP.

#![no_main]
#![no_std]

use novus_apps::{ipc, lang, sinfo, sys, terms_text, ui, wm};

const KEY_BACK: u32 = wm::KEY_BACK;
const KEY_ENTER: u32 = wm::KEY_ENTER;
const KEY_TAB: u32 = wm::KEY_TAB;
const MOD_SHIFT: u8 = 0x01;
const MOD_CTRL: u8 = 0x02;
const MOD_ALT: u8 = 0x04;

const DESIGN_W: i16 = 780;
const DESIGN_H: i16 = 560;

/* Rail geometry, in design pixels. */
const RAIL_W: i16 = 224;
const CONTENT_X: i16 = 264;
const RIGHT_PAD: i16 = 24;

const STEPS: usize = 6;
const STEP_LABEL: [(&str, &str); STEPS] = [
    ("语言", "Language"),
    ("时区", "Time zone"),
    ("外观", "Appearance"),
    ("使用条款", "Terms of Use"),
    ("账户", "Account"),
    ("完成", "Finish"),
];
const STEP_COUNT: [(&str, &str); STEPS] = [
    ("第 1 步，共 6 步", "Step 1 of 6"),
    ("第 2 步，共 6 步", "Step 2 of 6"),
    ("第 3 步，共 6 步", "Step 3 of 6"),
    ("第 4 步，共 6 步", "Step 4 of 6"),
    ("第 5 步，共 6 步", "Step 5 of 6"),
    ("第 6 步，共 6 步", "Step 6 of 6"),
];
const STEP_TITLE: [(&str, &str); STEPS] = [
    ("选择界面语言", "Choose your language"),
    ("选择时区", "Choose your time zone"),
    ("选择外观", "Choose an appearance"),
    ("阅读并同意使用条款", "Read and accept the Terms of Use"),
    ("创建本地账户", "Create your local account"),
    ("一切就绪", "You are all set"),
];

/* How many terms clauses fit in the OOBE card at once. */
const TERMS_VISIBLE: usize = 7;

/* Accents offered on the appearance page. The first one is the stock accent;
 * the others are held here, not in the theme table, so picking one is an
 * override the way the settings swatches are. */
const ACCENTS: [u32; 5] = [0x2F6FED, 0x0F7B6C, 0x7A4FD0, 0xC0501E, 0xD4A017];

/* Common zones offered as one-click chips on the time-zone page. The ±
 * stepper above still reaches every whole-hour offset the kernel accepts;
 * these cover the cities most people pick, without forcing New York or
 * Los Angeles users to click minus ten or more times. */
const TZ_PRESETS: [(i64, &str, &str); 6] = [
    (8, "北京", "Beijing"),
    (9, "东京", "Tokyo"),
    (0, "伦敦", "London"),
    (1, "巴黎", "Paris"),
    (-5, "纽约", "New York"),
    (-8, "洛杉矶", "Los Angeles"),
];

struct State {
    step: usize,
    max_step: usize, /* furthest page reached; earlier pages stay clickable */
    tz: i64,    /* whole hours, -TZ_MAX .. +TZ_MAX, the range the kernel applies */
    tz_touched: bool, /* the user chose a zone; do not override it by language */
    mode: u8,   /* 0 light, 1 dark, 2 follow time */
    accent: u32,
    username: [u8; 32],
    user_len: usize,
    password: [u8; 64],
    pass_len: usize,
    confirm: [u8; 64],
    conf_len: usize,
    focus: u8,
    show_pass: bool,
    terms_accepted: bool,
    terms_scroll: usize,
    error: &'static str,
    err_rc: i64,
    err_rc2: i64,
}

/* Signed decimal for the status line. The wizard shows the kernel's return
 * code next to a failed setup so a bug report names the branch that refused
 * it instead of a bare "could not create the account". */
fn rc_text(v: i64, buf: &mut [u8; 12]) -> &str {
    let neg = v < 0;
    let mut n = if neg { (-v) as u64 } else { v as u64 };
    let mut i = buf.len();

    if n == 0 {
        i -= 1;
        buf[i] = b'0';
    }
    while n > 0 && i > 0 {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    if neg && i > 0 {
        i -= 1;
        buf[i] = b'-';
    }
    core::str::from_utf8(&buf[i..]).unwrap_or("?")
}

fn as_str(bytes: &[u8], len: usize) -> &str {
    core::str::from_utf8(&bytes[..len]).unwrap_or("")
}

fn add_char(buf: &mut [u8], len: &mut usize, key: u32, cap: usize) {
    if key < 0x20 || key > 0x10FFFF {
        return;
    }
    let Some(ch) = core::char::from_u32(key) else { return };
    let mut enc = [0u8; 4];
    let s = ch.encode_utf8(&mut enc);

    if *len + s.len() <= cap {
        buf[*len..*len + s.len()].copy_from_slice(s.as_bytes());
        *len += s.len();
    }
}

fn erase(buf: &mut [u8], len: &mut usize) {
    if *len > 0 {
        *len -= 1;
        while *len > 0 && (buf[*len] & 0xC0) == 0x80 {
            *len -= 1;
        }
        buf[*len] = 0;
    }
}

/* ---- geometry ---------------------------------------------------------- */

fn content_w() -> i16 {
    ui::cw() - ui::px(CONTENT_X) - ui::px(RIGHT_PAD)
}

fn row_y(i: usize) -> i16 {
    ui::px(104) + i as i16 * ui::px(64)
}

fn footer_y() -> i16 {
    ui::ch() - ui::px(56)
}

fn back_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), footer_y(), ui::px(104), ui::px(34))
}

fn next_rect() -> (i16, i16, i16, i16) {
    let w = ui::px(132);
    (ui::px(CONTENT_X) + content_w() - w, footer_y(), w, ui::px(34))
}

fn option_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), row_y(i), content_w(), ui::px(54))
}

/* Time-zone page: a large current-zone card with a whole-hour stepper,
 * followed by one-click common-city chips. The kernel shifts the display by
 * any offset in -RTC_TZ_MAX .. +RTC_TZ_MAX; the stepper reaches every one,
 * while the chips cover the cities people usually choose first. */
fn tz_box_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), ui::px(100), content_w(), ui::px(112))
}

fn tz_dec_rect() -> (i16, i16, i16, i16) {
    let (x, y, w, _) = tz_box_rect();

    (x + w - ui::px(118), y + ui::px(42), ui::px(48), ui::px(34))
}

fn tz_inc_rect() -> (i16, i16, i16, i16) {
    let (x, y, w, _) = tz_box_rect();

    (x + w - ui::px(60), y + ui::px(42), ui::px(48), ui::px(34))
}

fn tz_chip_rect(i: usize) -> (i16, i16, i16, i16) {
    let gap = ui::px(12);
    let cw = (content_w() - gap * 2) / 3;

    (ui::px(CONTENT_X) + (i % 3) as i16 * (cw + gap),
     ui::px(248) + (i / 3) as i16 * ui::px(68), cw, ui::px(58))
}

fn tz_label<'a>(hours: i64, buf: &'a mut [u8; 9]) -> &'a str {
    let n = novus_apps::tzfmt::format_hours(hours, &mut buf[..]).unwrap_or(0);

    core::str::from_utf8(&buf[..n]).unwrap_or("UTC")
}

fn tz_city(hours: i64) -> &'static str {
    for (h, zh, en) in TZ_PRESETS {
        if h == hours {
            return ui::l(zh, en);
        }
    }
    ui::l("自定义整点偏移", "Custom whole-hour offset")
}

fn accent_rect(i: usize) -> (i16, i16, i16, i16) {
    let d = ui::px(32);
    /* Below the three mode cards (row 2 ends at 286), under the "强调色"
     * caption. These used to sit at y=126, on top of the first card: the
     * swatches covered 浅色 and every swatch click also landed on that
     * card, so picking a colour silently also picked the light theme. */
    (ui::px(CONTENT_X) + 4 + i as i16 * ui::px(48),
     ui::px(336), d, d)
}

fn appearance_preview_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), ui::px(388), content_w(), ui::px(80))
}

fn field_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X) + ui::px(112), ui::px(126) + i as i16 * ui::px(52),
     ui::px(320), ui::px(32))
}

/* The account page's "show passwords" toggle, between the last field and
 * the validation hint. */
fn show_pass_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), ui::px(268), ui::px(170), ui::px(22))
}

/* Terms card, checkbox and page indicator. */
fn terms_box_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), ui::px(96), content_w(), ui::px(266))
}
fn terms_check_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X) + ui::px(16), ui::px(378), ui::px(22), ui::px(22))
}
fn terms_toggle_rect() -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), ui::px(372), ui::px(310), ui::px(32))
}

/* Summary rows are clickable shortcuts back to the page they describe. */
fn summary_row_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::px(CONTENT_X), ui::px(104) + i as i16 * ui::px(38),
     content_w(), ui::px(34))
}

/* Completed/visited rail pages stay clickable; future pages do not. */
fn rail_item_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::px(10), ui::px(150) + i as i16 * ui::px(38) - ui::px(6),
     ui::px(RAIL_W) - ui::px(20), ui::px(32))
}

/* ---- painting ---------------------------------------------------------- */

fn option(w: &mut wm::Win, i: usize, title: &str, sub: &str, sel: bool) {
    let (x, y, ww, hh) = option_rect(i);

    w.round_fill(x, y, ww, hh, 8, if sel { ui::row_sel() } else { ui::card_bg() });
    w.round_frame(x, y, ww, hh, 8, if sel { ui::accent() } else { ui::line() });
    if sel {
        w.round_fill(x + ui::px(10), y + ui::px(13), ui::px(3), hh - ui::px(26), 1,
                     ui::accent());
        w.text(x + ui::px(22), y + ui::px(10), ui::text(), title);
        if !sub.is_empty() {
            w.text(x + ui::px(22), y + ui::px(30), ui::dim(), sub);
        }
    } else {
        w.text(x + ui::px(18), y + ui::px(10), ui::text(), title);
        if !sub.is_empty() {
            w.text(x + ui::px(18), y + ui::px(30), ui::dim(), sub);
        }
    }
}

fn field(w: &mut wm::Win, i: usize, label: &str, value: &str, masked: bool,
         focused: bool) {
    let (x, y, ww, hh) = field_rect(i);
    let n = value.as_bytes().len().min(64);
    let stars = [b'*'; 64];
    let shown = if masked {
        core::str::from_utf8(&stars[..n]).unwrap_or("")
    } else {
        value
    };

    w.text(ui::px(CONTENT_X), y + ui::px(9), ui::dim(), label);
    w.fill(x, y, ww, hh, ui::bg());
    w.frame(x, y, ww, hh, if focused { ui::accent() } else { ui::line() });
    w.text(x + ui::px(8), y + ui::px(9), ui::text(), shown);
    if focused {
        /* The caret stands on the measured width of what the field already
         * holds (the same measure the terminal uses), so it lines up with the
         * proportional advances the WM paints instead of a 6 px cell. */
        let ink = ui::width(shown).max(0);

        w.fill(x + ui::px(8) + ink, y + ui::px(6), ui::px(2), hh - ui::px(12),
               ui::accent());
    }
}

fn draw_check(w: &mut wm::Win, x: i16, y: i16, color: u32) {
    /* The frame protocol has no diagonal primitive, so the tick is stepped
     * from short horizontal strokes. */
    w.shape(wm::OP_HLINE, x + ui::px(3), y + ui::px(8), ui::px(3), ui::px(2), color);
    w.shape(wm::OP_HLINE, x + ui::px(5), y + ui::px(10), ui::px(3), ui::px(2), color);
    w.shape(wm::OP_HLINE, x + ui::px(7), y + ui::px(12), ui::px(3), ui::px(2), color);
    w.shape(wm::OP_HLINE, x + ui::px(9), y + ui::px(10), ui::px(3), ui::px(2), color);
    w.shape(wm::OP_HLINE, x + ui::px(11), y + ui::px(8), ui::px(3), ui::px(2), color);
    w.shape(wm::OP_HLINE, x + ui::px(13), y + ui::px(6), ui::px(3), ui::px(2), color);
}

fn draw_preview(w: &mut wm::Win) {
    let (x, y, ww, hh) = appearance_preview_rect();

    w.round_fill(x, y, ww, hh, 8, ui::card_bg());
    w.round_frame(x, y, ww, hh, 8, ui::line());
    w.text(x + ui::px(14), y + ui::px(8), ui::dim(), ui::l("实时预览", "Live preview"));
    let dx = x + ui::px(14);
    let dy = y + ui::px(30);
    let dw = ww - ui::px(28);
    let dh = ui::px(36);

    w.round_fill(dx, dy, dw, dh, 5, ui::canvas());
    w.round_frame(dx, dy, dw, dh, 5, ui::line());
    let mx = dx + ui::px(10);
    let my = dy + ui::px(6);

    w.round_fill(mx, my, ui::px(150), ui::px(24), 4, ui::card_bg());
    w.round_frame(mx, my, ui::px(150), ui::px(24), 4, ui::line());
    w.round_fill(mx + ui::px(8), my + ui::px(6), ui::px(12), ui::px(12), 6, ui::accent());
    w.text(mx + ui::px(26), my + ui::px(5), ui::text(), ui::l("示例窗口", "Sample window"));
    w.round_fill(mx + ui::px(114), my + ui::px(7), ui::px(28), ui::px(10), 3, ui::accent());
    if dw > ui::px(250) {
        w.text(dx + ui::px(174), dy + ui::px(11), ui::dim(),
               ui::l("主题和强调色即时生效", "Theme and accent apply instantly"));
    }
}

fn footer_hint(st: &State) -> &'static str {
    match st.step {
        0 => ui::l("方向键选择语言 · Enter 继续", "Arrows select language · Enter continues"),
        1 => ui::l("←→ 微调 · ↑↓ 常用城市", "←→ fine-tune · ↑↓ common cities"),
        2 => ui::l("↑↓ 主题 · ←→ 强调色", "↑↓ theme · ←→ accent"),
        3 => ui::l("↑↓ 滚动条款 · 空格勾选", "↑↓ scroll terms · Space accepts"),
        4 => ui::l("Tab 切换输入框 · Enter 下一步", "Tab switches fields · Enter continues"),
        _ => ui::l("点击“更改”可返回调整", "Click Change to adjust"),
    }
}

fn draw_rail(w: &mut wm::Win, st: &State) {
    let ch = ui::ch();

    w.fill(0, 0, ui::px(RAIL_W), ch, ui::card_bg());
    w.fill(ui::px(RAIL_W) - 1, 0, 1, ch, ui::line());
    w.text(ui::px(24), ui::px(26), ui::text(), "Novus OS");
    w.text(ui::px(24), ui::px(46), ui::dim(), ui::l("首次设置", "First-run setup"));
    for i in 0..STEPS {
        let y = ui::px(150) + i as i16 * ui::px(38);
        let sel = i == st.step;
        let done = i < st.step;
        let visited = i <= st.max_step;

        if sel {
            w.round_fill(ui::px(14), y - ui::px(6), ui::px(RAIL_W) - ui::px(28),
                         ui::px(32), 6, ui::row_sel());
        }
        let dot = if sel { ui::accent() }
                  else if done { ui::good() }
                  else { ui::line() };
        w.round_fill(ui::px(28), y + ui::px(1), ui::px(18), ui::px(18), 9, dot);
        if done {
            draw_check(w, ui::px(28), y + ui::px(1), ui::on_color(dot));
        } else {
            let n = [b'1' + i as u8];
            w.text(ui::px(28) + ui::px(6), y + ui::px(4), ui::on_color(dot),
                   core::str::from_utf8(&n).unwrap_or(""));
        }
        w.text(ui::px(56), y + ui::px(4),
               if sel { ui::text() }
               else if visited { ui::dim() }
               else { ui::line() },
               ui::l(STEP_LABEL[i].0, STEP_LABEL[i].1));
    }
}

fn draw(w: &mut wm::Win, st: &State) {
    let cw = ui::cw();
    let ch = ui::ch();

    w.clear();
    w.fill(0, 0, cw, ch, ui::bg());
    draw_rail(w, st);

    w.text_big(ui::px(CONTENT_X), ui::px(26), ui::text(),
               ui::l(STEP_TITLE[st.step].0, STEP_TITLE[st.step].1));
    w.text(ui::px(CONTENT_X), ui::px(60), ui::dim(),
           ui::l(STEP_COUNT[st.step].0, STEP_COUNT[st.step].1));

    match st.step {
        0 => {
            let n = lang::pack_count();
            let cur = lang::get();
            for i in 0..n {
                option(w, i, lang::pack_native(i), language_desc(i as u32),
                       cur == i as u32);
            }
            let notes_y = row_y(n) + ui::px(4);
            w.text(ui::px(CONTENT_X), notes_y, ui::dim(),
                   ui::l("随时可以在设置里切换。", "You can change this later in Settings."));
            w.text(ui::px(CONTENT_X), notes_y + ui::px(24), ui::dim(),
                   ui::l("只需一两分钟；选择语言后会自动推荐相同时区的常用城市。",
                         "Takes a minute; picking a language also suggests a matching common time zone."));
        }
        1 => {
            /* Current-zone card with the whole-hour stepper. */
            let (bx, by, bw, bh) = tz_box_rect();
            let mut buf = [0u8; 9];
            let n = novus_apps::tzfmt::format_hours(st.tz, &mut buf).unwrap_or(0);

            w.round_fill(bx, by, bw, bh, 8, ui::card_bg());
            w.round_frame(bx, by, bw, bh, 8, ui::accent());
            w.text(bx + ui::px(16), by + ui::px(12), ui::dim(),
                   ui::l("当前时区（整点，UTC−14 … UTC+14）",
                         "Current zone (whole hours, UTC-14 to UTC+14)"));
            w.text_big(bx + ui::px(16), by + ui::px(34), ui::text(),
                       core::str::from_utf8(&buf[..n]).unwrap_or("UTC"));
            w.text(bx + ui::px(16), by + ui::px(80), ui::dim(), tz_city(st.tz));
            let (dx, dy, dw, dh) = tz_dec_rect();
            let (ix, iy, iw, ih) = tz_inc_rect();

            ui::ghost(w, dx, dy, dw, dh, "-");
            ui::ghost(w, ix, iy, iw, ih, "+");
            w.text(ui::px(CONTENT_X), ui::px(222), ui::dim(),
                   ui::l("常用时区", "Common time zones"));
            for i in 0..TZ_PRESETS.len() {
                let (h, _, _) = TZ_PRESETS[i];
                let (x, y, ww, hh) = tz_chip_rect(i);
                let sel = st.tz == h;
                let mut hbuf = [0u8; 9];
                let hn = novus_apps::tzfmt::format_hours(h, &mut hbuf).unwrap_or(0);

                w.round_fill(x, y, ww, hh, 8,
                             if sel { ui::row_sel() } else { ui::card_bg() });
                w.round_frame(x, y, ww, hh, 8,
                              if sel { ui::accent() } else { ui::line() });
                w.text(x + ui::px(12), y + ui::px(10),
                       if sel { ui::text() } else { ui::dim() },
                       ui::l(TZ_PRESETS[i].1, TZ_PRESETS[i].2));
                w.text(x + ui::px(12), y + ui::px(32), ui::dim(),
                       core::str::from_utf8(&hbuf[..hn]).unwrap_or("UTC"));
            }
            w.text(ui::px(CONTENT_X), ui::px(394), ui::dim(),
                   ui::l("时区只影响显示，不改变硬件时钟。",
                         "The zone changes the clock display, not the hardware clock."));
            w.text(ui::px(CONTENT_X), ui::px(416), ui::dim(),
                   ui::l("用 − / + 或 ← → 可按整点微调到任意时区。",
                         "Use - / + or ← → to fine-tune any whole-hour zone."));
        }
        2 => {
            option(w, 0, ui::l("浅色", "Light"), ui::l("白色窗口和浅色壁纸", "White windows, light wallpaper"),
                   st.mode == 0);
            option(w, 1, ui::l("深色", "Dark"), ui::l("深色窗口和深色壁纸", "Dark windows, dark wallpaper"),
                   st.mode == 1);
            option(w, 2, ui::l("跟随时间", "Automatic"), ui::l("按当地时间在浅色和深色之间切换",
                                                              "Switches with the local time of day"),
                   st.mode == 2);
            w.text(ui::px(CONTENT_X), ui::px(310), ui::dim(),
                   ui::l("强调色", "Accent colour"));
            for i in 0..ACCENTS.len() {
                let (x, y, d, _) = accent_rect(i);
                let sel = st.accent == ACCENTS[i];
                let r = (d / 2) as u8;

                w.round_fill(x, y, d, d, r, ACCENTS[i]);
                w.round_frame(x, y, d, d, r,
                              if sel { ui::text() } else { ui::line() });
                if sel {
                    let inner = d - ui::px(20);

                    w.round_fill(x + ui::px(10), y + ui::px(10), inner, inner,
                                 (inner / 2) as u8, ui::on_color(ACCENTS[i]));
                }
            }
            draw_preview(w);
        }
        3 => {
            let lines = terms_text::lines(lang::get());
            let max_scroll = lines.len().saturating_sub(TERMS_VISIBLE);
            let top = st.terms_scroll.min(max_scroll);
            let visible = TERMS_VISIBLE.min(lines.len().saturating_sub(top));
            let (bx, by, bw, bh) = terms_box_rect();
            w.round_fill(bx, by, bw, bh, 8, ui::card_bg());
            w.round_frame(bx, by, bw, bh, 8, ui::line());
            let mut i = 0usize;
            while i < TERMS_VISIBLE && top + i < lines.len() {
                w.text(bx + ui::px(16), by + ui::px(14) + i as i16 * ui::px(30),
                       ui::dim(), lines[top + i]);
                i += 1;
            }
            /* Scrollbar and page counter so the reader always knows how much
             * text is left instead of discovering it only by wheeling. */
            let vis = TERMS_VISIBLE.min(lines.len()).max(1);
            if lines.len() > TERMS_VISIBLE {
                let sx = bx + bw - ui::px(10);
                let sy = by + ui::px(14);
                let sw = ui::px(4);
                let sh = bh - ui::px(28);

                w.round_fill(sx, sy, sw, sh, 2, ui::line());
                let thumb_h = ((sh as i32 * vis as i32 / lines.len() as i32).max(12)) as i16;
                let span = (sh - thumb_h).max(0) as i32;
                let ty = sy + (span * top as i32 / max_scroll.max(1) as i32) as i16;

                w.round_fill(sx, ty, sw, thumb_h, 2, ui::accent());
            }
            let py = by + bh - ui::px(24);
            let mut b1 = [0u8; 12];
            let mut b2 = [0u8; 12];
            let mut b3 = [0u8; 12];
            let first = ui::fmt_u32((top + 1) as u32, &mut b1);
            let last = ui::fmt_u32((top + visible) as u32, &mut b2);
            let total = ui::fmt_u32(lines.len() as u32, &mut b3);
            let mut px = bx + ui::px(16);

            w.text(px, py, ui::dim(), first);
            px += ui::width(first);
            w.text(px, py, ui::dim(), "-");
            px += ui::width("-");
            w.text(px, py, ui::dim(), last);
            px += ui::width(last);
            w.text(px, py, ui::dim(), " / ");
            px += ui::width(" / ");
            w.text(px, py, ui::dim(), total);

            let (cx, cy, cw, ch) = terms_check_rect();
            w.round_fill(cx, cy, cw, ch, 5,
                         if st.terms_accepted { ui::accent() } else { ui::card_bg() });
            w.round_frame(cx, cy, cw, ch, 5,
                          if st.terms_accepted { ui::accent() } else { ui::line() });
            if st.terms_accepted {
                draw_check(w, cx, cy, ui::on_accent());
            }
            w.text(cx + ui::px(34), cy + ui::px(2), ui::text(),
                   ui::l("我已阅读并同意", "I have read and agree"));
            if !st.error.is_empty() {
                w.text(ui::px(CONTENT_X), ui::px(416), ui::danger(), st.error);
            } else {
                w.text(ui::px(CONTENT_X), ui::px(416), ui::dim(),
                       ui::l("滚轮或 ↑↓ 浏览条款，空格键勾选",
                             "Scroll or use ↑↓ to read the terms; Space accepts"));
            }
        }
        4 => {
            field(w, 0, ui::l("用户名", "User name"), as_str(&st.username, st.user_len),
                  false, st.focus == 0);
            field(w, 1, ui::l("密码", "Password"), as_str(&st.password, st.pass_len),
                  !st.show_pass, st.focus == 1);
            field(w, 2, ui::l("确认密码", "Confirm password"),
                  as_str(&st.confirm, st.conf_len), !st.show_pass, st.focus == 2);

            let (tx, ty, _, _) = show_pass_rect();
            let box_w = ui::px(18);

            w.round_fill(tx, ty + ui::px(2), box_w, box_w, 4,
                         if st.show_pass { ui::accent() } else { ui::card_bg() });
            w.round_frame(tx, ty + ui::px(2), box_w, box_w, 4,
                          if st.show_pass { ui::accent() } else { ui::line() });
            if st.show_pass {
                draw_check(w, tx, ty + ui::px(2), ui::on_accent());
            }
            w.text(tx + ui::px(26), ty + ui::px(4), ui::text(),
                   ui::l("显示密码", "Show passwords"));

            let mismatch = st.conf_len > 0 && (st.pass_len != st.conf_len
                || st.password[..st.pass_len] != st.confirm[..st.conf_len]);
            let hint_y = row_y(3) + ui::px(6);
            if !st.error.is_empty() {
                w.text(ui::px(CONTENT_X), hint_y, ui::danger(), st.error);
            } else if mismatch {
                w.text(ui::px(CONTENT_X), hint_y, ui::danger(),
                       ui::l("两次输入的密码不一致", "The two passwords do not match"));
            } else if st.pass_len >= 4 {
                w.text(ui::px(CONTENT_X), hint_y, ui::good(),
                       ui::l("密码长度已满足（至少 4 个字符），只保存在本机。",
                             "Password length is fine (at least 4 characters); stored on this machine only."));
            } else {
                w.text(ui::px(CONTENT_X), hint_y, ui::dim(),
                       ui::l("密码至少 4 个字符，只保存在本机。",
                             "At least 4 characters, stored on this machine only."));
            }
        }
        _ => {
            let mut tzbuf = [0u8; 9];
            let lines = [
                (ui::l("语言", "Language"), language_name()),
                (ui::l("时区", "Time zone"), tz_label(st.tz, &mut tzbuf)),
                (ui::l("外观", "Appearance"),
                 match st.mode {
                     0 => ui::l("浅色", "Light"),
                     1 => ui::l("深色", "Dark"),
                     /* "Follow the clock" was reported by its name only, so a
                      * wizard that went dark the moment a +08 time zone was
                      * chosen still claimed "Light" on the summary page. */
                     _ => {
                         if ui::is_dark() {
                             ui::l("跟随时间（当前深色）", "Automatic (dark now)")
                         } else {
                             ui::l("跟随时间（当前浅色）", "Automatic (light now)")
                         }
                     }
                 }),
                (ui::l("账户", "Account"), as_str(&st.username, st.user_len)),
            ];
            let change = ui::l("更改", "Change");
            for (i, (k, v)) in lines.iter().enumerate() {
                let y = ui::px(104) + i as i16 * ui::px(38);

                w.text(ui::px(CONTENT_X), y, ui::dim(), k);
                w.text(ui::px(CONTENT_X) + ui::px(120), y, ui::text(), v);
                if i == 1 {
                    let city = tz_city(st.tz);
                    w.text(ui::px(CONTENT_X) + ui::px(120) + ui::width(v) + ui::px(10), y,
                           ui::dim(), city);
                }
                if i == 2 {
                    let ax = ui::px(CONTENT_X) + ui::px(120) + ui::width(v) + ui::px(12);

                    w.round_fill(ax, y + ui::px(2), ui::px(12), ui::px(12), 6, st.accent);
                }
                let cwid = ui::width(change);
                w.text(ui::px(CONTENT_X) + content_w() - cwid - ui::px(6), y,
                       ui::accent(), change);
            }
            w.text(ui::px(CONTENT_X), ui::px(280), ui::dim(),
                   ui::l("点“更改”可返回调整；完成后创建账户并进入桌面。",
                         "Click Change to adjust; Finish creates the account and opens the desktop."));
            if !st.error.is_empty() {
                w.text(ui::px(CONTENT_X), ui::px(306), ui::danger(), st.error);
                if st.err_rc != 0 {
                    let mut buf = [0u8; 12];
                    let rc = rc_text(st.err_rc, &mut buf);
                    w.text(ui::px(CONTENT_X), ui::px(330), ui::dim(), rc);
                    let mut buf2 = [0u8; 12];
                    let p = rc_text(st.err_rc2, &mut buf2);
                    w.text(ui::px(CONTENT_X) + ui::px(60), ui::px(330), ui::dim(), p);
                }
            }
        }
    }

    if st.step > 0 {
        ui::ghost(w, back_rect().0, back_rect().1, back_rect().2, back_rect().3,
                  ui::l("上一步", "Back"));
    }
    ui::button(w, next_rect().0, next_rect().1, next_rect().2, next_rect().3,
               if st.step + 1 == STEPS { ui::l("完成并进入桌面", "Finish and sign in") }
               else { ui::l("下一步", "Next") },
               ui::accent());
    let hint = footer_hint(st);
    let hw = ui::width(hint);
    let left = if st.step > 0 {
        back_rect().0 + back_rect().2 + ui::px(12)
    } else {
        ui::px(CONTENT_X)
    };
    let right = next_rect().0 - ui::px(12);
    if left + hw <= right {
        w.text(left + (right - left - hw) / 2, footer_y() + ui::px(10),
               ui::dim(), hint);
    }
    w.invalidate();
}

/* ---- actions ----------------------------------------------------------- */

/* The name the account will carry, after the spaces a paste brings along are
 * dropped from both ends. Windows trims too, and a name that is only spaces is
 * not a name: the kernel would store it (it rejects control bytes and '/' but
 * has no opinion about a blank string), and the login screen would then need
 * two spaces typed exactly - an account nobody can be told about. */
fn trim_name(st: &mut State) {
    let mut s = 0usize;
    let mut e = st.user_len;

    while s < e && (st.username[s] == b' ' || st.username[s] == b'\t') {
        s += 1;
    }
    while e > s && (st.username[e - 1] == b' ' || st.username[e - 1] == b'\t') {
        e -= 1;
    }
    if s == e {
        st.user_len = 0;
        st.username[0] = 0;
        return;
    }
    if s > 0 {
        let n = e - s;

        for i in 0..n {
            st.username[i] = st.username[s + i];
        }
        st.user_len = n;
        st.username[n] = 0;
    } else {
        st.user_len = e;
        st.username[e] = 0;
    }
}

fn validate(st: &mut State) -> bool {
    st.error = "";
    trim_name(st);
    if st.user_len < 2 {
        st.error = ui::l("用户名至少 2 个字符", "Use at least 2 characters");
        return false;
    }
    /* The kernel's own rule (session.c username_valid): printable text that is
     * not a path separator. Said here so the wizard names the character
     * instead of letting the setup call fail with a number nobody can read. */
    let mut i = 0usize;

    while i < st.user_len {
        let c = st.username[i];

        if c == b'/' {
            st.error = ui::l("用户名不能包含 /", "The name cannot contain /");
            return false;
        }
        if c < 0x20 || c == 0x7f {
            st.error = ui::l("用户名不能包含控制字符", "The name cannot contain control characters");
            return false;
        }
        i += 1;
    }
    if st.pass_len < 4 {
        st.error = ui::l("密码至少 4 个字符", "Use at least 4 characters");
        return false;
    }
    if st.pass_len != st.conf_len
        || st.password[..st.pass_len] != st.confirm[..st.conf_len] {
        st.error = ui::l("两次输入的密码不一致", "The two passwords do not match");
        return false;
    }
    true
}

/* Returns true once the account exists. The kernel starts the desktop from
 * the setup call itself, so there is nothing left to launch here. */
fn create_account(st: &mut State) -> (bool, &'static str) {
    /* STATUS goes through session_handle before its caller gate, so it is a
     * transport probe: if this fails the service path itself is closed. */
    let probe = sys::session(0, &st.username, st.user_len, &st.password, st.pass_len);
    let rc = sys::session(1, &st.username, st.user_len, &st.password, st.pass_len);

    let (ok, msg, known) = match rc {
        0 => (true, "", true),
        -2 => (false, ui::l("账户已存在", "That account already exists"), true),
        /* The kernel's own guards for the request fields; the wizard now
         * rejects both before calling, so these two only answer a state the
         * front end cannot see (an unencodable byte from a pasted name). */
        -21 => (false, ui::l("用户名不被系统接受", "The system did not accept the user name"), true),
        -22 => (false, ui::l("密码不被系统接受", "The system did not accept the password"), true),
        -3 => (false, ui::l("尝试次数过多，请稍后再试", "Too many attempts, try later"), true),
        -4 => (false, ui::l("需要可写持久磁盘", "A writable persistent disk is required"), true),
        -24 => (false, ui::l("系统分区未挂载", "The system partition is not mounted"), true),
        -5 => (false, ui::l("拒绝访问，无法创建账户", "Access denied: cannot create the account"), true),
        -26 => (false, ui::l("无法创建账户目录", "Could not create the account directory"), true),
        -27 => (false, ui::l("账户文件写入失败", "Writing the account file failed"), true),
        -28 => (false, ui::l("无法创建账户文件", "Could not create the account file"), true),
        -29 => (false, ui::l("账户目录路径无效", "The account directory path does not resolve"), true),
        -30 => (false, ui::l("账户目录名过长", "The account directory name is too long"), true),
        -31 => (false, ui::l("文件系统不支持创建目录", "This filesystem cannot create directories"), true),
        -32 => (false, ui::l("创建目录被拒绝", "The filesystem refused to create the directory"), true),
        -33 => (false, ui::l("创建目录失败：参数", "Creating the directory failed before touching the disk"), true),
        -34 => (false, ui::l("系统分区未挂载", "The system partition is not mounted"), true),
        -35 => (false, ui::l("请先同意使用条款", "Please accept the Terms of Use first"), true),
        _ => (false, ui::l("创建失败，请查看系统日志", "Could not create the account; see the log"), false),
    };
    /* The number is a diagnostic, not something a person reads: it stays on
     * screen only for a code this build has no sentence for, where it is the
     * only information there is. */
    st.err_rc = if known { 0 } else { rc };
    st.err_rc2 = if known { 0 } else { probe };
    (ok, msg)
}

fn go_step(st: &mut State, step: usize) {
    st.step = step.min(STEPS - 1);
    if st.step > st.max_step {
        st.max_step = st.step;
    }
    st.error = "";
    st.err_rc = 0;
    st.err_rc2 = 0;
}

fn go_back(st: &mut State) {
    if st.step > 0 {
        go_step(st, st.step - 1);
    }
}

fn next(w: &mut wm::Win, st: &mut State, sys_port: u64) {
    match st.step {
        0 => {
            /* The language was applied when the card was clicked; advancing
             * must not touch it. This used to flip the language on "Next",
             * so picking 简体中文 and pressing 下一步 produced an English
             * wizard (seen in the first QEMU run of the guide). */
            go_step(st, 1);
        }
        1 => go_step(st, 2),
        2 => go_step(st, 3),
        3 => {
            if st.terms_accepted {
                /* Persist acceptance through the kernel's sysinfo service so
                 * SESSION_OP_SETUP will allow the account to be created. */
                if sys_port != 0 {
                    let _ = sinfo::accept_terms(sys_port);
                }
                go_step(st, 4);
            } else {
                st.error = ui::l("请先同意使用条款", "Please accept the Terms of Use first");
            }
        }
        4 => {
            if validate(st) {
                go_step(st, 5);
            }
        }
        _ => {
            let (ok, msg) = create_account(st);
            if ok {
                w.clear();
                w.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
                w.text(ui::px(32), ui::px(32), ui::text(),
                       ui::l("正在进入桌面…", "Starting the desktop…"));
                w.invalidate();
                sys::sleep_ticks(60);
                sys::exit(0);
            }
            st.error = msg;
        }
    }
}

/* Clamp to the kernel's range before calling it: past RTC_TZ_MAX `tz_set`
 * fails, and the wizard must not show an offset the clock is not actually
 * using. */
fn set_tz(st: &mut State, hours: i64) {
    let h = if hours < -novus_apps::tzfmt::TZ_MAX {
        -novus_apps::tzfmt::TZ_MAX
    } else if hours > novus_apps::tzfmt::TZ_MAX {
        novus_apps::tzfmt::TZ_MAX
    } else {
        hours
    };

    st.tz = h;
    sys::tz_set(h);
}

fn pick_tz(st: &mut State, hours: i64) {
    st.tz_touched = true;
    set_tz(st, hours);
}

/* One line per pack, written in the pack's own language so the choice is
 * readable before the interface switches. */
fn language_desc(lang_id: u32) -> &'static str {
    match lang_id {
        0 => "中文界面、中文应用文案",
        1 => "English interface and app captions",
        2 => "日本語のインターフェース",
        3 => "繁體中文介面與應用程式文案",
        _ => "Interface language",
    }
}

fn language_tz(lang_id: u32) -> i64 {
    match lang_id {
        0 | 3 => 8, /* Beijing / Taipei */
        2 => 9,     /* Tokyo */
        _ => 0,
    }
}

fn language_name() -> &'static str {
    let p = lang::pack_native(lang::get() as usize);
    if p.is_empty() { "简体中文" } else { p }
}

/* New users nearly always expect their language's home region on the
 * time-zone page: picking 简体中文 proposes Beijing (UTC+8), English proposes
 * UTC. Once they touch the zone control themselves this suggestion must never
 * overwrite their choice again. */
fn choose_lang(st: &mut State, lang_id: u32, sys_port: u64) {
    lang::set(lang_id);
    if sys_port != 0 {
        let _ = sinfo::set_lang(sys_port, lang_id);
    }
    if !st.tz_touched {
        set_tz(st, language_tz(lang_id));
    }
    st.error = "";
}

fn near_tz_index(hours: i64) -> usize {
    let mut best = 0usize;
    let mut best_d = i64::MAX;

    for i in 0..TZ_PRESETS.len() {
        let d = TZ_PRESETS[i].0 - hours;
        let d = if d < 0 { -d } else { d };

        if d < best_d {
            best_d = d;
            best = i;
        }
    }
    best
}

fn apply_theme(st: &mut State, sys_port: u64) {
    if sys_port != 0 {
        if let Some(t) = sinfo::set_theme(sys_port, sinfo::THEME_MODE, st.mode as u32) {
            ui::set_palette(t.resolved == 1);
        }
    }
}

fn apply_accent(st: &mut State, idx: usize, sys_port: u64) {
    let rgb = ACCENTS[idx.min(ACCENTS.len() - 1)];

    st.accent = rgb;
    if sys_port != 0 {
        if sinfo::set_theme(sys_port, sinfo::THEME_ACCENT, rgb).is_some() {
            ui::set_accent_rgb(rgb);
        }
    } else {
        ui::set_accent_rgb(rgb);
    }
}

fn accent_index(rgb: u32) -> usize {
    for i in 0..ACCENTS.len() {
        if ACCENTS[i] == rgb {
            return i;
        }
    }
    0
}

fn choose(w: &mut wm::Win, st: &mut State, x: i32, y: i32, sys_port: u64) {
    match st.step {
        0 => {
            for i in 0..lang::pack_count() {
                if ui::inside(option_rect(i), x, y) {
                    choose_lang(st, i as u32, sys_port);
                }
            }
        }
        1 => {
            for i in 0..TZ_PRESETS.len() {
                if ui::inside(tz_chip_rect(i), x, y) {
                    pick_tz(st, TZ_PRESETS[i].0);
                }
            }
            if ui::inside(tz_dec_rect(), x, y) {
                pick_tz(st, st.tz - 1);
            } else if ui::inside(tz_inc_rect(), x, y) {
                pick_tz(st, st.tz + 1);
            }
        }
        2 => {
            for i in 0..3 {
                if ui::inside(option_rect(i), x, y) {
                    st.mode = i as u8;
                    apply_theme(st, sys_port);
                }
            }
            for i in 0..ACCENTS.len() {
                if ui::inside(accent_rect(i), x, y) {
                    apply_accent(st, i, sys_port);
                }
            }
        }
        3 => {
            if ui::inside(terms_toggle_rect(), x, y) {
                st.terms_accepted = !st.terms_accepted;
                st.error = "";
            }
        }
        4 => {
            for i in 0..3 {
                if ui::inside(field_rect(i), x, y) {
                    st.focus = i as u8;
                }
            }
            if ui::inside(show_pass_rect(), x, y) {
                st.show_pass = !st.show_pass;
                st.error = "";
            }
        }
        5 => {
            /* Summary rows are shortcuts back to the page they describe. */
            for i in 0..4 {
                if ui::inside(summary_row_rect(i), x, y) {
                    go_step(st, match i {
                        0 => 0,
                        1 => 1,
                        2 => 2,
                        _ => 4,
                    });
                    break;
                }
            }
        }
        _ => {}
    }
    draw(w, st);
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] oobe up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let sys_port = ipc::lookup(sinfo::PORT_NAME).unwrap_or(0);
    let (wx, wy, cw, ch) = ui::window_size(sys_port, DESIGN_W, DESIGN_H);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H,
                                        ui::l("首次设置", "First-run setup")) else {
        sys::exit(2)
    };

    ui::set_layout(cw, ch, DESIGN_W, DESIGN_H);
    if sys_port != 0 {
        ui::init(sys_port);
    }
    /* The wizard used to snap the appearance choice to whatever the screen
     * looked like at launch, so passing through the page without touching it
     * silently turned "follow the clock" into a fixed light or dark mode -
     * and the summary could then disagree with the screen after a time zone
     * was picked. Start from the mode the system actually holds. */
    let theme_mode = if sys_port != 0 {
        sinfo::theme(sys_port).map(|t| t.mode).unwrap_or(sinfo::MODE_AUTO)
    } else {
        if ui::is_dark() { 1 } else { 0 }
    };
    /* The wizard holds SYS_TZ through UID_CAP_TIME (kernel/uid.c). A
     * refused read must not land in the offset as an errno. On a fresh
     * system the kernel clock starts at UTC; a Chinese first-run should
     * already propose Beijing so the user does not have to visit the time
     * zone page just to fix an 8-hour-wrong clock. */
    let mut initial_tz = sys::tz_hours().unwrap_or(0);
    if initial_tz == 0 {
        let want = language_tz(lang::get());
        if want != 0 {
            initial_tz = want;
            let _ = sys::tz_set(initial_tz);
        }
    }
    let mut st = State {
        step: 0,
        max_step: 0,
        tz: initial_tz,
        tz_touched: false,
        mode: if theme_mode <= sinfo::MODE_AUTO { theme_mode as u8 } else { 2 },
        accent: ui::accent(),
        username: [0; 32],
        user_len: 0,
        password: [0; 64],
        pass_len: 0,
        confirm: [0; 64],
        conf_len: 0,
        focus: 0,
        show_pass: false,
        terms_accepted: false,
        terms_scroll: 0,
        error: "",
        err_rc: 0,
        err_rc2: 0,
    };

    draw(&mut win, &st);
    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    /* The first run cannot be dismissed: no account means no
                     * desktop to fall back to. */
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let mut rail_hit = false;

                    for i in 0..STEPS {
                        if i <= st.max_step && ui::inside(rail_item_rect(i), m.x, m.y) {
                            go_step(&mut st, i);
                            rail_hit = true;
                            break;
                        }
                    }
                    if rail_hit {
                        draw(&mut win, &st);
                    } else if ui::inside(back_rect(), m.x, m.y) {
                        if st.step > 0 {
                            go_back(&mut st);
                        }
                        draw(&mut win, &st);
                    } else if ui::inside(next_rect(), m.x, m.y) {
                        next(&mut win, &mut st, sys_port);
                        draw(&mut win, &st);
                    } else {
                        choose(&mut win, &mut st, m.x, m.y, sys_port);
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL && st.step == 3 => {
                    let max = terms_text::lines(lang::get()).len()
                        .saturating_sub(TERMS_VISIBLE);
                    st.terms_scroll = if m.wheel > 0 {
                        st.terms_scroll.saturating_sub(3).min(max)
                    } else {
                        st.terms_scroll.saturating_add(3).min(max)
                    };
                    draw(&mut win, &st);
                }
                wm::Ev::Key(key, mods) => {
                    let alt = (mods & MOD_ALT) != 0;

                    if alt && key == wm::KEY_LEFT {
                        if st.step > 0 {
                            go_back(&mut st);
                        }
                    } else if alt && key == wm::KEY_RIGHT {
                        next(&mut win, &mut st, sys_port);
                    } else if alt {
                        /* Ignore other Alt chords instead of inserting them. */
                    } else if key == wm::KEY_ESC {
                        go_back(&mut st);
                    } else if st.step == 3 {
                        let max = terms_text::lines(lang::get()).len()
                            .saturating_sub(TERMS_VISIBLE);
                        match key {
                            wm::KEY_UP => st.terms_scroll = st.terms_scroll.saturating_sub(1).min(max),
                            wm::KEY_DOWN => st.terms_scroll = st.terms_scroll.saturating_add(1).min(max),
                            wm::KEY_PGUP => st.terms_scroll = st.terms_scroll.saturating_sub(TERMS_VISIBLE).min(max),
                            wm::KEY_PGDN => st.terms_scroll = st.terms_scroll.saturating_add(TERMS_VISIBLE).min(max),
                            wm::KEY_HOME => st.terms_scroll = 0,
                            wm::KEY_END => st.terms_scroll = max,
                            0x20 => { st.terms_accepted = !st.terms_accepted; st.error = ""; }
                            KEY_ENTER => next(&mut win, &mut st, sys_port),
                            _ => {}
                        }
                    } else if st.step == 4 {
                        match key {
                            KEY_ENTER => {
                                if st.focus < 2 {
                                    st.focus += 1;
                                } else {
                                    next(&mut win, &mut st, sys_port);
                                }
                            }
                            KEY_TAB => {
                                if (mods & MOD_SHIFT) != 0 {
                                    st.focus = (st.focus + 2) % 3;
                                } else {
                                    st.focus = (st.focus + 1) % 3;
                                }
                            }
                            wm::KEY_UP => st.focus = st.focus.saturating_sub(1),
                            wm::KEY_DOWN => if st.focus < 2 { st.focus += 1; },
                            KEY_BACK => {
                                match st.focus {
                                    0 => erase(&mut st.username, &mut st.user_len),
                                    1 => erase(&mut st.password, &mut st.pass_len),
                                    _ => erase(&mut st.confirm, &mut st.conf_len),
                                }
                                st.error = "";
                            }
                            _ if (mods & MOD_CTRL) == 0 => {
                                match st.focus {
                                    0 => add_char(&mut st.username, &mut st.user_len, key, 31),
                                    1 => add_char(&mut st.password, &mut st.pass_len, key, 63),
                                    _ => add_char(&mut st.confirm, &mut st.conf_len, key, 63),
                                }
                                st.error = "";
                            }
                            _ => {}
                        }
                    } else if st.step == 0 {
                        match key {
                            KEY_ENTER | KEY_TAB => next(&mut win, &mut st, sys_port),
                            wm::KEY_UP | wm::KEY_LEFT | wm::KEY_DOWN | wm::KEY_RIGHT => {
                                let n = lang::pack_count() as u32;
                                if n > 0 {
                                    let cur = lang::get().min(n - 1);
                                    let want = if key == wm::KEY_UP || key == wm::KEY_LEFT {
                                        (cur + n - 1) % n
                                    } else {
                                        (cur + 1) % n
                                    };

                                    if want != cur {
                                        choose_lang(&mut st, want, sys_port);
                                    }
                                }
                            }
                            _ => {}
                        }
                    } else if st.step == 1 {
                        match key {
                            KEY_ENTER | KEY_TAB => next(&mut win, &mut st, sys_port),
                            wm::KEY_LEFT => {
                                let h = st.tz - 1;
                                pick_tz(&mut st, h);
                            }
                            wm::KEY_RIGHT => {
                                let h = st.tz + 1;
                                pick_tz(&mut st, h);
                            }
                            wm::KEY_UP => {
                                let cur = near_tz_index(st.tz);
                                let prev = if cur == 0 { TZ_PRESETS.len() - 1 } else { cur - 1 };

                                pick_tz(&mut st, TZ_PRESETS[prev].0);
                            }
                            wm::KEY_DOWN => {
                                let cur = near_tz_index(st.tz);
                                let next_i = (cur + 1) % TZ_PRESETS.len();

                                pick_tz(&mut st, TZ_PRESETS[next_i].0);
                            }
                            _ => {}
                        }
                    } else if st.step == 2 {
                        match key {
                            KEY_ENTER | KEY_TAB => next(&mut win, &mut st, sys_port),
                            wm::KEY_UP => {
                                st.mode = st.mode.saturating_sub(1);
                                apply_theme(&mut st, sys_port);
                            }
                            wm::KEY_DOWN => {
                                if st.mode < 2 {
                                    st.mode += 1;
                                }
                                apply_theme(&mut st, sys_port);
                            }
                            wm::KEY_LEFT => {
                                let cur = accent_index(st.accent);
                                let prev = if cur == 0 { ACCENTS.len() - 1 } else { cur - 1 };

                                apply_accent(&mut st, prev, sys_port);
                            }
                            wm::KEY_RIGHT => {
                                let cur = accent_index(st.accent);
                                let next_i = (cur + 1) % ACCENTS.len();

                                apply_accent(&mut st, next_i, sys_port);
                            }
                            _ => {}
                        }
                    } else if st.step == 5 {
                        match key {
                            KEY_ENTER | KEY_TAB => next(&mut win, &mut st, sys_port),
                            _ => {}
                        }
                    }
                    draw(&mut win, &st);
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        draw(&mut win, &st);
                    }
                }
                _ => {}
            }
        }
        if sys_port != 0 && ui::poll(sys_port) {
            draw(&mut win, &st);
        }
        sys::sleep_ticks(1);
    }
}
