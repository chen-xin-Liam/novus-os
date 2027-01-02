//! Novus OS - settings (M9).
//!
//! A Windows 11 style settings window: a narrow navigation rail on the left
//! (系统 / 个性化 / 应用 / 关于) and card content on the right. Everything
//! here is real: the accent and the wallpaper are kernel theme values (the
//! WM and the shell repaint from them), the running-application list comes
//! from the scheduler through sysinfo, and "结束任务" calls a real
//! scheduler kill.
//!
//! Nothing is persisted - the filesystem is read-only - so a reboot brings
//! back the defaults. The About page says so rather than pretending.

#![no_std]
#![no_main]

use novus_apps::{ipc, lang, sinfo, sys, ui, wm};

const LANGUAGE_Y: i16 = 108;
const THEME_Y: i16 = 182;
const ACCENT_Y: i16 = 264;
const WALLPAPER_Y: i16 = 396;
/* Twelve previews, four per row. The pitch has to stay at 52: a row is a
 * 34 px preview plus its 4 px gap plus the 12 px caption, so 62 pushed the
 * third caption to y=570 - four px past the card's bottom edge and sixteen
 * past the footer rule, which the card is already sitting on. */
const WALLPAPER_ROW: i16 = 52;
/* The wallpaper card ends at 562 once the third row fits; the footer rule
 * sits at design height - 34, so the canvas has to be 604 instead of 584
 * for the card to clear it. */
const DESIGN_W: i16 = 720;
const DESIGN_H: i16 = 604;


const DANGER: u32 = 0x00C42B1C;

/* Eight accents: the four from M8 plus four more so the grid is 2x4 like
 * the Windows colour picker. */
const PRESETS: [u32; 8] = [
    0x000067C0, 0x00107C10, 0x00B45309, 0x007C3AED,
    0x00C42B1C, 0x000E7490, 0x00BE185D, 0x004B5563,
];
const PRESET_NAMES: [&str; 8] = ["蓝", "绿", "琥珀", "紫", "红", "青", "玫瑰", "石墨"];

/* Wallpaper presets, index i must match the kernel's paper table in
 * graphics/nd_theme.c (and the photo order in nd_wallpaper.c). These are
 * the light-mode colours: the preview is a two-band stand-in for the
 * photo, so it has to use the same top/bottom pair the shell's quick
 * settings swatch samples. The old table was one revision behind - its
 * first seven entries mapped to wallpapers 5..11 - which is why the
 * previews looked colour-shifted. */
const PAPERS: [(u32, u32); 12] = [
    (0x001B2736, 0x00060A12),
    (0x00171A22, 0x0006070B),
    (0x001D2C42, 0x000A111C),
    (0x00181B23, 0x0007080C),
    (0x00F2F2F0, 0x00E2E6ED),
    (0x00BFE3C1, 0x0025657D),
    (0x003499E4, 0x006FA5CE),
    (0x005B6D80, 0x002B4308),
    (0x00813562, 0x007A1D74),
    (0x00CC7505, 0x0030221D),
    (0x00733641, 0x007E475F),
    (0x004991B2, 0x002A4453),
];
const PAPER_NAMES: [&str; 12] = [
    "极夜", "光环", "层岩", "格栅", "白昼", "青野",
    "海岸", "梯田", "紫夜", "沙丘", "暮色", "远山",
];

const APPS: [&str; 4] = ["fileman", "taskman", "settings", "devmgmt"];
const APP_NAMES: [&str; 4] = ["文件管理器", "任务管理器", "设置", "设备管理器"];

const MAX_ROWS: usize = 8;

#[derive(Clone, Copy, PartialEq)]
enum Page {
    System,
    Time,
    Look,
    Apps,
    Hotkeys,
    Notify,
    Touch,
    Update,
    About,
}

const PAGES: [Page; 9] = [
    Page::System,
    Page::Time,
    Page::Look,
    Page::Apps,
    Page::Hotkeys,
    Page::Notify,
    Page::Touch,
    Page::Update,
    Page::About,
];
const PAGE_NAMES: [&str; 9] = ["系统", "时间", "个性化", "应用", "快捷键", "通知", "触控", "更新", "关于"];
const PAGE_SUB: [&str; 9] = [
    "设备信息与实时资源",
    "时钟、日期与时区",
    "颜色与应用外观",
    "内置应用的运行状态",
    "自定义全局快捷键与冲突检测",
    "应用弹窗、历史记录与权限",
    "触摸屏手势、方向与平板适配",
    "系统与应用更新",
    "版本与实现说明",
];

/// Index into the three per-page tables above. Deriving it once keeps the
/// title, the subtitle and the rail from drifting apart when a page is added -
/// before this, adding "时间" meant editing three parallel `match` blocks that
/// each had to be renumbered by hand.
fn page_index(p: Page) -> usize {
    match p {
        Page::System => 0,
        Page::Time => 1,
        Page::Look => 2,
        Page::Apps => 3,
        Page::Hotkeys => 4,
        Page::Notify => 5,
        Page::Touch => 6,
        Page::Update => 7,
        Page::About => 8,
    }
}

fn touch_defaults() -> sinfo::Touch {
    sinfo::Touch {
        version: 1,
        status: 0,
        flags: sinfo::TOUCH_F_ENABLED | sinfo::TOUCH_F_SCROLL
            | sinfo::TOUCH_F_PINCH | sinfo::TOUCH_F_EDGE,
        orientation: 0,
        invert: 0,
        long_press_ms: 500,
        tap_slop: 14,
        swipe_threshold: 56,
        edge_width: 24,
        scroll_step: 28,
        pinch_step: 24,
        screens: 0,
        pads: 0,
        frames: 0,
        active_contacts: 0,
        max_contacts: 0,
        taps: 0,
        long_presses: 0,
        drags: 0,
        swipes: 0,
        scroll_notches: 0,
        pinch_notches: 0,
        edge_backs: 0,
        edge_forwards: 0,
        two_finger_taps: 0,
    }
}

// Freeze the selected UUID while the list can change. Never use the row
// index a second time after asking the user for confirmation.
#[derive(Clone, Copy)]
enum UpdateAction {
    Remote([u8; 8]),
    Local,
    Rollback,
}

const LOCAL_UPDATE: &str = "/media/usb0/system.novu";

struct State {
    page: Page,
    help_from: Option<Page>,
    accent: u32,
    wallpaper: u32,
    mode: u32,
    displays: sinfo::Display,
    st: sinfo::Stats,
    tasks: [sinfo::TaskRec; MAX_ROWS],
    n_tasks: usize,
    hover: (i16, i16),
    confirm_pid: u64,
    confirm_left: u32,
    note: &'static str,
    /// Second shown on the "时间" page by the last repaint, so the ticker
    /// below only repaints when the clock face actually changes.
    last_sec: u8,
    install_ok: bool,
    svc: i64,
    updates: [sys::UpdateInfo; MAX_ROWS],
    n_updates: usize,
    pending_update: Option<UpdateAction>,
    hk: Option<sinfo::Hotkeys>,
    hk_capture: Option<u8>,
    notify_perm: [sinfo::NotifyPerm; sinfo::NOTIFY_APP_MAX],
    n_notify: usize,
    notify_unread: u32,
    notify_total: u32,
    notify_version: u32,
    touch: sinfo::Touch,
}

fn state_name(s: u8) -> &'static str {
    match s {
        1 => "就绪",
        2 => "运行",
        3 => "退出",
        4 => "等待",
        _ => "空闲",
    }
}


/* ---- drawing primitives ------------------------------------------------ */

fn card(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16, title: &str) {
    w.round_fill(x, y, cw, ch, 10, ui::card_bg());
    w.round_frame(x, y, cw, ch, 10, ui::line());
    w.text(x + 14, y + 12, ui::text(), title);
}

/// One "label ... value" line inside a card.
fn kv(w: &mut wm::Win, x: i16, y: i16, key: &str, value: &str) {
    w.text(x, y, ui::dim(), key);
    w.text(x + 96, y, ui::text(), value);
}

/// A 1 px outlined bar with a filled fraction, used for memory.
fn meter(w: &mut wm::Win, x: i16, y: i16, mw: i16, pct: i16, color: u32) {
    w.fill(x, y, mw, 10, ui::line());
    w.fill(x, y, mw * pct / 100, 10, color);
}

fn button(w: &mut wm::Win, x: i16, y: i16, bw: i16, bh: i16, label: &str, accent: u32,
          dim: bool, danger: bool) {
    let fg = if dim { ui::dim() } else { ui::text() };
    let edge = if danger { DANGER } else if dim { ui::line() } else { accent };

    w.fill(x, y, bw, bh, if dim { ui::card_bg() } else { ui::row_sel() });
    w.frame(x, y, bw, bh, edge);
    w.text(x + 8, y + (bh - 14) / 2, fg, label);
}

/* A page glyph for the navigation rail. Every rail row used to be preceded by
 * a plain filled square, so the five sections were indistinguishable at a
 * glance: the only thing telling them apart was the colour, which also happens
 * to be the selection state. These are drawn from the same axis-aligned
 * primitives the rest of the window uses (apps cannot blit the shell's ICO
 * artwork), in a 14 px box that fits the rail's 42 px pitch. */
fn nav_glyph(w: &mut wm::Win, x: i16, y: i16, page: Page, c: u32) {
    let g = ui::px(14);
    /* Tenths of the glyph box: `px()` rounds the box down to 10 at the scale
     * this window gets, so absolute offsets would collapse onto each other. */
    let at = |t: i16| -> i16 { y + g * t / 10 };
    let cx = x + g / 2;
    let cy = at(5);

    match page {
        Page::System => {
            /* Monitor: screen, then a centred stand. */
            w.round_frame(x, y, g, at(7) - y, 1, c);
            w.fill(cx - 1, at(7), 2, at(9) - at(7), c);
            w.shape(wm::OP_HLINE, cx - g * 3 / 10, at(9), g * 7 / 10, 1, c);
        }
        Page::Time => {
            /* Clock: the ring plus an hour hand pointing up and a minute hand
             * pointing right, both from the centre. */
            w.shape(wm::OP_CIRCLE, cx, cy, g * 4 / 10, 1, c);
            w.shape(wm::OP_VLINE, cx, cy - g * 3 / 10, 0, g * 3 / 10, c);
            w.shape(wm::OP_HLINE, cx, cy, g * 3 / 10, 1, c);
        }
        Page::Look => {
            /* Sun: the brightness the appearance page controls. OP_CIRCLE
             * takes a centre and a radius (not a box), and OP_VLINE a length. */
            let r = g * 3 / 10;
            let ray = g * 2 / 10;

            w.shape(wm::OP_CIRCLE, cx, cy, r, 1, c);
            w.shape(wm::OP_HLINE, x, cy, ray, 1, c);
            w.shape(wm::OP_HLINE, x + g - ray, cy, ray, 1, c);
            w.shape(wm::OP_VLINE, cx, y, 0, ray, c);
            w.shape(wm::OP_VLINE, cx, at(10) - ray, 0, ray, c);
        }
        Page::Apps => {
            /* Four tiles, the grid every app launcher uses. */
            let t = g * 4 / 10;
            let s = g * 5 / 10;

            w.fill(x, y, t, t, c);
            w.fill(x + s, y, t, t, c);
            w.fill(x, y + s, t, t, c);
            w.fill(x + s, y + s, t, t, c);
        }
        Page::Hotkeys => {
            /* Keyboard: body outline, two keys and a space bar. */
            let k = g / 6;

            w.round_frame(x, y, g, at(7) - y, 1, c);
            w.fill(x + g / 5, y + g / 4, k, k, c);
            w.fill(x + g / 2, y + g / 4, k, k, c);
            w.fill(x + g / 5, at(5), g * 2 / 5, k, c);
        }

        Page::Notify => {
            /* Bell: dome, flared base and clapper. */
            let r = g * 3 / 10;

            w.shape(wm::OP_CIRCLE, cx, cy - 1, r, 1, c);
            w.fill(cx - r - 1, at(7), g * 8 / 10 + 2, 1, c);
            w.fill(cx - 1, at(8), 2, 2, c);
        }
        Page::Touch => {
            /* Tablet: rounded panel with a home bar underneath. */
            w.round_frame(x, y, g, at(8) - y, 2, c);
            w.shape(wm::OP_HLINE, cx - g * 2 / 10, at(9), g * 4 / 10, 1, c);
        }
        Page::Update => {
            /* Download arrow: a stem over a head that narrows to the point. */
            w.shape(wm::OP_VLINE, cx, at(1), 0, at(4) - at(1), c);
            w.shape(wm::OP_HLINE, cx - g * 9 / 20, at(4), g * 9 / 10, 1, c);
            w.shape(wm::OP_HLINE, cx - g * 7 / 20, at(5), g * 7 / 10, 1, c);
            w.shape(wm::OP_HLINE, cx - g * 5 / 20, at(6), g * 5 / 10, 1, c);
            w.shape(wm::OP_HLINE, cx - g * 3 / 20, at(7), g * 3 / 10, 1, c);
            w.shape(wm::OP_HLINE, cx, at(8), 1, 1, c);
        }
        Page::About => {
            /* Circled "i": dot over a stem, the standard information mark. */
            w.shape(wm::OP_CIRCLE, cx, cy, g * 4 / 10, 1, c);
            w.fill(cx - 1, cy - g * 3 / 10, 2, 2, c);
            w.fill(cx - 1, cy, 2, g * 4 / 10, c);
        }
    }
}

fn nav(w: &mut wm::Win, s: &State) {
    w.fill(0, 0, ui::nav_w(), ui::ch(), ui::card_bg());
    w.shape(wm::OP_VLINE, ui::nav_w(), 0, ui::ch(), 1, ui::line());
    w.text_big(20, ui::px(18), ui::text(), "设置");

    for (i, p) in PAGES.iter().enumerate() {
        let y = ui::px(62) + i as i16 * ui::px(42);
        let sel = *p == s.page;
        let hot = s.hover.0 < ui::nav_w() && s.hover.1 >= y && s.hover.1 < y + ui::px(40);

        if sel {
            w.fill(ui::px(8), y, ui::nav_w() - ui::px(16), ui::px(40), ui::row_sel());
            w.fill(ui::px(8), y + ui::px(9), ui::px(3), ui::px(22), s.accent);
        } else if hot {
            /* row_bg() is the card token, which is also what this rail is
             * painted with, so the hover block was drawn in its own
             * background colour and no row ever showed a hover state.
             * fileman's rail highlights with subtle(); use the same. */
            w.fill(ui::px(8), y, ui::nav_w() - ui::px(16), ui::px(40), ui::subtle());
        }
        nav_glyph(w, ui::px(26), y + ui::px(13), *p,
                  if sel { s.accent } else { ui::dim() });
        w.text(ui::px(46), y + ui::px(12),
               if sel { ui::text() } else { ui::dim() }, PAGE_NAMES[i]);
    }
}

/* Which output the compositor scans out: the row the kernel marked primary,
 * or output 0 when nothing carries the mark (mirrored setups), or None when
 * the kernel reports no display at all. Both the "display" row and the
 * "outputs" card below need the same answer, so it lives here once. */
fn primary_output(s: &State) -> Option<sinfo::DisplayOut> {
    if s.displays.count == 0 {
        return None;
    }
    let mut i = 0u32;

    while i < s.displays.count && i < 4 {
        let o = s.displays.out[i as usize];

        if o.primary() {
            return Some(o);
        }
        i += 1;
    }
    Some(s.displays.out[0])
}

fn page_system(w: &mut wm::Win, s: &State) {
    card(w, ui::content_x(), ui::px(80), ui::content_w(), ui::px(150), "设备");
    kv(w, ui::content_x() + 14, ui::px(116), "名称", "Novus 虚拟机");
    kv(w, ui::content_x() + 14, ui::px(142), "架构", "x86_64 · 64 位");
    /* B-50: the current mode, not a fixed string - the kernel's display
     * reply already carries it, and a hard-coded panel size contradicts
     * the "outputs" card on the same page. */
    let mut show = ui::Buf::new();

    match primary_output(s) {
        None => {
            show.s("未检测到");
        }
        Some(o) => {
            show.num(o.width).s(" × ").num(o.height).s(" · 32 位色");
        }
    }
    kv(w, ui::content_x() + 14, ui::px(168), "显示", show.str());
    kv(w, ui::content_x() + 14, ui::px(194), "输入", "PS/2 键盘与鼠标");

    /* Install entry: only on a live medium, where the boot stage staged
     * SYSTEM.IMG and ESP.IMG. On an installed disk there is nothing to copy,
     * so the entry is hidden instead of offering a button that can only
     * fail. */
    if s.install_ok {
        button(w, ui::content_x() + ui::content_w() - ui::px(148), ui::px(196),
               ui::px(132), ui::px(26), "打开安装程序",
               s.accent, false, false);
    }

    /* Display outputs: one row per monitor the firmware offered. The
     * preferred timing comes from the display's EDID; the link type says
     * whether it hangs off DP/eDP/HDMI or VGA. */
    card(w, ui::content_x(), ui::px(242), ui::content_w(), ui::px(136), "显示输出");
    /* The controller behind the outputs, on the title line: kernel/gpu.c
     * put its name in the display reply. */
    let gpu = s.displays.gpu_name();
    if !gpu.is_empty() {
        /* Same baseline as the card title: card() draws it at y + 12 in
         * unscaled units, so a scaled y here lands a couple of pixels high
         * and the two strings overlap wherever the UI scale is not 1. */
        w.text(ui::content_x() + ui::px(84), ui::px(242) + 12, ui::dim(), gpu);
    }
    if s.displays.count == 0 {
        w.text(ui::content_x() + 14, ui::px(286), ui::dim(), "没有可用的图形输出");
    } else {
        let mut i = 0u32;

        while i < s.displays.count && i < 4 {
            let o = s.displays.out[i as usize];
            /* Scaled like the card itself: a bare 286 here is a design-space
             * constant, so at any UI scale above 1 it lands on the title line
             * and the row overwrites the heading. */
            let y = ui::px(286) + i as i16 * ui::px(24);
            let mut b = ui::Buf::new();

            b.num(i + 1).s(" · ").num(o.width).s(" × ").num(o.height);
            b.s(if o.primary() { " · 主屏" } else { " · 镜像" });
            b.s(if o.digital() { " · 数字" } else { " · 模拟" });
            if o.pref_width != 0 &&
               (o.pref_width != o.width || o.pref_height != o.height) {
                b.s("（首选 ").num(o.pref_width).s(" × ")
                 .num(o.pref_height).s("）");
            }
            w.text(ui::content_x() + 14, y, ui::dim(), b.str());
            i += 1;
        }
    }

    card(w, ui::content_x(), ui::px(390), ui::content_w(), ui::px(152), "资源");

    /* Ticks at 100 Hz, so this is seconds. The bare "134 分 40 秒" this used to
     * print was correct and still hard to read: past the first hour the two
     * larger units are what the reader wants, and they are the only way a
     * multi-day uptime (a machine left on since last week) reads at all. */
    let secs = (s.st.uptime / 100) as u64;
    let mut line = ui::Buf::new();

    if secs >= 86400 {
        line.num((secs / 86400) as u32).s(" 天 ")
            .num(((secs % 86400) / 3600) as u32).s(" 小时");
    } else if secs >= 3600 {
        line.num((secs / 3600) as u32).s(" 小时 ")
            .num(((secs % 3600) / 60) as u32).s(" 分");
    } else {
        line.num((secs / 60) as u32).s(" 分 ").num((secs % 60) as u32).s(" 秒");
    }
    kv(w, ui::content_x() + 14, ui::px(424), "运行时间", line.str());

    /* Memory: used = total - free, as a bar plus exact numbers. */
    let total_mb = (s.st.total_kb / 1024) as u32;
    let free_mb = (s.st.free_kb / 1024) as u32;
    let used_mb = total_mb.saturating_sub(free_mb);
    let pct = if total_mb == 0 { 0 } else { (used_mb * 100 / total_mb) as i16 };
    w.text(ui::content_x() + 14, ui::px(450), ui::dim(), "内存");
    meter(w, ui::content_x() + 110, ui::px(450), 240, pct, s.accent);
    let mut mem = ui::Buf::new();

    mem.num(used_mb).s(" / ").num(total_mb).s(" MB");
    w.text(ui::content_x() + 360, ui::px(450), ui::text(), mem.str());

    let mut counts = ui::Buf::new();
    counts.num(s.st.tasks).s(" 个任务 · ").num(s.st.windows).s(" 个窗口");
    kv(w, ui::content_x() + 14, ui::px(474), "当前", counts.str());

    /* kernel/ipc.c counts *refusals*, not losses: every send that found the
     * destination's receive queue full returns IPC_EBUSY, and the clients in
     * this system (apps/src/wm.rs among them) yield and retry, so most of
     * those messages are delivered on the next attempt. Printing them as
     * "丢弃" (dropped) told the user mail was being thrown away - at boot the
     * number is a handful of queue contention, not lost events. Name what the
     * counter measures. */
    let mut ipc_line = ui::Buf::new();
    ipc_line.num(s.st.ipc_sent).s(" 发出 / ").num(s.st.ipc_drop).s(" 队列满");
    kv(w, ui::content_x() + 14, ui::px(498), "IPC", ipc_line.str());

    kv(w, ui::content_x() + 14, ui::px(522), "强调色", PRESET_NAMES[preset_index(s.accent)]);
}

fn preset_index(accent: u32) -> usize {
    let mut i = 0;

    while i < PRESETS.len() {
        if PRESETS[i] == accent {
            return i;
        }
        i += 1;
    }
    0
}

/* ---- 时间页 ------------------------------------------------------------ */

/* Weekday names, index 0 = Sunday: kernel/rtc.c computes the weekday as
 * (days + 4) % 7, which makes 1970-01-01 - a Thursday - equal to 4. */
const WD_ZH: [&str; 7] = ["日", "一", "二", "三", "四", "五", "六"];
const WD_EN: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];

/* The four zones the row of buttons offers: UTC, Beijing, Tokyo, New York.
 * They are a shortcut, not the range - the - and + steppers reach every whole
 * hour the kernel accepts. */
const TZ_PRESETS: [i64; 4] = [0, 8, 9, -5];

/// "HH:MM:SS". `ui::Buf::num` prints 9 as "9", and a clock that reads "9:5:3"
/// is wrong in a way no amount of alignment hides.
fn clock_str<'a>(t: &sys::LocalTime, out: &'a mut [u8; 8]) -> &'a str {
    out[0] = b'0' + t.hour / 10;
    out[1] = b'0' + t.hour % 10;
    out[2] = b':';
    out[3] = b'0' + t.minute / 10;
    out[4] = b'0' + t.minute % 10;
    out[5] = b':';
    out[6] = b'0' + t.second / 10;
    out[7] = b'0' + t.second % 10;
    core::str::from_utf8(&out[..8]).unwrap_or("--:--:--")
}

/// "HH:MM", same zero padding rule.
fn hm_str(h: u32, m: u32, out: &mut [u8; 5]) -> &str {
    out[0] = b'0' + (h / 10) as u8;
    out[1] = b'0' + (h % 10) as u8;
    out[2] = b':';
    out[3] = b'0' + (m / 10) as u8;
    out[4] = b'0' + (m % 10) as u8;
    core::str::from_utf8(&out[..5]).unwrap_or("--:--")
}

fn tz_text(hours: i64, out: &mut [u8; 9]) -> &str {
    let n = novus_apps::tzfmt::format_hours(hours, out).unwrap_or(0);

    core::str::from_utf8(&out[..n]).unwrap_or("UTC")
}

fn tz_dec_rect() -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(200), ui::px(272), ui::px(34), ui::px(30))
}

fn tz_inc_rect() -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(242), ui::px(272), ui::px(34), ui::px(30))
}

fn tz_preset_rect(i: i16) -> (i16, i16, i16, i16) {
    (ui::content_x() + 14 + i * ui::px(88), ui::px(338), ui::px(80), ui::px(26))
}

fn in_rect(x: i32, y: i32, r: (i16, i16, i16, i16)) -> bool {
    x >= r.0 as i32 && x < (r.0 + r.2) as i32 && y >= r.1 as i32 && y < (r.1 + r.3) as i32
}

/// Why this page exists: the first-run wizard asks for a zone once, and after
/// that the only way to change it was the shell's `tz set` - a graphical
/// desktop whose clock is off by six hours had no graphical fix. The value
/// lives in the kernel (rtc_tz_hours), so the taskbar, the browser's cookie
/// clock and `date` all follow the moment this succeeds.
fn page_time(w: &mut wm::Win, s: &State) {
    let cx = ui::content_x();
    let cw = ui::content_w();
    /* `tz_hours` answers None when the kernel refused the request, so a
     * refusal can never be drawn as an offset: this page used to show
     * "UTC-06:00" on a +8 machine because -6 (SVC_EPERM) was formatted like
     * any other zone. */
    let tz = sys::tz_hours();
    let mut zbuf = [0u8; 9];
    let zstr = match tz {
        Some(h) => tz_text(h, &mut zbuf),
        None => ui::l("读取失败", "unavailable"),
    };

    card(w, cx, ui::px(76), cw, ui::px(154), ui::l("当前时间", "Current time"));
    match sys::localtime() {
        Some(t) => {
            let mut fb = [0u8; 8];

            w.text_big(cx + ui::px(14), ui::px(106), ui::text(), clock_str(&t, &mut fb));
            let wd = (t.weekday % 7) as usize;
            let mut d = ui::Buf::new();

            d.num(t.year as u32).s(" 年 ").num(t.month as u32).s(" 月 ")
                .num(t.day as u32).s(" 日 · ");
            if lang::get() == lang::EN {
                d.s(WD_EN[wd]);
            } else {
                d.s("星期").s(WD_ZH[wd]);
            }
            w.text(cx + ui::px(14), ui::px(150), ui::dim(), d.str());
            kv(w, cx + 14, ui::px(178), ui::l("时区", "Zone"), zstr);
            if let Some(tz) = tz {
                /* UTC, derived the same way browser.rs derives cookie expiry:
                 * the clock face is already shifted, so subtract the offset.
                 * The modular arithmetic is the part worth showing - a +14 zone
                 * that wrapped into tomorrow must not print a negative hour. */
                let lmin = t.hour as i32 * 60 + t.minute as i32;
                let umin = (lmin - tz as i32 * 60).rem_euclid(1440) as u32;
                let mut ub = [0u8; 5];

                kv(w, cx + 14, ui::px(200), ui::l("协调世界时", "UTC"),
                   hm_str(umin / 60, umin % 60, &mut ub));
            } else {
                kv(w, cx + 14, ui::px(200), ui::l("协调世界时", "UTC"),
                   ui::l("未知（读不到时区）", "unknown (no zone)"));
            }
        }
        None => {
            w.text(cx + ui::px(14), ui::px(112), ui::danger(),
                   ui::l("读不到实时时钟（RTC）", "The real-time clock did not answer"));
        }
    }

    card(w, cx, ui::px(242), cw, ui::px(188), ui::l("时区", "Time zone"));
    w.text_big(cx + ui::px(14), ui::px(280), ui::text(), zstr);
    let (dx, dy, dw, dh) = tz_dec_rect();

    ui::ghost(w, dx, dy, dw, dh, "-");
    let (ix, iy, iw, ih) = tz_inc_rect();

    ui::ghost(w, ix, iy, iw, ih, "+");
    w.text(cx + 14, ui::px(316), ui::dim(), ui::l("常用", "Common"));
    for i in 0..TZ_PRESETS.len() {
        let (bx, by, bw, bh) = tz_preset_rect(i as i16);
        let mut pb = [0u8; 9];
        let sel = tz == Some(TZ_PRESETS[i]);

        button(w, bx, by, bw, bh, tz_text(TZ_PRESETS[i], &mut pb), s.accent, !sel, false);
    }
    w.text(cx + 14, ui::px(386), ui::dim(),
           ui::l("时区只平移时钟显示，不改变硬件时钟。",
                 "The zone shifts the clock display, not the RTC."));
    w.text(cx + 14, ui::px(406), ui::dim(),
           ui::l("支持 −14 … +14 整点；分钟级时区（如 +5:30）不在模型里。",
                 "Whole hours, -14 to +14; half-hour zones (+5:30) are not modelled."));

    card(w, cx, ui::px(442), cw, ui::px(92), ui::l("时钟来源", "Clock source"));
    kv(w, cx + 14, ui::px(478), ui::l("硬件时钟", "RTC"),
       ui::l("CMOS 实时时钟，开机时读取", "CMOS RTC, read once at boot"));
    kv(w, cx + 14, ui::px(500), ui::l("保存位置", "Saved to"),
       "/Novus/kernel/core/timezone.cfg");
}

fn page_look(w: &mut wm::Win, s: &State) {
    /* Language first: it changes every label on this page too. */
    card(w, ui::content_x(), ui::px(76), ui::content_w(), ui::px(64), "语言");
    let langs = ["中文", "English"];
    /* The pitch follows the scale but the box used to keep the design size,
     * so at 1.16x the pair shrank by a sixth and the gap between them grew
     * from 14 to 38 px. Colour swatches and wallpaper previews on this same
     * page are already px-ised; these two rows were the last bare ones. */
    let lw = ui::px(136);
    let lh = ui::px(28);
    for i in 0..2usize {
        let x = ui::content_x() + 14 + i as i16 * ui::px(150);
        let y = ui::px(LANGUAGE_Y);
        let sel = (crate::lang::get() == 1) == (i == 1);
        let label = langs[i];
        let tw = ui::width(label);

        if sel {
            w.round_fill(x, y, lw, lh, ui::px(6) as u8, s.accent);
            w.text(x + (lw - tw) / 2, y + ui::px(7), ui::on_accent(), label);
        } else {
            w.round_fill(x, y, lw, lh, ui::px(6) as u8, ui::card_bg());
            w.round_frame(x, y, lw, lh, ui::px(6) as u8, ui::line());
            w.text(x + (lw - tw) / 2, y + ui::px(7), ui::text(), label);
        }
    }

    /* Theme mode: the state comes from the kernel token layer, so this
     * row and the shell's quick settings always agree. */
    card(w, ui::content_x(), ui::px(150), ui::content_w(), ui::px(70), "主题");

    let modes = ["浅色", "深色", "跟随时间"];
    let mw = ui::px(140);
    let mh = ui::px(30);
    for i in 0..3usize {
        let x = ui::content_x() + 14 + i as i16 * ui::px(154);
        let y = ui::px(THEME_Y);
        let sel = s.mode == i as u32;
        let label = modes[i];
        let tw = ui::width(label);

        if sel {
            w.round_fill(x, y, mw, mh, ui::px(6) as u8, s.accent);
            w.text(x + (mw - tw) / 2, y + ui::px(8), ui::on_accent(), label);
        } else {
            w.round_fill(x, y, mw, mh, ui::px(6) as u8, ui::card_bg());
            w.round_frame(x, y, mw, mh, ui::px(6) as u8, ui::line());
            w.text(x + (mw - tw) / 2, y + ui::px(8), ui::text(), label);
        }
    }

    card(w, ui::content_x(), ui::px(230), ui::content_w(), ui::px(126), "颜色");
    for (i, c) in PRESETS.iter().enumerate() {
        let x = ui::content_x() + 14 + (i % 4) as i16 * ui::px(62);
        let y = ui::px(ACCENT_Y) + (i / 4) as i16 * ui::px(38);

        w.round_fill(x, y, ui::px(44), ui::px(26), ui::px(5) as u8, *c);
        if *c == s.accent {
            w.round_frame(x - ui::px(2), y - ui::px(2), ui::px(48), ui::px(30),
                          ui::px(6) as u8, ui::text());
        }
    }
    let idx = preset_index(s.accent);
    w.text(ui::content_x() + 14 + 4 * ui::px(62) + 6, ui::px(264), ui::text(), PRESET_NAMES[idx]);
    w.text(ui::content_x() + 14, ui::px(338), ui::dim(), "强调色用于按钮、选中条与焦点环");

    card(w, ui::content_x(), ui::px(368), ui::content_w(), ui::px(194), "桌面背景");
    for (i, p) in PAPERS.iter().enumerate() {
        let x = ui::content_x() + 14 + (i % 4) as i16 * ui::px(124);
        let y = ui::px(WALLPAPER_Y) + (i / 4) as i16 * ui::px(WALLPAPER_ROW);

        w.fill(x, y, ui::px(112), ui::px(34), p.0);
        w.fill(x, y + ui::px(17), ui::px(112), ui::px(17), p.1);
        w.round_frame(x, y, ui::px(112), ui::px(34), ui::px(6) as u8,
                      if i as u32 == s.wallpaper { s.accent } else { ui::line() });
        w.text(x + ui::px(6), y + ui::px(38), ui::dim(), PAPER_NAMES[i]);
    }
}

/// The running task for built-in application `i`, if it is up. The list is
/// ordered by application, not by scheduler slot: a relaunched app must not
/// jump to the top just because it got a lower slot.
fn running_for<'a>(s: &'a State, i: usize) -> Option<&'a sinfo::TaskRec> {
    s.tasks
        .iter()
        .take(s.n_tasks)
        .find(|t| t.name() == APPS[i] && t.state != 3)
}

fn page_apps(w: &mut wm::Win, s: &State) {
    card(w, ui::content_x(), ui::px(80), ui::content_w(), ui::px(190), "正在运行");

    let mut shown = 0usize;
    for i in 0..APPS.len() {
        let Some(t) = running_for(s, i) else {
            continue;
        };
        let y = ui::px(112) + shown as i16 * ui::px(36);
        let confirming = s.confirm_pid != 0 && s.confirm_pid == t.pid;
        let mut b = [0u8; 12];
        let pid = ui::fmt_u32(t.pid as u32, &mut b);

        w.text(ui::content_x() + ui::px(14), y + ui::px(6), ui::text(), APP_NAMES[i]);
        w.text(ui::content_x() + ui::px(140), y + ui::px(6), ui::dim(), pid);
        w.text(ui::content_x() + ui::px(220), y + ui::px(6), ui::dim(), state_name(t.state));
        button(w, ui::content_x() + ui::content_w() - ui::px(84), y, ui::px(70), ui::px(24),
               if confirming { "确认结束" } else { "结束" }, s.accent, false,
               confirming);
        /* No row cap: the card is 190 tall and rows start at 112 on a 36
         * pitch, so the fourth row ends at 244 - inside the card. The old
         * "three rows" cap predates that height and silently hid the
         * fourth built-in app (devmgmt) once it was running, which also
         * left it with no "结束" button anywhere. */
        shown += 1;
    }
    if shown == 0 {
        w.text(ui::content_x() + 14, ui::px(116), ui::dim(), "没有正在运行的内置应用");
    }

    card(w, ui::content_x(), ui::px(286), ui::content_w(), ui::px(96), "可启动");
    /* Four launch buttons share the 512 px card: 118 px wide, 8 px gap. */
    for i in 0..APPS.len() {
        let running = s
            .tasks
            .iter()
            .take(s.n_tasks)
            .any(|t| t.name() == APPS[i] && t.state != 3);
        let x = ui::content_x() + 14 + i as i16 * ui::px(126);

        /* Scaled like the card the row sits in: a bare 318/118/28 put the
         * buttons above the heading wherever the UI scale is above 1. */
        button(w, x, ui::px(318), ui::px(118), ui::px(28), APP_NAMES[i], s.accent,
               running, false);
    }
}

/* ---- 通知页 ------------------------------------------------------------ */

fn notify_test_rect() -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(14), ui::px(166), ui::px(120), ui::px(26))
}

fn notify_readall_rect() -> (i16, i16, i16, i16) {
    let (x, y, _, h) = notify_test_rect();
    (x + ui::px(126), y, ui::px(92), h)
}

fn notify_clear_rect() -> (i16, i16, i16, i16) {
    let (x, y, _, h) = notify_readall_rect();
    (x + ui::px(98), y, ui::px(92), h)
}

fn notify_reset_rect() -> (i16, i16, i16, i16) {
    let (x, y, _, h) = notify_clear_rect();
    (x + ui::px(98), y, ui::px(92), h)
}

fn notify_row_y(i: usize) -> i16 {
    ui::px(280) + i as i16 * ui::px(26)
}

fn notify_mode_rect(i: usize, m: usize) -> (i16, i16, i16, i16) {
    let bw = ui::px(54);
    let gap = ui::px(4);
    let start = ui::content_x() + ui::content_w() - ui::px(14)
        - (3 * bw + 2 * gap);

    (start + m as i16 * (bw + gap), notify_row_y(i) + ui::px(1), bw, ui::px(22))
}

fn load_notify(sys_port: u64, s: &mut State) {
    if let Some(st) = sinfo::notify_status(sys_port) {
        s.notify_version = st.version;
        s.notify_unread = st.unread;
        s.notify_total = st.total as u32;
    }
    let mut n = 0usize;
    let mut index = 0u16;

    while n < sinfo::NOTIFY_APP_MAX {
        let Some(page) = sinfo::notify_apps(sys_port, index) else {
            break;
        };
        if page.n == 0 {
            break;
        }
        for i in 0..page.n as usize {
            if let Some(p) = page.perm(i) {
                if n < sinfo::NOTIFY_APP_MAX {
                    s.notify_perm[n] = p;
                    n += 1;
                }
            }
        }
        index += page.n as u16;
        if index >= page.total as u16 {
            break;
        }
    }
    if n > 0 {
        s.n_notify = n;
    }
}

fn page_notify(w: &mut wm::Win, s: &State) {
    let cx = ui::content_x();
    let cw = ui::content_w();
    let zh = lang::get() != lang::EN;

    card(w, cx, ui::px(80), cw, ui::px(138),
         ui::l("通知中心", "Notification center"));
    let mut summary = ui::Buf::new();
    summary.s(ui::l("未读 ", "Unread ")).num(s.notify_unread)
        .s(ui::l(" 条 · 历史 ", " · history ")).num(s.notify_total)
        .s(ui::l(" 条（最多 32）", " (max 32)"));
    w.text(cx + ui::px(14), ui::px(116), ui::text(), summary.str());
    w.text(cx + ui::px(14), ui::px(140), ui::dim(),
           ui::l("新消息会在桌面右上角弹出，并记录到通知中心历史。",
                 "New messages pop up at the top right and stay in history."));

    let (tx, ty, tw, th) = notify_test_rect();
    button(w, tx, ty, tw, th, ui::l("发送测试通知", "Send test"),
           s.accent, false, false);
    let (rx, ry, rw, rh) = notify_readall_rect();
    button(w, rx, ry, rw, rh, ui::l("全部已读", "Read all"),
           s.accent, s.notify_unread == 0, false);
    let (kx, ky, kw, kh) = notify_clear_rect();
    button(w, kx, ky, kw, kh, ui::l("清空历史", "Clear"),
           s.accent, s.notify_total == 0, false);
    let (zx, zy, zw, zh_h) = notify_reset_rect();
    button(w, zx, zy, zw, zh_h, ui::l("恢复默认", "Reset"), s.accent,
           false, false);

    card(w, cx, ui::px(232), cw, ui::px(318),
         ui::l("应用通知权限", "Per-app notification permissions"));
    w.text(cx + ui::px(14), ui::px(256), ui::dim(),
           ui::l("允许：弹窗+历史    静默：仅记录历史    拒绝：不接收",
                 "Allow: popup+history   Silent: history only   Deny: drop"));

    let modes = [ui::l("允许", "Allow"), ui::l("静默", "Silent"),
                 ui::l("拒绝", "Deny")];
    for i in 0..s.n_notify.min(sinfo::NOTIFY_APP_MAX) {
        let p = s.notify_perm[i];
        let y = notify_row_y(i);
        let mut label = ui::Buf::new();

        label.s(p.label(zh));
        if p.unread > 0 {
            label.s(" (").num(p.unread as u32).s(")");
        }
        w.text(cx + ui::px(14), y + ui::px(4),
               if p.mode == sinfo::NOTIFY_PERM_DENY { ui::dim() } else { ui::text() },
               label.str());
        for m in 0..3usize {
            let (bx, by, bw, bh) = notify_mode_rect(i, m);
            let sel = p.mode == m as u8;
            let lbl = modes[m];
            let tw = ui::width(lbl);

            if sel {
                w.round_fill(bx, by, bw, bh, ui::px(5) as u8, s.accent);
                w.text(bx + (bw - tw) / 2, by + (bh - 14) / 2, ui::on_accent(), lbl);
            } else {
                w.round_fill(bx, by, bw, bh, ui::px(5) as u8, ui::card_bg());
                w.round_frame(bx, by, bw, bh, ui::px(5) as u8, ui::line());
                w.text(bx + (bw - tw) / 2, by + (bh - 14) / 2, ui::text(), lbl);
            }
        }
    }
    w.text(cx + ui::px(14), ui::px(536), ui::dim(),
           ui::l("权限会保存到 /Novus/kernel/core/notify.cfg（Live 仅本次生效）。",
                 "Saved to /Novus/kernel/core/notify.cfg (RAM only on Live)."));
}

/* ---- 触控页 ------------------------------------------------------------ */

fn touch_mode_rect(m: usize) -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(14) + m as i16 * ui::px(116),
     ui::px(142), ui::px(108), ui::px(26))
}

fn touch_reset_rect() -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::content_w() - ui::px(114),
     ui::px(142), ui::px(100), ui::px(26))
}

fn touch_gesture_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(14) + i as i16 * ui::px(116),
     ui::px(270), ui::px(108), ui::px(26))
}

fn touch_orient_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(14) + i as i16 * ui::px(64),
     ui::px(314), ui::px(58), ui::px(24))
}

fn touch_invert_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::content_w() - ui::px(210) + i as i16 * ui::px(100),
     ui::px(314), ui::px(94), ui::px(24))
}

fn touch_cycle_rect(i: usize) -> (i16, i16, i16, i16) {
    (ui::content_x() + ui::px(14) + (i % 2) as i16 * ui::px(266),
     ui::px(398) + (i / 2) as i16 * ui::px(32), ui::px(250), ui::px(26))
}

fn touch_mode_selected(t: &sinfo::Touch, m: u32) -> bool {
    let mode = (t.flags >> sinfo::TOUCH_F_MODE_SHIFT) & 3;
    let enabled = (t.flags & sinfo::TOUCH_F_ENABLED) != 0;
    if m == sinfo::TOUCH_MODE_POINTER {
        mode == m || !enabled
    } else {
        enabled && mode == m
    }
}

fn load_touch(sys_port: u64, s: &mut State) {
    if let Some(t) = sinfo::touch_status(sys_port) {
        s.touch = t;
    }
}

fn page_touch(w: &mut wm::Win, s: &State) {
    let cx = ui::content_x();
    let cw = ui::content_w();
    let t = s.touch;
    let mode = (t.flags >> sinfo::TOUCH_F_MODE_SHIFT) & 3;
    let enabled = (t.flags & sinfo::TOUCH_F_ENABLED) != 0;

    card(w, cx, ui::px(80), cw, ui::px(146),
         ui::l("触控与平板模式", "Touch & tablet mode"));
    let mut summary = ui::Buf::new();
    summary.s(ui::l("触摸屏 ", "Screens ")).num(t.screens)
        .s(ui::l(" · 触摸板 ", " · pads ")).num(t.pads)
        .s(ui::l(" · 当前接触 ", " · contacts ")).num(t.active_contacts);
    w.text(cx + ui::px(14), ui::px(110), ui::text(), summary.str());
    w.text(cx + ui::px(14), ui::px(122), ui::dim(),
           ui::l("自动：触摸屏手势、触摸板直接指针；全部手势：两者都启用；兼容指针：关闭手势。",
                 "Auto: gestures on touch screens, direct pointer on pads; Full: gestures on both; Pointer: gestures off."));

    let labels = [
        ui::l("自动", "Auto"),
        ui::l("全部手势", "Full gestures"),
        ui::l("兼容指针", "Pointer"),
    ];
    for m in 0..3usize {
        let (bx, by, bw, bh) = touch_mode_rect(m);
        let sel = touch_mode_selected(&t, m as u32);

        if sel {
            w.round_fill(bx, by, bw, bh, ui::px(5) as u8, s.accent);
            let tw = ui::width(labels[m]);
            w.text(bx + (bw - tw) / 2, by + (bh - 14) / 2, ui::on_accent(), labels[m]);
        } else {
            button(w, bx, by, bw, bh, labels[m], s.accent, !enabled && m < 2, false);
        }
    }
    let (rx, ry, rw, rh) = touch_reset_rect();
    button(w, rx, ry, rw, rh, ui::l("恢复默认", "Reset"), s.accent, false, false);
    let mut state_line = ui::Buf::new();
    state_line.s(ui::l("状态：", "State: "))
        .s(if !enabled || mode == sinfo::TOUCH_MODE_POINTER {
            ui::l("直接指针（无手势）", "direct pointer (no gestures)")
        } else if mode == sinfo::TOUCH_MODE_FULL {
            ui::l("全部触控设备使用手势", "gestures on every touch device")
        } else {
            ui::l("触摸屏使用手势，触摸板为直接指针", "gestures on screens, direct pointer on pads")
        });
    w.text(cx + ui::px(14), ui::px(184), ui::dim(), state_line.str());

    card(w, cx, ui::px(236), cw, ui::px(132),
         ui::l("手势与屏幕方向", "Gestures & panel orientation"));
    let gestures = [
        (sinfo::TOUCH_F_SCROLL, ui::l("双指滚动", "Two-finger scroll")),
        (sinfo::TOUCH_F_PINCH, ui::l("捏合缩放", "Pinch zoom")),
        (sinfo::TOUCH_F_EDGE, ui::l("边缘返回", "Edge back/forward")),
    ];
    for (i, (mask, lbl)) in gestures.iter().enumerate() {
        let (bx, by, bw, bh) = touch_gesture_rect(i);
        if (t.flags & mask) != 0 {
            w.round_fill(bx, by, bw, bh, ui::px(5) as u8, s.accent);
            let tw = ui::width(lbl);
            w.text(bx + (bw - tw) / 2, by + (bh - 14) / 2, ui::on_accent(), lbl);
        } else {
            button(w, bx, by, bw, bh, lbl, s.accent, false, false);
        }
    }
    w.text(cx + ui::px(14), ui::px(302), ui::dim(), ui::l("屏幕方向", "Orientation"));
    let orient_names = ["0°", "90°", "180°", "270°"];
    for i in 0..4usize {
        let (bx, by, bw, bh) = touch_orient_rect(i);
        if t.orientation == i as u32 {
            w.round_fill(bx, by, bw, bh, ui::px(5) as u8, s.accent);
            let tw = ui::width(orient_names[i]);
            w.text(bx + (bw - tw) / 2, by + (bh - 14) / 2, ui::on_accent(), orient_names[i]);
        } else {
            w.round_fill(bx, by, bw, bh, ui::px(5) as u8, ui::card_bg());
            w.round_frame(bx, by, bw, bh, ui::px(5) as u8, ui::line());
            w.text(bx + 12, by + (bh - 14) / 2, ui::text(), orient_names[i]);
        }
    }
    w.text(cx + ui::px(14), ui::px(342), ui::dim(),
           ui::l("反转坐标轴：", "Invert axes:"));
    let inv = [(sinfo::TOUCH_F_INVERT_X, "X"), (sinfo::TOUCH_F_INVERT_Y, "Y")];
    for (i, (mask, lbl)) in inv.iter().enumerate() {
        let (bx, by, bw, bh) = touch_invert_rect(i);
        if (t.invert & mask) != 0 {
            w.round_fill(bx, by, bw, bh, ui::px(5) as u8, s.accent);
            let tw = ui::width(lbl);
            w.text(bx + (bw - tw) / 2, by + (bh - 14) / 2, ui::on_accent(), lbl);
        } else {
            w.round_fill(bx, by, bw, bh, ui::px(5) as u8, ui::card_bg());
            w.round_frame(bx, by, bw, bh, ui::px(5) as u8, ui::line());
            w.text(bx + 12, by + (bh - 14) / 2, ui::text(), lbl);
        }
    }

    card(w, cx, ui::px(378), cw, ui::px(146),
         ui::l("手势参数与运行统计", "Gesture parameters & counters"));
    let labels4 = [
        ui::l("长按时间", "Long press"),
        ui::l("触摸容差", "Tap slop"),
        ui::l("滑动阈值", "Swipe threshold"),
        ui::l("边缘宽度", "Edge width"),
    ];
    let values = [t.long_press_ms, t.tap_slop, t.swipe_threshold, t.edge_width];
    for i in 0..4usize {
        let (bx, by, bw, bh) = touch_cycle_rect(i);
        let mut lbl = ui::Buf::new();
        lbl.s(labels4[i]).s("  ").num(values[i]);
        if i == 0 { lbl.s(" ms"); } else { lbl.s(" px"); }
        w.round_fill(bx, by, bw, bh, ui::px(5) as u8, ui::card_bg());
        w.round_frame(bx, by, bw, bh, ui::px(5) as u8, ui::line());
        w.text(bx + 10, by + (bh - 14) / 2, ui::text(), lbl.str());
    }
    let mut st1 = ui::Buf::new();
    st1.s(ui::l("点击 ", "Taps ")).num(t.taps)
        .s(ui::l(" · 长按 ", " · long ")).num(t.long_presses)
        .s(ui::l(" · 拖拽 ", " · drag ")).num(t.drags)
        .s(ui::l(" · 滑动 ", " · swipe ")).num(t.swipes)
        .s(ui::l(" · 双指轻触 ", " · 2-finger tap ")).num(t.two_finger_taps);
    w.text(cx + ui::px(14), ui::px(466), ui::dim(), st1.str());
    let mut st2 = ui::Buf::new();
    st2.s(ui::l("滚动 ", "Scroll ")).num(t.scroll_notches)
        .s(ui::l(" 格 · 缩放 ", " · pinch ")).num(t.pinch_notches)
        .s(ui::l(" 格 · 返回 ", " · back ")).num(t.edge_backs)
        .s(ui::l(" / 前进 ", " / forward ")).num(t.edge_forwards)
        .s(ui::l(" · 最大多指 ", " · max fingers ")).num(t.max_contacts);
    w.text(cx + ui::px(14), ui::px(486), ui::dim(), st2.str());
    w.text(cx + ui::px(14), ui::px(538), ui::dim(),
           ui::l("设置会立即生效并保存到 /Novus/kernel/core/touch.cfg（Live 仅本次生效）。",
                 "Applies immediately and saves to /Novus/kernel/core/touch.cfg (RAM only on Live)."));
}

fn svc_name(st: i64) -> &'static str {
    match st {
        0 => "空闲",
        1 => "检查中",
        2 => "下载中",
        3 => "校验中",
        4 => "安装中",
        5 => "回滚中",
        6 => "错误",
        _ => "未知",
    }
}

fn refresh_updates(s: &mut State) {
    let state = sys::update_status();
    let n = sys::update_list(&mut s.updates);
    s.svc = if state < 0 || n < 0 { 6 } else { state };
    s.n_updates = if n < 0 { 0 } else { (n as usize).min(MAX_ROWS) };
}

fn page_update(w: &mut wm::Win, s: &State) {
    let bx = ui::content_x() + ui::content_w() - ui::px(132);
    if let Some(action) = s.pending_update {
        let left = ui::content_x() + ui::px(16);
        let title = match action {
            UpdateAction::Remote(_) => ui::l("下載並安裝更新", "Download and install"),
            UpdateAction::Local => ui::l("套用本機更新", "Apply local update"),
            UpdateAction::Rollback => ui::l("回復最近更新", "Roll back last update"),
        };
        card(w, ui::content_x(), ui::px(80), ui::content_w(), ui::px(200), title);
        match action {
            UpdateAction::Remote(uuid) => {
                let mut id = *b"UUID: 0000000000000000";
                let hex = b"0123456789abcdef";
                for (i, byte) in uuid.iter().copied().enumerate() {
                    id[6 + 2 * i] = hex[(byte >> 4) as usize];
                    id[7 + 2 * i] = hex[(byte & 15) as usize];
                }
                w.text(left, ui::px(122), ui::text(), core::str::from_utf8(&id).unwrap_or(""));
            }
            UpdateAction::Local => w.text(left, ui::px(122), ui::text(), LOCAL_UPDATE),
            UpdateAction::Rollback => w.text(left, ui::px(122), ui::text(),
                ui::l("將還原最近備份的系統檔案。", "Restore system files from the last backup.")),
        }
        w.text(left, ui::px(154), ui::dim(),
               ui::l("操作會修改系統檔案。請先備份並保持供電。",
                     "Back up your files and keep the power connected."));
        button(w, left, ui::px(222), ui::px(116), ui::px(26),
               ui::l("取消", "Cancel"), s.accent, false, false);
        button(w, bx, ui::px(222), ui::px(116), ui::px(26),
               ui::l("確認", "Confirm"), s.accent, false, true);
        return;
    }
    card(w, ui::content_x(), ui::px(80), ui::content_w(), ui::px(150), "更新服务");
    kv(w, ui::content_x() + 14, ui::px(116), "状态", svc_name(s.svc));
    let mut q = ui::Buf::new();
    q.num(s.n_updates as u32).s(" 个可用更新");
    kv(w, ui::content_x() + 14, ui::px(142), "队列", q.str());
    kv(w, ui::content_x() + 14, ui::px(168), "校验", "SHA-256 + Ed25519");
    button(w, bx - ui::px(256), ui::px(196), ui::px(116), ui::px(26),
           ui::l("回復最近更新", "Roll back"), s.accent, false, true);
    button(w, bx - ui::px(128), ui::px(196), ui::px(116), ui::px(26),
           ui::l("本機更新", "Local update"), s.accent, false, false);
    button(w, ui::content_x() + ui::content_w() - ui::px(132), ui::px(196),
           ui::px(116), ui::px(26), "检查更新",
           s.accent, false, false);

    card(w, ui::content_x(), ui::px(242), ui::content_w(), ui::px(300), "可用更新");
    if s.n_updates == 0 {
        let message = if s.svc == 6 { "未能获取更新列表，请检查网络后重试" }
                      else { "暂无更新，点击“检查更新”" };
        w.text(ui::content_x() + 14, ui::px(286), ui::dim(), message);
    } else {
        let shown = if s.n_updates > 6 { 6 } else { s.n_updates };
        let mut i = 0;
        while i < shown {
            let u = &s.updates[i];
            let y = ui::px(286) + i as i16 * ui::px(40);
            let name = u.name;
            let mut nl = 0usize;
            while nl < 48 && name[nl] != 0 {
                nl += 1;
            }
            let nm = core::str::from_utf8(&name[..nl]).unwrap_or("更新包");
            w.text(ui::content_x() + 14, y, ui::text(), nm);
            let mut b = ui::Buf::new();
            b.s("类型 ").num(u.ty as u32).s(" · 级别 ").num(u.level as u32)
             .s(" · 状态 ").num(u.state as u32);
            w.text(ui::content_x() + 14, y + 18, ui::dim(), b.str());
            if u.state == 0 && u.lock & sys::UPDATE_INFO_REMOTE != 0 {
                button(w, ui::content_x() + ui::content_w() - ui::px(132),
                       y - ui::px(4), ui::px(116), ui::px(26), "下载安装",
                       s.accent, false, false);
            }
            i += 1;
        }
    }
}

fn page_about(w: &mut wm::Win, s: &State) {
    card(w, ui::content_x(), ui::px(80), ui::content_w(), ui::px(170), "版本");
    let mut ver = ui::Buf::new();
    ver.s("Novus OS ").s(env!("NOVUS_VERSION")).s(" (")
       .s(env!("NOVUS_VERSION_NAME")).s(")");
    kv(w, ui::content_x() + 14, ui::px(116), "版本", ver.str());
    kv(w, ui::content_x() + 14, ui::px(142), "内核", "C · UEFI · x86_64");
    kv(w, ui::content_x() + 14, ui::px(168), "用户态", "Rust（no_std，扁平镜像）");
    kv(w, ui::content_x() + 14, ui::px(194), ui::l("建置", "Build"), env!("NOVUS_BUILD_ID"));
    let mut memory = ui::Buf::new();
    memory.num((s.st.total_kb / 1024) as u32).s(" MiB");
    kv(w, ui::content_x() + 14, ui::px(220), ui::l("記憶體", "Memory"), memory.str());

    let shortcuts = s.help_from.is_some();
    let x = ui::content_x() + 14;
    card(w, ui::content_x(), ui::px(266), ui::content_w(), ui::px(172),
         if shortcuts { ui::l("快捷鍵", "Keyboard shortcuts") } else { ui::l("里程碑", "Milestones") });
    button(w, about_button_x(), ui::px(271), 136, 24,
           if shortcuts { ui::l("返回 (Esc)", "Back (Esc)") } else { ui::l("快捷鍵 (F1)", "Shortcuts (F1)") },
           s.accent, false, false);
    if shortcuts {
        let acts = [
            sinfo::HOTKEY_LAUNCHER,
            sinfo::HOTKEY_WINDOW_NEXT,
            sinfo::HOTKEY_CLOSE_WINDOW,
            sinfo::HOTKEY_PREVIEW,
            sinfo::HOTKEY_IME_TOGGLE,
        ];
        let names = [
            ui::l("開啟啟動器", "Open the launcher"),
            ui::l("切換下一個視窗", "Next window"),
            ui::l("關閉目前視窗", "Close the focused window"),
            ui::l("快捷鍵預覽卡", "Shortcut preview card"),
            ui::l("切換輸入法", "Switch input method"),
        ];
        for (i, (act, action)) in acts.iter().zip(names.iter()).enumerate() {
            let key = match s.hk {
                Some(h) if *act < h.count as usize && h.enabled[*act] != 0 => {
                    chord_buf(h.key[*act], h.mods[*act])
                }
                _ => {
                    let mut b = ui::Buf::new();
                    b.s(ui::l("未綁定", "Unbound"));
                    b
                }
            };
            kv(w, x, ui::px(302 + i as i16 * 24), key.str(), action);
        }
    } else {
        w.text(x, ui::px(302), ui::text(), "M1–M3  引导 / 内核 / 内存与中断");
        w.text(x, ui::px(326), ui::text(), "M4–M5  进程与地址空间 / 2D 渲染与控件");
        w.text(x, ui::px(350), ui::text(), "M6      IPC 与窗口管理器");
        w.text(x, ui::px(374), ui::text(), "M8–M9   Rust 应用 / 中文与 Win11 桌面");
        let mut line = ui::Buf::new();
        line.s("当前 ").num(s.st.tasks).s(" 个任务 · 强调色 ").s(PRESET_NAMES[preset_index(s.accent)]);
        w.text(x, ui::px(400), ui::dim(), line.str());
    }
    card(w, ui::content_x(), ui::px(450), ui::content_w(), ui::px(92),
         ui::l("開源授權", "Open source licenses"));
    w.text(ui::content_x() + 14, ui::px(484), ui::text(), "Novus OS / Nuomi: GPLv2   Noto Sans SC: OFL 1.1");
    w.text(ui::content_x() + 14, ui::px(508), ui::text(), "Unifont: GPLv2 + font exception   nsh: help licenses");
}

fn about_button_x() -> i16 {
    ui::content_x() + ui::content_w() - 150
}

fn toggle_shortcuts(s: &mut State) {
    if let Some(previous) = s.help_from.take() {
        s.page = previous;
        if previous == Page::Update { refresh_updates(s); }
    } else {
        s.help_from = Some(s.page);
        s.page = Page::About;
    }
}

fn hotkey_name(i: usize) -> &'static str {
    match i {
        sinfo::HOTKEY_LAUNCHER => ui::l("打开启动器", "Open launcher"),
        sinfo::HOTKEY_CLOSE_WINDOW => ui::l("关闭当前窗口", "Close window"),
        sinfo::HOTKEY_WINDOW_NEXT => ui::l("切换下一个窗口", "Next window"),
        sinfo::HOTKEY_WINDOW_PREV => ui::l("切换上一个窗口", "Previous window"),
        sinfo::HOTKEY_SHOW_DESKTOP => ui::l("显示桌面", "Show desktop"),
        sinfo::HOTKEY_PREVIEW => ui::l("快捷键预览", "Shortcut preview"),
        sinfo::HOTKEY_IME_TOGGLE => ui::l("切换输入法", "Switch input method"),
        _ => "",
    }
}

fn chord_buf(key: u32, mods: u32) -> ui::Buf {
    let mut b = ui::Buf::new();

    if mods & sinfo::MOD_CTRL as u32 != 0 {
        b.s("Ctrl+");
    }
    if mods & sinfo::MOD_ALT as u32 != 0 {
        b.s("Alt+");
    }
    if mods & sinfo::MOD_SHIFT as u32 != 0 {
        b.s("Shift+");
    }
    let name = match key {
        wm::KEY_ESC => "Esc",
        wm::KEY_UP => "Up",
        wm::KEY_DOWN => "Down",
        wm::KEY_LEFT => "Left",
        wm::KEY_RIGHT => "Right",
        wm::KEY_DELETE => "Delete",
        wm::KEY_HOME => "Home",
        wm::KEY_END => "End",
        wm::KEY_TAB => "Tab",
        wm::KEY_ENTER => "Enter",
        wm::KEY_BACK => "Backspace",
        wm::KEY_F1 => "F1",
        wm::KEY_F2 => "F2",
        wm::KEY_F3 => "F3",
        wm::KEY_F4 => "F4",
        wm::KEY_F5 => "F5",
        wm::KEY_F6 => "F6",
        wm::KEY_F7 => "F7",
        wm::KEY_F8 => "F8",
        wm::KEY_F9 => "F9",
        wm::KEY_F10 => "F10",
        wm::KEY_F11 => "F11",
        wm::KEY_F12 => "F12",
        wm::KEY_PGUP => "PgUp",
        wm::KEY_PGDN => "PgDn",
        _ if key == ' ' as u32 => "Space",
        _ => "",
    };
    if !name.is_empty() {
        b.s(name);
    } else {
        if let Some(c) = core::char::from_u32(key) {
            let mut tmp = [0u8; 4];
            let up = c.to_ascii_uppercase();
            b.s(up.encode_utf8(&mut tmp));
        }
    }
    b
}

fn hotkey_row_y(i: usize) -> i16 {
    ui::px(140) + i as i16 * ui::px(44)
}

fn hotkey_edit_x() -> i16 {
    ui::content_x() + ui::content_w() - ui::px(164)
}

fn hotkey_toggle_x() -> i16 {
    hotkey_edit_x() + ui::px(52)
}

fn hotkey_reset_x() -> i16 {
    hotkey_toggle_x() + ui::px(52)
}

fn hotkey_conflict_note(action: u32) -> &'static str {
    match action as usize {
        sinfo::HOTKEY_LAUNCHER => ui::l(
            "冲突：该组合已用于「打开启动器」，未保存",
            "Conflict: that chord opens the launcher; not saved",
        ),
        sinfo::HOTKEY_CLOSE_WINDOW => ui::l(
            "冲突：该组合已用于「关闭当前窗口」，未保存",
            "Conflict: that chord closes the window; not saved",
        ),
        sinfo::HOTKEY_WINDOW_NEXT => ui::l(
            "冲突：该组合已用于「切换下一个窗口」，未保存",
            "Conflict: that chord is Next window; not saved",
        ),
        sinfo::HOTKEY_WINDOW_PREV => ui::l(
            "冲突：该组合已用于「切换上一个窗口」，未保存",
            "Conflict: that chord is Previous window; not saved",
        ),
        sinfo::HOTKEY_SHOW_DESKTOP => ui::l(
            "冲突：该组合已用于「显示桌面」，未保存",
            "Conflict: that chord shows the desktop; not saved",
        ),
        sinfo::HOTKEY_PREVIEW => ui::l(
            "冲突：该组合已用于「快捷键预览」，未保存",
            "Conflict: that chord opens the preview; not saved",
        ),
        sinfo::HOTKEY_IME_TOGGLE => ui::l(
            "冲突：该组合已用于「切换输入法」，未保存",
            "Conflict: that chord switches input method; not saved",
        ),
        _ => ui::l("冲突：该组合已被其他动作占用，未保存",
                   "Conflict: chord already in use; not saved"),
    }
}

fn page_hotkeys(w: &mut wm::Win, s: &State) {
    let cx = ui::content_x();
    let cw = ui::content_w();
    let top = ui::px(80);
    let x = cx + 14;
    let hk = s.hk;

    card(w, cx, top, cw, ui::px(456), ui::l("全局快捷键", "Global shortcuts"));

    if let Some(ci) = s.hk_capture {
        let mut b = ui::Buf::new();
        b.s(ui::l("正在录制：", "Recording: "))
            .s(hotkey_name(ci as usize))
            .s(ui::l(" — 请按下新的组合，Esc 取消", " — press a new chord, Esc cancels"));
        w.text(x, top + ui::px(38), s.accent, b.str());
    } else {
        w.text(
            x,
            top + ui::px(38),
            ui::dim(),
            ui::l(
                "点击「修改」后按下 Ctrl/Alt 组合键；冲突的组合会被拒绝。",
                "Click Set then press a Ctrl/Alt chord; conflicts are refused.",
            ),
        );
    }

    for i in 0..sinfo::HOTKEY_ACTIONS {
        let y = hotkey_row_y(i);
        let active = s.hk_capture == Some(i as u8);
        let (key, mods, enabled) = match hk {
            Some(h) if i < h.count as usize => {
                (h.key[i], h.mods[i], h.enabled[i] != 0)
            }
            _ => (0, 0, false),
        };

        if active {
            w.round_fill(x, y - ui::px(4), cw - 28, ui::px(38), 6, ui::row_sel());
        }
        w.text(x + 10, y + ui::px(10), ui::text(), hotkey_name(i));
        let chord = if enabled && key != 0 {
            chord_buf(key, mods)
        } else {
            let mut b = ui::Buf::new();
            b.s(ui::l("未绑定", "Unbound"));
            b
        };
        w.text(
            x + ui::px(150),
            y + ui::px(10),
            if enabled { s.accent } else { ui::dim() },
            chord.str(),
        );
        button(
            w,
            hotkey_edit_x(),
            y + ui::px(2),
            ui::px(48),
            ui::px(24),
            if active { ui::l("按下…", "Press…") } else { ui::l("修改", "Set") },
            s.accent,
            active,
            false,
        );
        button(
            w,
            hotkey_toggle_x(),
            y + ui::px(2),
            ui::px(48),
            ui::px(24),
            if enabled { ui::l("禁用", "Off") } else { ui::l("启用", "On") },
            s.accent,
            false,
            false,
        );
        button(
            w,
            hotkey_reset_x(),
            y + ui::px(2),
            ui::px(48),
            ui::px(24),
            ui::l("重置", "Reset"),
            s.accent,
            false,
            false,
        );
    }

    w.text(
        x,
        top + ui::px(408),
        ui::dim(),
        ui::l(
            "冲突的组合会被拒绝，并提示与哪个动作冲突。",
            "A conflicting chord is refused and names the action using it.",
        ),
    );
    w.text(
        x,
        top + ui::px(426),
        ui::dim(),
        ui::l(
            "修改即时生效并写入 hotkeys.cfg（Live 仅本次运行）。",
            "Changes apply immediately and save to hotkeys.cfg (RAM only on Live).",
        ),
    );
}

fn draw(w: &mut wm::Win, s: &State, menu: &ui::Menu) {
    w.clear();
    w.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    nav(w, s);

    /* The page title now sits on the same line as the nav heading and the
     * subtitle gets 10 px of air above the first card: at 24/60 the 32 px
     * title and the 16 px subtitle left only 4 px before the card edge,
     * which read as the text touching the card. */
    ui::head(w, ui::content_x(), ui::title_y(), PAGE_NAMES[page_index(s.page)]);
    w.text(ui::content_x(), ui::px(54), ui::dim(), PAGE_SUB[page_index(s.page)]);

    match s.page {
        Page::System => page_system(w, s),
        Page::Time => page_time(w, s),
        Page::Look => page_look(w, s),
        Page::Apps => page_apps(w, s),
        Page::Hotkeys => page_hotkeys(w, s),
        Page::Notify => page_notify(w, s),
        Page::Touch => page_touch(w, s),
        Page::Update => page_update(w, s),
        Page::About => page_about(w, s),
    }

    /* Footer: what just happened, plus the version. */
    w.shape(wm::OP_HLINE, 0, ui::ch() - 34, ui::cw(), 1, ui::line());
    if s.note.is_empty() {
        w.text(12, ui::ch() - 24, ui::dim(), "Novus OS 设置");
    } else {
        w.text(12, ui::ch() - 24, ui::text(), s.note);
    }
    let v = env!("NOVUS_VERSION");
    w.text(ui::cw() - 14 - ui::width(v), ui::ch() - 24, ui::dim(), v);
    menu.draw(w);
    /* One paint for the whole frame: every item is on the list by now. */
    w.invalidate();
}

/* ---- data ------------------------------------------------------------- */

fn load_stats(port: u64, st: &mut sinfo::Stats) {
    if let Some(s) = sinfo::stats(port) {
        *st = s;
    }
}

fn load_tasks(port: u64, out: &mut [sinfo::TaskRec; MAX_ROWS]) -> usize {
    let mut n = 0usize;
    let mut index = 0u16;

    while n < MAX_ROWS {
        let Some(page) = sinfo::tasks(port, index) else {
            break;
        };
        if page.h.n == 0 {
            break;
        }
        for i in 0..page.h.n as usize {
            if n < MAX_ROWS {
                out[n] = page.rec[i];
                n += 1;
            }
        }
        index += page.h.n as u16;
        if index >= page.h.total {
            break;
        }
    }
    n
}

/* ---- entry ------------------------------------------------------------ */

fn settings_menu(menu: &mut ui::Menu, x: i32, y: i32, s: &State) {
    if x < ui::nav_w() as i32 {
        menu.set(&[
            ui::MenuItem::new(ui::l("系统", "System"), 11, 0),
            ui::MenuItem::new(ui::l("时间", "Time"), 12, 0),
            ui::MenuItem::new(ui::l("个性化", "Personalization"), 13, 0),
            ui::MenuItem::new(ui::l("应用", "Apps"), 14, 0),
            ui::MenuItem::new(ui::l("快捷键", "Shortcuts"), 15, 0),
            ui::MenuItem::new(ui::l("通知", "Notifications"), 16, 0),
            ui::MenuItem::new(ui::l("触控", "Touch"), 17, 0),
            ui::MenuItem::new(ui::l("更新", "Update"), 18, 0),
            ui::MenuItem::new(ui::l("关于", "About"), 19, 0),
        ]);
    } else if s.install_ok {
        menu.set(&[
            ui::MenuItem::new(ui::l("刷新状态", "Refresh status"), 1, 0),
            ui::MenuItem::new(ui::l("打开安装程序", "Open installer"), 2, 0),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new(ui::l("系统", "System"), 11, 0),
            ui::MenuItem::new(ui::l("时间", "Time"), 12, 0),
            ui::MenuItem::new(ui::l("个性化", "Personalization"), 13, 0),
            ui::MenuItem::new(ui::l("应用", "Apps"), 14, 0),
            ui::MenuItem::new(ui::l("快捷键", "Shortcuts"), 15, 0),
            ui::MenuItem::new(ui::l("通知", "Notifications"), 16, 0),
            ui::MenuItem::new(ui::l("触控", "Touch"), 17, 0),
            ui::MenuItem::new(ui::l("更新", "Update"), 18, 0),
        ]);
    } else {
        menu.set(&[
            ui::MenuItem::new(ui::l("刷新状态", "Refresh status"), 1, 0),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new(ui::l("系统", "System"), 11, 0),
            ui::MenuItem::new(ui::l("时间", "Time"), 12, 0),
            ui::MenuItem::new(ui::l("个性化", "Personalization"), 13, 0),
            ui::MenuItem::new(ui::l("应用", "Apps"), 14, 0),
            ui::MenuItem::new(ui::l("快捷键", "Shortcuts"), 15, 0),
            ui::MenuItem::new(ui::l("通知", "Notifications"), 16, 0),
            ui::MenuItem::new(ui::l("触控", "Touch"), 17, 0),
            ui::MenuItem::new(ui::l("更新", "Update"), 18, 0),
        ]);
    }
    menu.open(x, y, ui::cw(), ui::ch());
}

fn settings_action(action: u16, w: &mut wm::Win, s: &mut State, sys_port: u64) {
    match action {
        1 => {
            load_stats(sys_port, &mut s.st);
            s.n_tasks = load_tasks(sys_port, &mut s.tasks);
            s.note = "状态已刷新";
        }
        /* Menu items have no geometry of their own - they replay a click at
         * the point the target is drawn, and handle_click then compares that
         * point with the scaled rectangle. The points below used to be the
         * design-space centres (196+13 for the button, 62+i*42+20 for the
         * rail), which only fall inside the target while the UI scale is 1.
         * At 1.12 the installer item asked for y=206 over a button drawn at
         * 219..248, and every rail row but the first missed its band by up
         * to 17 px, so the context menu did nothing except "system".
         * Derive each point from the same px() expression the hit test and
         * the painter use. */
        2 => {
            let x = ui::content_x() + ui::content_w() - ui::px(148) + ui::px(66);
            let y = ui::px(196) + ui::px(13);

            handle_click(w, s, x as i32, y as i32, sys_port)
        }
        11..=19 => {
            let i = (action - 11) as i16;
            let y = ui::px(62) + i * ui::px(42) + ui::px(20);

            handle_click(w, s, 12, y as i32, sys_port)
        }
        _ => {}
    }
}

fn cancel_hotkey_capture(s: &mut State, sys_port: u64) {
    if s.hk_capture.take().is_some() {
        if let Some(r) = sinfo::hotkey_capture(sys_port, false) {
            s.hk = Some(r);
        }
    }
}

fn handle_hotkey_key(s: &mut State, k: u32, mods: u8, sys_port: u64) {
    let Some(ci) = s.hk_capture else {
        return;
    };

    if k == wm::KEY_ESC {
        cancel_hotkey_capture(s, sys_port);
        s.note = "已取消录制快捷键";
        return;
    }
    let Some(r) = sinfo::hotkey_set(sys_port, ci as u32, k, mods & 0x07, true) else {
        s.note = "快捷键服务未响应";
        return;
    };
    s.hk = Some(r);
    match r.status {
        sinfo::HOTKEY_OK => {
            s.hk_capture = None;
            let _ = sinfo::hotkey_capture(sys_port, false);
            s.note = "快捷键已保存并立即生效";
        }
        sinfo::HOTKEY_ECONFLICT => {
            s.note = hotkey_conflict_note(r.conflict);
        }
        sinfo::HOTKEY_EINVAL => {
            s.note = ui::l(
                "快捷键必须包含 Ctrl 或 Alt（空格、F1–F12 等特殊键也可绑定）",
                "Chord needs Ctrl or Alt (Space, F1-F12 etc. also allowed)",
            );
        }
        _ => {
            s.note = "快捷键更新失败";
        }
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] settings up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else {
        sys::exit(1);
    };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else {
        sys::exit(2);
    };
    ui::init(sys_port);

    /* The window follows the screen: it takes a share of the display and
     * the layout is computed from the client area it ends up with, so the
     * same code reads well on a 1024x768 panel and on a 4K one. */
    let (wx, wy, cw, ch) = ui::window_size(sys_port, DESIGN_W, DESIGN_H);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H, "设置")
    else {
        sys::exit(3);
    };

    let mut s = State {
        page: Page::System,
        help_from: None,
        accent: ui::accent(),
        wallpaper: 0,
        mode: sinfo::MODE_LIGHT,
        displays: sinfo::Display {
            count: 0,
            out: [sinfo::DisplayOut {
                width: 0,
                height: 0,
                pref_width: 0,
                pref_height: 0,
                flags: 0,
            }; 4],
            gpu: [0; 24],
        },
        st: sinfo::Stats {
            uptime: 0,
            free_kb: 0,
            total_kb: 0,
            tasks: 0,
            windows: 0,
            ipc_sent: 0,
            ipc_drop: 0,
            accent: ui::accent(),
            wallpaper: 0,
        },
        tasks: [sinfo::TaskRec {
            pid: 0,
            ticks: 0,
            exit_code: 0,
            state: 0,
            slice: 0,
            name: [0; 14],
        }; MAX_ROWS],
        n_tasks: 0,
        hover: (-1, -1),
        confirm_pid: 0,
        confirm_left: 0,
        note: "",
        last_sec: 255,
        install_ok: false,
        svc: 0,
        updates: [sys::UpdateInfo::zeroed(); MAX_ROWS],
        n_updates: 0,
        pending_update: None,
        hk: None,
        hk_capture: None,
        notify_perm: [sinfo::NotifyPerm::EMPTY; sinfo::NOTIFY_APP_MAX],
        n_notify: 0,
        notify_unread: 0,
        notify_total: 0,
        notify_version: 0,
        touch: touch_defaults(),
    };

    ui::set_layout(cw, ch, DESIGN_W, DESIGN_H);

    let mut menu = ui::Menu::new();
    if let Some(t) = sinfo::theme(sys_port) {
        s.accent = t.accent;
        s.wallpaper = t.wallpaper;
        s.mode = t.mode;
    }
    s.displays = sinfo::display(sys_port).unwrap_or(s.displays);
    s.install_ok = sinfo::install_available(sys_port);
    load_stats(sys_port, &mut s.st);
    s.n_tasks = load_tasks(sys_port, &mut s.tasks);
    s.hk = sinfo::hotkeys(sys_port);
    load_notify(sys_port, &mut s);
    load_touch(sys_port, &mut s);
    draw(&mut win, &s, &menu);

    let mut idle = 0u32;
    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    if s.hk_capture.is_some() {
                        let _ = sinfo::hotkey_capture(sys_port, false);
                    }
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if s.hk_capture.is_some() && m.kind == wm::MOUSE_DOWN =>
                {
                    cancel_hotkey_capture(&mut s, sys_port);
                    s.note = "已取消录制快捷键";
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Key(k, m) if s.hk_capture.is_some() => {
                    handle_hotkey_key(&mut s, k, m, sys_port);
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    menu.motion(m.x, m.y);
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    settings_menu(&mut menu, m.x, m.y, &s);
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        settings_action(action, &mut win, &mut s, sys_port);
                    } else {
                        menu.close();
                    }
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    settings_menu(&mut menu, m.x, m.y, &s);
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC && menu.is_open() => {
                    menu.close();
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC && s.pending_update.is_some() => {
                    s.pending_update = None;
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Key(k, _) if !menu.is_open() && s.pending_update.is_none()
                    && (k == wm::KEY_F1 || (k == wm::KEY_ESC && s.help_from.is_some())) =>
                {
                    toggle_shortcuts(&mut s);
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Mouse(m)
                    if !menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    handle_click(&mut win, &mut s, m.x, m.y, sys_port);
                    draw(&mut win, &s, &menu);
                }
                wm::Ev::Mouse(m) if !menu.is_open() => {
                    /* Hover only needs a repaint when the nav rail changes
                     * highlight; everything else is static between clicks. */
                    let old = s.hover;
                    s.hover = (m.x as i16, m.y as i16);
                    /* Same axis as nav(): the items start at px(62) and pitch
                     * px(42). The bare 62/42 band stopped at row 3 on a
                     * 1.5x window, so moving the pointer over "更新" and
                     * "关于" never repainted the rail and those two rows had
                     * no hover highlight at all. */
                    let nav_area = |p: (i16, i16)| {
                        p.0 < ui::nav_w()
                            && p.1 >= ui::px(62)
                            && p.1 < ui::px(62) + PAGES.len() as i16 * ui::px(42)
                    };
                    if nav_area(old) || nav_area(s.hover) {
                        draw(&mut win, &s, &menu);
                    }
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        draw(&mut win, &s, &menu);
                    }
                }
                _ => {}
            }
        }

        idle += 1;
        if ui::poll(sys_port) {
            if let Some(t) = sinfo::theme(sys_port) {
                s.accent = t.accent;
                s.wallpaper = t.wallpaper;
                s.mode = t.mode;
            }
            /* Outputs only change when the firmware finds another display,
             * but a hot-plugged monitor is exactly when the page must not
             * show stale data. */
            if let Some(d) = sinfo::display(sys_port) {
                s.displays = d;
            }
            draw(&mut win, &s, &menu);
        }
        if s.confirm_left > 0 {
            s.confirm_left -= 1;
            if s.confirm_left == 0 && s.confirm_pid != 0 {
                s.confirm_pid = 0;
                draw(&mut win, &s, &menu);
            }
        }
        if idle >= 40 {
            idle = 0;
            if s.page == Page::System || s.page == Page::Apps {
                load_stats(sys_port, &mut s.st);
                s.n_tasks = load_tasks(sys_port, &mut s.tasks);
                if s.page == Page::System {
                    s.install_ok = sinfo::install_available(sys_port);
                }
                draw(&mut win, &s, &menu);
            } else if s.page == Page::Time {
                /* The clock is the only thing on this page that moves by
                 * itself; repainting on every idle would push a burst of
                 * shape and text messages through the WM queue twice a second
                 * (B-36 was exactly that, with the stats pages). */
                let sec = match sys::localtime() {
                    Some(t) => t.second,
                    None => 255,
                };

                if sec != s.last_sec {
                    s.last_sec = sec;
                    draw(&mut win, &s, &menu);
                }
            } else if s.page == Page::Update && s.pending_update.is_none() {
                refresh_updates(&mut s);
                draw(&mut win, &s, &menu);
            } else if s.page == Page::Notify {
                let old_ver = s.notify_version;
                let old_unread = s.notify_unread;
                let old_total = s.notify_total;

                load_notify(sys_port, &mut s);
                if s.notify_version != old_ver || s.notify_unread != old_unread
                    || s.notify_total != old_total
                {
                    draw(&mut win, &s, &menu);
                }
            } else if s.page == Page::Touch {
                load_touch(sys_port, &mut s);
                draw(&mut win, &s, &menu);
            }
        }
        /* B-36: one tick per iteration, so the `idle >= 40` refresh above
         * really is the 0.4 s it was written to be. With yield_now() the
         * counter measured loop iterations - the window re-read sysinfo and
         * repainted itself hundreds of times a second and swamped the WM's
         * queue with shape and text messages. */
        sys::sleep_ticks(1);
    }
}

fn handle_click(w: &mut wm::Win, s: &mut State, x: i32, y: i32, sys_port: u64) {
    if s.hk_capture.is_some() {
        cancel_hotkey_capture(s, sys_port);
        s.note = "已取消录制快捷键";
    }
    /* Navigation rail. */
    if x < ui::nav_w() as i32 {
        for (i, p) in PAGES.iter().enumerate() {
            let top = ui::px(62) + i as i16 * ui::px(42);

            if y >= top as i32 && y < (top + ui::px(40)) as i32 {
                s.page = *p;
                s.help_from = None;
                s.pending_update = None;
                s.note = "";
                if *p == Page::System {
                    s.install_ok = sinfo::install_available(sys_port);
                }
                if *p == Page::Hotkeys {
                    s.hk = sinfo::hotkeys(sys_port);
                }
                if *p == Page::Update {
                    refresh_updates(s);
                }
                if *p == Page::Notify {
                    load_notify(sys_port, s);
                }
                if *p == Page::Touch {
                    load_touch(sys_port, s);
                }
                return;
            }
        }
        return;
    }

    match s.page {
        Page::System => {
            let bx = ui::content_x() + ui::content_w() - ui::px(148);
            let by = ui::px(196);

            if x >= bx as i32 && x < (bx + ui::px(132)) as i32
                && y >= by as i32 && y < (by + ui::px(26)) as i32
            {
                if s.install_ok {
                    match sinfo::spawn_name(sys_port, "setup") {
                        Some(0) | Some(-100) => s.note = "安装程序已启动",
                        _ => {}
                    }
                }
            /* The memory row is drawn at px(450) inside the "resources" card;
             * a bare 300..320 sat in empty space above that card, so the hint
             * fired when the outputs card was clicked and never on the row it
             * describes. */
            } else if x >= (ui::content_x() + ui::px(14)) as i32
                && x < (ui::content_x() + ui::content_w() - ui::px(14)) as i32
                && y >= ui::px(450) as i32
                && y < (ui::px(450) + ui::px(16)) as i32
            {
                s.note = "内存数据来自内核分页器";
            }
        }
        Page::Time => {
            /* The steppers ask the kernel for the *current* offset first, so a
             * click that lands while the zone was changed from the shell (or
             * by a previous click this same frame) steps from what the clock
             * actually shows instead of from a stale copy of it. */
            let mut target: Option<i64> = None;

            if in_rect(x, y, tz_dec_rect()) || in_rect(x, y, tz_inc_rect()) {
                /* No readable zone is a refusal, not an offset: start the
                 * stepper from UTC rather than from the errno. */
                let base = sys::tz_hours().unwrap_or(0);
                let step = if in_rect(x, y, tz_dec_rect()) { -1 } else { 1 };

                target = Some(base + step);
            } else {
                for i in 0..TZ_PRESETS.len() {
                    if in_rect(x, y, tz_preset_rect(i as i16)) {
                        target = Some(TZ_PRESETS[i]);
                    }
                }
            }
            if let Some(h) = target {
                let max = novus_apps::tzfmt::TZ_MAX;
                let want = h.clamp(-max, max);

                if h != want {
                    /* The clamp used to be silent: at +14 a click on "+" still
                     * called the kernel with +14 and then said "updated", so
                     * the page confirmed a change that never happened. Say
                     * which end the stepper is against and skip the call. */
                    s.note = if h > want {
                        ui::l("已到上限 UTC+14:00", "UTC+14:00 is the upper limit")
                    } else {
                        ui::l("已到下限 UTC-14:00", "UTC-14:00 is the lower limit")
                    };
                } else if sys::tz_set(want) {
                    s.note = ui::l("时区已更新", "Time zone updated");
                } else {
                    s.note = ui::l("内核拒绝了该时区", "The kernel rejected that zone");
                }
            }
        }
        Page::Look => {
            /* Language buttons. */
            for i in 0..2usize {
                let px = ui::content_x() + 14 + i as i16 * ui::px(150);
                let py = ui::px(LANGUAGE_Y);

                if x >= px as i32 && x < (px + ui::px(136)) as i32
                    && y >= py as i32 && y < (py + ui::px(28)) as i32
                {
                    if let Some(t) = sinfo::set_lang(sys_port, i as u32) {
                        lang::set(t.lang);
                        s.note = if i == 0 { "已切换到中文" } else { "Switched to English" };
                    }
                    return;
                }
            }
            /* Theme mode buttons. */
            for i in 0..3usize {
                let px = ui::content_x() + 14 + i as i16 * ui::px(154);
                let py = ui::px(THEME_Y);

                if x >= px as i32 && x < (px + ui::px(140)) as i32
                    && y >= py as i32 && y < (py + ui::px(30)) as i32
                {
                    if let Some(t) = sinfo::set_theme(sys_port, sinfo::THEME_MODE, i as u32) {
                        s.mode = t.mode;
                        s.accent = t.accent;
                        ui::set_palette(t.resolved == 1);
                        ui::set_accent_rgb(t.accent);
                        s.note = match i {
                            0 => "已切换到浅色主题",
                            1 => "已切换到深色主题",
                            _ => "主题跟随时间（19:00 后深色）",
                        };
                    }
                    return;
                }
            }
            /* Accent swatches. */
            for (i, c) in PRESETS.iter().enumerate() {
                let px = ui::content_x() + 14 + (i % 4) as i16 * ui::px(62);
                let py = ui::px(ACCENT_Y) + (i / 4) as i16 * ui::px(38);

                if x >= (px - ui::px(2)) as i32 && x < (px + ui::px(46)) as i32
                    && y >= (py - ui::px(2)) as i32 && y < (py + ui::px(28)) as i32
                {
                    if let Some(t) = sinfo::set_theme(sys_port, sinfo::THEME_ACCENT, *c) {
                        s.accent = t.accent;
                        ui::set_accent_rgb(t.accent);
                        s.note = "已应用强调色";
                    }
                    return;
                }
            }
            /* Wallpaper previews. */
            for i in 0..PAPERS.len() {
                let px = ui::content_x() + 14 + (i % 4) as i16 * ui::px(124);
                let py = ui::px(WALLPAPER_Y) + (i / 4) as i16 * ui::px(WALLPAPER_ROW);

                if x >= px as i32 && x < (px + ui::px(112)) as i32
                    && y >= py as i32 && y < (py + ui::px(34)) as i32
                {
                    if let Some(t) = sinfo::set_theme(sys_port, sinfo::THEME_WALLPAPER, i as u32) {
                        s.wallpaper = t.wallpaper;
                        s.note = "已更换桌面背景";
                    }
                    return;
                }
            }
        }
        Page::Apps => {
            /* "结束" buttons on the running list. */
            let mut shown = 0usize;
            for i in 0..APPS.len() {
                let Some(t) = running_for(s, i) else {
                    continue;
                };
                let by = ui::px(112) + shown as i16 * ui::px(36);
                let bx = ui::content_x() + ui::content_w() - ui::px(84);

                shown += 1;
                if x >= bx as i32 && x < (bx + ui::px(70)) as i32
                    && y >= by as i32 && y < (by + ui::px(24)) as i32
                {
                    if s.confirm_pid == t.pid {
                        /* Second click inside the window: really end it. */
                        let pid = t.pid;
                        let me = sys::getpid();

                        s.confirm_pid = 0;
                        if pid == me {
                            /* Ending ourselves: asking the kernel first
                             * would destroy our inbox and leave this call
                             * waiting for a reply that can never arrive.
                             * Close the window and exit instead - the
                             * scheduler does the rest. */
                            w.destroy();
                            sys::exit(0);
                        }
                        let rc = sinfo::kill(sys_port, pid);

                        s.note = match rc {
                            Some(0) => "已结束所选应用",
                            Some(-2) => "该系统任务不可结束",
                            _ => "无法结束该应用",
                        };
                        s.n_tasks = load_tasks(sys_port, &mut s.tasks);
                    } else {
                        s.confirm_pid = t.pid;
                        s.confirm_left = 75; /* ~3 s at the idle cadence */
                        s.note = "再次点击确认结束";
                    }
                    return;
                }
            }
            /* Launch buttons (layout must match page_apps: 118 px wide, 8 px gap). */
            for i in 0..APPS.len() {
                let bx = ui::content_x() + 14 + i as i16 * ui::px(126);

                /* A running app is not a dead button: the kernel turns this
                 * request into "raise and focus the window that is already
                 * up", the same answer the dock gives. The click used to be
                 * dropped here (`&& !running`), so the row did nothing at all
                 * while the app sat buried behind this window. */
                if x >= bx as i32 && x < (bx + ui::px(118)) as i32
                    && y >= ui::px(318) as i32 && y < (ui::px(318) + ui::px(28)) as i32
                {
                    s.note = match sinfo::spawn_name(sys_port, APPS[i]) {
                        Some(0) => "已启动应用",
                        Some(-100) => "已切换到该应用",
                        _ => "无法启动该应用",
                    };
                    return;
                }
            }
        }
        Page::Hotkeys => {
            for i in 0..sinfo::HOTKEY_ACTIONS {
                let row_y = hotkey_row_y(i);
                let by = row_y + ui::px(2);
                let in_row_y = (y as i16) >= by && (y as i16) < by + ui::px(24);
                let (key, mods, enabled) = match s.hk {
                    Some(h) if i < h.count as usize => {
                        (h.key[i], h.mods[i], h.enabled[i] != 0)
                    }
                    _ => (0, 0, false),
                };

                if in_row_y {
                    let edit_x = hotkey_edit_x();
                    let toggle_x = hotkey_toggle_x();
                    let reset_x = hotkey_reset_x();

                    if (x as i16) >= edit_x && (x as i16) < edit_x + ui::px(48) {
                        if let Some(r) = sinfo::hotkey_capture(sys_port, true) {
                            s.hk = Some(r);
                            s.hk_capture = Some(i as u8);
                            s.note = "请按下新的快捷键组合，Esc 取消";
                        } else {
                            s.note = "无法进入快捷键录制";
                        }
                        return;
                    }
                    if (x as i16) >= toggle_x && (x as i16) < toggle_x + ui::px(48) {
                        if key != 0 {
                            if let Some(r) = sinfo::hotkey_set(
                                sys_port, i as u32, key, mods as u8, !enabled,
                            ) {
                                s.hk = Some(r);
                                s.note = match r.status {
                                    sinfo::HOTKEY_OK if enabled => "已禁用该快捷键",
                                    sinfo::HOTKEY_OK => "已启用该快捷键",
                                    sinfo::HOTKEY_ECONFLICT => {
                                        hotkey_conflict_note(r.conflict)
                                    }
                                    _ => "快捷键更新失败",
                                };
                            }
                        }
                        return;
                    }
                    if (x as i16) >= reset_x && (x as i16) < reset_x + ui::px(48) {
                        if let Some(r) = sinfo::hotkey_reset(sys_port, i as u32) {
                            s.hk = Some(r);
                            s.note = match r.status {
                                sinfo::HOTKEY_OK => "已恢复该动作的默认快捷键",
                                sinfo::HOTKEY_ECONFLICT => {
                                    hotkey_conflict_note(r.conflict)
                                }
                                _ => "重置快捷键失败",
                            };
                        }
                        return;
                    }
                }
            }
        }
        Page::Notify => {
            if in_rect(x, y, notify_test_rect()) {
                let time_hm = match sys::localtime() {
                    Some(t) => (t.hour as u16) * 60 + t.minute as u16,
                    None => 0xFFFF,
                };
                s.note = match sinfo::notify_post(
                    sys_port,
                    sinfo::NOTIFY_APP_SETTINGS,
                    "测试通知",
                    "这是一条来自设置应用的测试通知",
                    time_hm,
                ) {
                    Some(r) => match r.status {
                        0 => ui::l("测试通知已发送（将弹出）", "Test notification sent (will pop up)"),
                        1 => ui::l("设置应用为静默权限：仅记录历史", "Settings is silent: history only"),
                        2 => ui::l("设置应用通知已被拒绝：未发送", "Settings notifications are denied"),
                        _ => ui::l("通知参数无效", "Invalid notification"),
                    },
                    None => ui::l("发送通知失败", "Failed to send notification"),
                };
                load_notify(sys_port, s);
                return;
            }
            if in_rect(x, y, notify_readall_rect()) {
                if sinfo::notify_mark_all_read(sys_port).is_some() {
                    s.note = ui::l("已将全部通知标为已读", "All notifications marked read");
                }
                load_notify(sys_port, s);
                return;
            }
            if in_rect(x, y, notify_clear_rect()) {
                if sinfo::notify_clear_history(sys_port).is_some() {
                    s.note = ui::l("已清空通知历史", "Notification history cleared");
                }
                load_notify(sys_port, s);
                return;
            }
            if in_rect(x, y, notify_reset_rect()) {
                if sinfo::notify_reset_perms(sys_port).is_some() {
                    s.note = ui::l("已恢复默认通知权限（全部允许）", "Notification permissions reset to allow");
                }
                load_notify(sys_port, s);
                return;
            }
            for i in 0..s.n_notify.min(sinfo::NOTIFY_APP_MAX) {
                for m in 0..3usize {
                    if in_rect(x, y, notify_mode_rect(i, m)) {
                        let p = s.notify_perm[i];
                        if let Some(r) = sinfo::notify_set_perm(sys_port, p.app, m as u8) {
                            s.note = if r.status == 0 {
                                match m {
                                    0 => ui::l("已允许该应用弹出通知", "Popup notifications allowed"),
                                    1 => ui::l("已设为静默：仅记录历史", "Silent: history only"),
                                    _ => ui::l("已拒绝该应用通知", "Notifications denied"),
                                }
                            } else {
                                ui::l("通知权限未改变", "Permission unchanged")
                            };
                        } else {
                            s.note = ui::l("无法修改通知权限", "Could not change permission");
                        }
                        load_notify(sys_port, s);
                        return;
                    }
                }
            }
        }
        Page::Touch => {
            if in_rect(x, y, touch_reset_rect()) {
                if let Some(r) = sinfo::touch_reset(sys_port) {
                    s.touch = r;
                    s.note = ui::l("已恢复默认触控设置", "Touch settings reset");
                } else {
                    s.note = ui::l("无法恢复默认设置", "Could not reset touch settings");
                }
                return;
            }
            let mut t = s.touch;
            let mut changed = false;
            let mut note = "";

            for m in 0..3usize {
                if in_rect(x, y, touch_mode_rect(m)) {
                    t.flags &= !0x30;
                    t.flags |= (m as u32) << sinfo::TOUCH_F_MODE_SHIFT;
                    if m == 2 {
                        t.flags &= !sinfo::TOUCH_F_ENABLED;
                    } else {
                        t.flags |= sinfo::TOUCH_F_ENABLED;
                    }
                    changed = true;
                    note = match m {
                        0 => ui::l("触控模式：自动", "Touch mode: Auto"),
                        1 => ui::l("触控模式：全部手势", "Touch mode: Full gestures"),
                        _ => ui::l("触控模式：兼容指针", "Touch mode: Pointer"),
                    };
                }
            }
            let gesture_masks = [
                sinfo::TOUCH_F_SCROLL,
                sinfo::TOUCH_F_PINCH,
                sinfo::TOUCH_F_EDGE,
            ];
            for (i, mask) in gesture_masks.iter().enumerate() {
                if in_rect(x, y, touch_gesture_rect(i)) {
                    t.flags ^= mask;
                    changed = true;
                    note = ui::l("手势开关已更新", "Gesture toggled");
                }
            }
            for i in 0..4usize {
                if in_rect(x, y, touch_orient_rect(i)) {
                    t.orientation = i as u32;
                    changed = true;
                    note = ui::l("屏幕方向已更新", "Panel orientation updated");
                }
            }
            for i in 0..2usize {
                if in_rect(x, y, touch_invert_rect(i)) {
                    let mask = if i == 0 {
                        sinfo::TOUCH_F_INVERT_X
                    } else {
                        sinfo::TOUCH_F_INVERT_Y
                    };
                    t.invert ^= mask;
                    changed = true;
                    note = ui::l("坐标轴反转已更新", "Axis inversion updated");
                }
            }
            let opts: [&[u32]; 4] = [
                &[400, 500, 650, 800],
                &[10, 14, 18, 24],
                &[40, 56, 72, 96],
                &[16, 24, 36, 48],
            ];
            let values = [t.long_press_ms, t.tap_slop, t.swipe_threshold, t.edge_width];
            for i in 0..4usize {
                if in_rect(x, y, touch_cycle_rect(i)) {
                    let arr = opts[i];
                    let mut idx = 0usize;
                    for (j, v) in arr.iter().enumerate() {
                        if *v == values[i] {
                            idx = j;
                        }
                    }
                    let next = arr[(idx + 1) % arr.len()];
                    match i {
                        0 => t.long_press_ms = next,
                        1 => t.tap_slop = next,
                        2 => t.swipe_threshold = next,
                        _ => t.edge_width = next,
                    }
                    changed = true;
                    note = ui::l("手势参数已循环切换", "Gesture parameter cycled");
                }
            }
            if changed {
                if let Some(r) = sinfo::touch_set(sys_port, &t) {
                    s.touch = r;
                    s.note = note;
                } else {
                    s.note = ui::l("无法保存触控设置", "Could not save touch settings");
                }
            }
        }
        Page::Update => {
            let bx = ui::content_x() + ui::content_w() - ui::px(132);
            let hit = |left: i16, top: i16| {
                x >= left as i32 && x < (left + ui::px(116)) as i32 &&
                y >= top as i32 && y < (top + ui::px(26)) as i32
            };
            if let Some(action) = s.pending_update {
                if hit(ui::content_x() + ui::px(16), ui::px(222)) {
                    s.pending_update = None;
                } else if hit(bx, ui::px(222)) {
                    s.pending_update = None;
                    let rc = match action {
                        UpdateAction::Rollback => sys::update_rollback([0; 8]),
                        UpdateAction::Local => sys::update_apply_local(LOCAL_UPDATE.as_bytes()),
                        UpdateAction::Remote(uuid) => sys::update_install(uuid),
                    };
                    s.note = match rc {
                        0 if matches!(action, UpdateAction::Rollback) =>
                            ui::l("已回復最近更新", "Last update rolled back"),
                        0 => ui::l("更新已安裝", "Update installed"),
                        -1 => ui::l("請登入已安裝的可寫系統並確認發行公鑰",
                                    "Sign in on a writable installation and check the release key."),
                        -2 | -3 => ui::l("更新包格式或長度不符", "Invalid update format or size"),
                        -5 => ui::l("備份或安裝空間不足", "Not enough space to back up or install"),
                        -6 if matches!(action, UpdateAction::Rollback) =>
                            ui::l("沒有可還原的備份", "No rollback backup"),
                        -7 => ui::l("請先回復上次未完成的更新", "Roll back the pending update first"),
                        -8 => ui::l("更新包驗證失敗", "Package verification failed"),
                        _ if matches!(action, UpdateAction::Rollback) =>
                            ui::l("回復失敗，請保留備份", "Rollback failed. Preserve the backup."),
                        _ => ui::l("更新失敗，請檢查來源及磁碟", "Update failed. Check the source and disk."),
                    };
                    refresh_updates(s);
                }
                return;
            }
            if hit(bx, ui::px(196)) {
                s.note = if sys::update_check() == 0 {
                    ui::l("已要求檢查更新", "Update check requested")
                } else {
                    ui::l("無法檢查更新", "Could not request update check")
                };
                refresh_updates(s);
                return;
            }
            if hit(bx - ui::px(256), ui::px(196)) {
                s.pending_update = Some(UpdateAction::Rollback);
            } else if hit(bx - ui::px(128), ui::px(196)) {
                // A file on removable media must never be trusted via the
                // public development key, even when it has the expected name.
                if env!("NOVU_RELEASE_PUBKEY").is_empty() {
                    s.note = ui::l("此版本尚未配置發行公鑰", "No release key configured in this build.");
                    return;
                }
                s.pending_update = Some(UpdateAction::Local);
            } else {
                for (i, u) in s.updates[..s.n_updates.min(6)].iter().enumerate() {
                    let top = ui::px(286) + i as i16 * ui::px(40) - ui::px(4);
                    if hit(bx, top) && u.state == 0 && u.lock & sys::UPDATE_INFO_REMOTE != 0 {
                        s.pending_update = Some(UpdateAction::Remote(u.uuid));
                        break;
                    }
                }
            }
            if s.pending_update.is_some() {
                s.note = "";
            }
        }
        Page::About => {
            let left = about_button_x() as i32;
            let top = ui::px(271) as i32;
            if (left..left + 136).contains(&x) && (top..top + 24).contains(&y) {
                toggle_shortcuts(s);
            }
        }
    }
}
