//! Novus Fluent component library for the built-in applications.
//!
//! One palette, two resolutions: `theme.rs` has the generated light and
//! dark tables, and the accessors below return the colour of the current
//! one. An application never writes a literal colour, so light/dark is a
//! switch here rather than a second set of drawing code.
//!
//! Cards, pill buttons and selection bars use the WM's v1.2 rounded ops.
//! Everything stays inside the 40-shape / 48-text budget the server
//! enforces; the client side counts and warns instead of silently losing
//! the tail of a frame.

use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, AtomicI16, AtomicU32, Ordering};

use crate::lang;
use crate::sinfo;
use crate::sys;
use crate::theme::{self, Palette};
use crate::wm;

static DARK: AtomicBool = AtomicBool::new(false);
static ACCENT: AtomicU32 = AtomicU32::new(0); /* 0 = palette accent */
static VERSION: AtomicU32 = AtomicU32::new(0);
static POLL: AtomicU32 = AtomicU32::new(0);

static FONT_READY: AtomicBool = AtomicBool::new(false);

/* One thread per process, and the table is written once before rendering. */
struct FontAdv(UnsafeCell<[i16; 256]>);
unsafe impl Sync for FontAdv {}
static FONT_ADV: FontAdv = FontAdv(UnsafeCell::new([6; 256]));

pub fn pal() -> &'static Palette {
    if DARK.load(Ordering::Relaxed) {
        &theme::DARK
    } else {
        &theme::LIGHT
    }
}

pub fn is_dark() -> bool {
    DARK.load(Ordering::Relaxed)
}

pub fn bg() -> u32 { pal().surface }
pub fn canvas() -> u32 { pal().canvas_top }
pub fn card_bg() -> u32 { pal().card }
pub fn row_bg() -> u32 { pal().card }
pub fn subtle() -> u32 { pal().subtle }
pub fn row_sel() -> u32 { pal().selection }
pub fn line() -> u32 { pal().stroke }
pub fn text() -> u32 { pal().text }
pub fn dim() -> u32 { pal().dim }
pub fn good() -> u32 { pal().success }
pub fn warn() -> u32 { pal().warn }
pub fn danger() -> u32 { pal().danger }

pub fn accent() -> u32 {
    let a = ACCENT.load(Ordering::Relaxed);

    if a == 0 { pal().accent } else { a }
}

/// Ink that stays readable on `bg`: the theme's on-accent colour for the
/// stock accent, a luminance decision for an override.
pub fn on_color(bg: u32) -> u32 {
    let r = (bg >> 16) & 0xFF;
    let g = (bg >> 8) & 0xFF;
    let b = bg & 0xFF;
    let luma = (r * 299 + g * 587 + b * 114) / 1000;

    if luma >= 150 { 0x00002436 } else { 0x00FFFFFF }
}

pub fn on_accent() -> u32 {
    on_color(accent())
}

fn apply(t: &sinfo::Theme) {
    DARK.store(t.resolved == 1, Ordering::Relaxed);
    ACCENT.store(if t.accent == pal().accent { 0 } else { t.accent }, Ordering::Relaxed);
    VERSION.store(t.version, Ordering::Relaxed);
}

/// One bilingual label: `l("磁盘", "Disk")`.
pub fn l(zh: &'static str, en: &'static str) -> &'static str {
    lang::l(zh, en)
}

/// Read theme and language once, before the first frame.
pub fn init(sys_port: u64) {
    if let Some(t) = sinfo::theme(sys_port) {
        apply(&t);
    }
    lang::init(sys_port);
    load_font_table();
}

/// Ask the renderer for the advances of codepoints 0..255. This has to
/// happen before anything calls `char_adv`: the TrueType face and the
/// built-in bitmap face do not agree on the ASCII cell width.
fn load_font_table() {
    let mut raw = [0u16; 256];
    if sys::font_table(&mut raw) != 0 {
        return;
    }
    unsafe {
        let table = &mut *FONT_ADV.0.get();
        for (dst, src) in table.iter_mut().zip(raw.iter()) {
            *dst = *src as i16;
        }
    }
    FONT_READY.store(true, Ordering::Relaxed);
}

/// Cheap poll (about once a second at 60 yields): true when either the
/// theme or the language changed and the window must be redrawn.
pub fn poll(sys_port: u64) -> bool {
    if POLL.fetch_add(1, Ordering::Relaxed) % 60 != 0 {
        return false;
    }
    let mut changed = false;

    if let Some(t) = sinfo::theme_now(sys_port) {
        if t.version != VERSION.load(Ordering::Relaxed) {
            apply(&t);
            changed = true;
        }
    }
    if lang::poll(sys_port) {
        changed = true;
    }
    changed
}

/// Settings applies a swatch locally; the reply carries the full state so
/// the panel repaints without a second round trip.
pub fn set_accent_rgb(rgb: u32) {
    ACCENT.store(rgb, Ordering::Relaxed);
}

pub fn set_palette(dark: bool) {
    DARK.store(dark, Ordering::Relaxed);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

/// The size every application was authored against. Layout values are
/// expressed in this space and scaled to the client area the window
/// actually got, so nothing depends on an absolute pixel constant.
pub const DESIGN_W: i16 = 720;
pub const DESIGN_H: i16 = 584;

/// Everything an application needs to place itself, derived from the size it
/// was given. No absolute coordinates: the navigation rail is a fraction of
/// the width, the content column is what is left, and every gap is a
/// multiple of the base spacing.
#[derive(Clone, Copy)]
pub struct Layout {
    pub w: i16,
    pub h: i16,
    /// Per-mille factor between the design space and this client area.
    pub scale: i16,
    pub pad: i16,
    pub gap: i16,
    pub row_h: i16,
    pub nav_w: i16,
    pub content_x: i16,
    pub content_w: i16,
    pub title_y: i16,
    pub subtitle_y: i16,
    pub footer_h: i16,
    /// True when the client is big enough for the double-height face.
    pub big_type: bool,
}

impl Layout {
    /// A design-space length converted into this client area.
    pub fn px(&self, v: i16) -> i16 {
        ((v as i32 * self.scale as i32 + 500) / 1000) as i16
    }
}

/// Build the layout for a client area. The scale follows the smaller of the
/// two axes so a wide-but-short window does not stretch the rows, and it is
/// clamped so the interface never becomes a postage stamp or a poster.
/// `design_w`/`design_h` are the size this application was authored
/// against; every other application has its own.
pub fn layout_for(w: i16, h: i16, design_w: i16, design_h: i16) -> Layout {
    let mut scale = ((w as i32) * 1000 / design_w as i32)
        .min((h as i32) * 1000 / design_h as i32);
    if scale < 700 {
        scale = 700;
    }
    if scale > 1500 {
        scale = 1500;
    }
    let s = scale as i16;
    let px = |v: i16| -> i16 { ((v as i32 * scale + 500) / 1000) as i16 };
    let nav_w = {
        let n = w / 5;
        if n < 140 {
            140
        } else if n > 230 {
            230
        } else {
            n
        }
    };
    let gap = px(12);
    let content_x = nav_w + gap;
    let mut content_w = w - content_x - px(16);
    if content_w < 240 {
        content_w = 240;
    }

    Layout {
        w,
        h,
        scale: s,
        pad: px(16),
        gap,
        row_h: px(28),
        nav_w,
        content_x,
        content_w,
        title_y: px(18),
        subtitle_y: px(54),
        footer_h: px(34),
        big_type: scale >= 1150,
    }
}

/// Draw a heading: the double-height face on a roomy client, the normal one
/// on a small one. The caller never has to know which.
pub fn head(w: &mut wm::Win, x: i16, y: i16, caption: &str) {
    if big_type() {
        w.text_big(x, y, text(), caption);
    } else {
        w.text(x, y, text(), caption);
    }
}

/// The size of the primary output, or 1024x768 when the kernel reports
/// nothing. Applications use it to choose a window that fits the screen.
pub fn display_size(sys_port: u64) -> (i16, i16) {
    if let Some(d) = sinfo::display(sys_port) {
        if d.count > 0 {
            let mut i = 0u32;
            while i < d.count && i < 4 {
                let o = d.out[i as usize];
                if o.width != 0 && o.height != 0 {
                    return (o.width as i16, o.height as i16);
                }
                i += 1;
            }
        }
    }
    (1024, 768)
}

/// A window that fits the screen: the authored size grown with the display
/// and never larger than the display itself. The bottom of the screen
/// belongs to the shell's taskbar, so the window is kept inside the work
/// area with a margin - the WM clamps a window that reaches into it, and a
/// clamped window is taller than the client area the application laid out
/// for.
pub fn window_size(sys_port: u64, design_w: i16, design_h: i16) -> (i16, i16, i16, i16) {
    let (dw, dh) = display_size(sys_port);
    let mut k = ((dw as i32) * 1000 / design_w as i32)
        .min((dh as i32) * 1000 / design_h as i32);
    if k < 1000 {
        k = 1000; /* never smaller than the authored size */
    }
    if k > 1600 {
        k = 1600;
    }
    let work_h = (dh as i32) - (dh as i32) / 8;
    let mut cw = ((design_w as i32) * k / 1000) as i16;
    let mut ch = ((design_h as i32) * k / 1000) as i16;
    if cw > dw {
        cw = dw;
    }
    if ch as i32 > work_h {
        ch = work_h as i16;
    }
    let x = (dw - cw) / 2;
    let y = (work_h as i16 - ch) / 2;
    (x, y, cw, ch)
}

// ---------------------------------------------------------------------------
// The live layout
// ---------------------------------------------------------------------------
//
// An application has exactly one window, so the layout of that window is a
// property of the process. Publishing it once keeps the drawing code free
// of absolute coordinates: it asks for `ui::content_x()` and gets the place
// that actually belongs to the size it was given.

static L_W: AtomicI16 = AtomicI16::new(DESIGN_W);
static L_H: AtomicI16 = AtomicI16::new(DESIGN_H);
static L_DW: AtomicI16 = AtomicI16::new(DESIGN_W);
static L_DH: AtomicI16 = AtomicI16::new(DESIGN_H);
static L_SCALE: AtomicI16 = AtomicI16::new(1000);
static L_NAV: AtomicI16 = AtomicI16::new(168);
static L_CX: AtomicI16 = AtomicI16::new(188);
static L_CW: AtomicI16 = AtomicI16::new(512);
static L_PAD: AtomicI16 = AtomicI16::new(16);
static L_GAP: AtomicI16 = AtomicI16::new(12);
static L_ROW: AtomicI16 = AtomicI16::new(28);
static L_TITLE: AtomicI16 = AtomicI16::new(18);
static L_SUB: AtomicI16 = AtomicI16::new(54);
static L_FOOT: AtomicI16 = AtomicI16::new(34);
static L_BIG: AtomicBool = AtomicBool::new(false);

/// Publish the layout of the client area this application received.
/// `design_w`/`design_h` are the size this application was authored
/// against, so the scale is relative to its own design and not to the
/// settings window.
pub fn set_layout(w: i16, h: i16, design_w: i16, design_h: i16) {
    let l = layout_for(w, h, design_w, design_h);

    L_DW.store(design_w, Ordering::Relaxed);
    L_DH.store(design_h, Ordering::Relaxed);
    L_W.store(l.w, Ordering::Relaxed);
    L_H.store(l.h, Ordering::Relaxed);
    L_SCALE.store(l.scale, Ordering::Relaxed);
    L_NAV.store(l.nav_w, Ordering::Relaxed);
    L_CX.store(l.content_x, Ordering::Relaxed);
    L_CW.store(l.content_w, Ordering::Relaxed);
    L_PAD.store(l.pad, Ordering::Relaxed);
    L_GAP.store(l.gap, Ordering::Relaxed);
    L_ROW.store(l.row_h, Ordering::Relaxed);
    L_TITLE.store(l.title_y, Ordering::Relaxed);
    L_SUB.store(l.subtitle_y, Ordering::Relaxed);
    L_FOOT.store(l.footer_h, Ordering::Relaxed);
    L_BIG.store(l.big_type, Ordering::Relaxed);
}

/// The window's client area changed (the user maximized or restored the
/// window): recompute the layout against the design size this application
/// published. Returns whether the area really moved, so the caller only
/// repaints when there is something new to draw. Without this an application
/// kept the geometry it was created with and painted a maximized window full
/// of empty space.
pub fn adopt_client_size(w: i16, h: i16) -> bool {
    if w == cw() && h == ch() {
        return false;
    }
    set_layout(w, h, L_DW.load(Ordering::Relaxed), L_DH.load(Ordering::Relaxed));
    true
}

/// The client width the window was given.
pub fn cw() -> i16 { L_W.load(Ordering::Relaxed) }
/// The client height the window was given.
pub fn ch() -> i16 { L_H.load(Ordering::Relaxed) }
/// A design-space length converted into the current client area.
pub fn px(v: i16) -> i16 {
    ((v as i32 * L_SCALE.load(Ordering::Relaxed) as i32 + 500) / 1000) as i16
}
pub fn nav_w() -> i16 { L_NAV.load(Ordering::Relaxed) }
pub fn content_x() -> i16 { L_CX.load(Ordering::Relaxed) }
pub fn content_w() -> i16 { L_CW.load(Ordering::Relaxed) }
pub fn pad() -> i16 { L_PAD.load(Ordering::Relaxed) }
pub fn gap() -> i16 { L_GAP.load(Ordering::Relaxed) }
pub fn row_h() -> i16 { L_ROW.load(Ordering::Relaxed) }
pub fn title_y() -> i16 { L_TITLE.load(Ordering::Relaxed) }
pub fn subtitle_y() -> i16 { L_SUB.load(Ordering::Relaxed) }
pub fn footer_h() -> i16 { L_FOOT.load(Ordering::Relaxed) }
pub fn big_type() -> bool { L_BIG.load(Ordering::Relaxed) }

// ---------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------

/// Advance of one character, mirroring nd_char_adv(): printable ASCII is the
/// 5x7 face at 6 px, everything else comes from the generated full-Unicode
/// table (0 for combining marks, 8 half width, 16 full width).
pub fn char_adv(c: char) -> i16 {
    let cp = c as u32;

    if cp < 256 && FONT_READY.load(Ordering::Relaxed) {
        return unsafe { (*FONT_ADV.0.get())[cp as usize] };
    }
    crate::unicode_data::adv(c)
}

/// Painted width of `s`, matching nd_text_width().
pub fn width(s: &str) -> i16 {
    let s = lang::tr(s);
    let mut w = 0;

    for c in s.chars() {
        w += char_adv(c);
    }
    w
}

/// Width at text scale 2 (used by `text_big`). Every cell scales, including
/// the 16 px CJK/Unicode cells, because the renderer scales the bitmap.
pub fn width_big(s: &str) -> i16 {
    let s = lang::tr(s);
    let mut w = 0;

    for c in s.chars() {
        w += char_adv(c) * 2;
    }
    w
}

/// Longest prefix of `s` that fits in `max_px`, cut on a codepoint edge.
/// English labels are wider than their Chinese source, so callers that
/// have a fixed column should clip rather than overdraw the neighbour.
pub fn fit<'a>(s: &'a str, max_px: i16) -> &'a str {
    let target = lang::tr(s);
    let mut used = 0i16;

    for (i, c) in target.char_indices() {
        let a = char_adv(c);
        if used + a > max_px {
            return &target[..i];
        }
        used += a;
    }
    target
}

/// A fixed-width text line. A column is 6 px, the ASCII cell; wide glyphs
/// occupy several columns, so padding is computed from the painted width
/// instead of from the byte count. Only whole codepoints are ever appended,
/// which keeps `str()` valid UTF-8.
pub struct Buf {
    b: [u8; 96],
    n: usize,
    w: i16,
}

impl Buf {
    pub fn new() -> Buf {
        Buf {
            b: [0u8; 96],
            n: 0,
            w: 0,
        }
    }

    fn push_str(&mut self, s: &str) {
        for c in s.chars() {
            let mut enc = [0u8; 4];
            let bytes = c.encode_utf8(&mut enc).as_bytes();

            /* Never split a codepoint: a partial UTF-8 sequence makes
             * str() return an empty string and the whole line disappears. */
            if self.n + bytes.len() > 95 {
                break;
            }
            for &byte in bytes {
                self.b[self.n] = byte;
                self.n += 1;
            }
            self.w += char_adv(c);
        }
    }

    /// 从头重写缓冲（软件全家桶第 21 批新增：绘制循环复用同一 Buf）。
    pub fn clear(&mut self) -> &mut Buf {
        self.n = 0;
        self.w = 0;
        self
    }

    /// 追加单个 ASCII 字节（软件全家桶第 21 批：翻牌面字符用）。
    pub fn byte(&mut self, b: u8) -> &mut Buf {
        if self.n < 95 {
            self.b[self.n] = b;
            self.n += 1;
            self.w += char_adv(b as char);
        }
        self
    }

    pub fn s(&mut self, s: &str) -> &mut Buf {
        self.push_str(s);
        self
    }

    pub fn num(&mut self, v: u32) -> &mut Buf {
        let mut tmp = [0u8; 12];
        let s = fmt_u32(v, &mut tmp);

        self.push_str(s);
        self
    }

    /// Pad with spaces up to column `c` (a column is 6 px).
    pub fn col(&mut self, c: usize) -> &mut Buf {
        while self.w < (c as i16) * 6 && self.n + 1 < 96 {
            self.b[self.n] = b' ';
            self.n += 1;
            self.w += 6;
        }
        self
    }

    pub fn str(&self) -> &str {
        core::str::from_utf8(&self.b[..self.n]).unwrap_or("")
    }
}

/// Decimal rendering into a stack buffer. Returns the slice as `&str`.
pub fn fmt_u32(v: u32, buf: &mut [u8]) -> &str {
    let mut digits = [0u8; 10];
    let mut n = 0;
    let mut v = v;

    if v == 0 {
        buf[0] = b'0';
        return core::str::from_utf8(&buf[..1]).unwrap_or("");
    }
    while v > 0 && n < digits.len() {
        digits[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    for i in 0..n {
        buf[i] = digits[n - 1 - i];
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

/// Same, with a ` KB`/` MB` suffix chosen from the magnitude.
pub fn fmt_size(bytes: u32, buf: &mut [u8]) -> &str {
    let (val, unit): (u32, &[u8]) = if bytes >= 1024 * 1024 {
        (bytes / (1024 * 1024), b" MB")
    } else {
        ((bytes + 1023) / 1024, b" KB")
    };
    let mut digits = [0u8; 10];
    let mut n = 0;
    let mut v = val;

    if v == 0 {
        buf[0] = b'0';
        n = 1;
    } else {
        while v > 0 && n < digits.len() {
            digits[n] = b'0' + (v % 10) as u8;
            v /= 10;
            n += 1;
        }
        for i in 0..n {
            buf[i] = digits[n - 1 - i];
        }
    }
    for (i, b) in unit.iter().enumerate() {
        buf[n + i] = *b;
    }
    core::str::from_utf8(&buf[..n + unit.len()]).unwrap_or("")
}

// ---------------------------------------------------------------------------
// Surfaces
// ---------------------------------------------------------------------------

/// Page frame: page title, one-line subtitle and a short accent underline.
/// The window chrome already carries the app name, so this is a content
/// header, not a second title bar.
pub fn page(w: &mut wm::Win, cw: i16, ch: i16, title: &str, subtitle: &str) {
    w.fill(0, 0, cw, ch, bg());
    w.text_big(20, 14, text(), title);
    w.text(20, 42, dim(), subtitle);
    w.fill(20, 64, cw - 40, 1, line());
    w.round_fill(20, 64, 44, 3, 2, accent());
}

/// Compact header used by the M8 apps (36 px band, title on the left).
/// New pages use `page`; this keeps existing layouts valid while the
/// applications migrate one screen at a time.
pub fn shell(w: &mut wm::Win, cw: i16, ch: i16, title: &str, _accent: u32) {
    w.fill(0, 0, cw, ch, bg());
    w.fill(0, 0, cw, 34, card_bg());
    w.fill(0, 33, cw, 1, line());
    w.round_fill(0, 33, 56, 3, 1, accent());
    w.text(12, 10, text(), title);
}

/// A card: rounded surface with a hairline border.
pub fn card(w: &mut wm::Win, x: i16, y: i16, cw: i16, ch: i16) {
    let card_r = theme::METRICS.radius_card as u8;
    w.round_fill(x, y, cw, ch, card_r, card_bg());
    w.round_frame(x, y, cw, ch, card_r, line());
}

/// Section label inside a page (12 px, secondary).
pub fn section(w: &mut wm::Win, x: i16, y: i16, label: &str) {
    w.text(x, y, dim(), label);
}

pub fn divider(w: &mut wm::Win, x: i16, y: i16, cw: i16) {
    w.fill(x, y, cw, 1, line());
}

/// A list row: optional selection block, label on the left, value on the
/// right, and a 3 px accent bar when selected. Returns the hit rectangle.
pub fn row(
    w: &mut wm::Win,
    y: i16,
    cw: i16,
    label: &str,
    value: &str,
    selected: bool,
    color: u32,
) -> (i16, i16, i16, i16) {
    let r = theme::METRICS.radius_list_row as u8;
    if selected {
        w.round_fill(4, y, cw - 8, 26, r, row_sel());
        w.round_fill(4, y + 5, 3, 16, 1, accent());
    } else {
        w.round_fill(4, y, cw - 8, 26, r, row_bg());
    }
    w.text(14, y + 6, if selected { text() } else { color }, label);
    if !value.is_empty() {
        let vw = width(value);
        w.text(cw - 12 - vw, y + 6, dim(), value);
    }
    (4, y, cw - 8, 26)
}

/// Rounded primary button. `color` is the fill; the caption colour is
/// derived so a custom accent stays readable.
pub fn button(w: &mut wm::Win, x: i16, y: i16, bw: i16, bh: i16, label: &str, color: u32) -> (i16, i16, i16, i16) {
    let r = theme::METRICS.radius_control as u8;
    w.round_fill(x, y, bw, bh, r, color);
    let tw = width(label);
    w.text(x + (bw - tw) / 2, y + (bh - 14) / 2, on_color(color), label);
    (x, y, bw, bh)
}

/// Secondary button: surface + hairline, used for cancel/back.
pub fn ghost(w: &mut wm::Win, x: i16, y: i16, bw: i16, bh: i16, label: &str) -> (i16, i16, i16, i16) {
    let r = theme::METRICS.radius_control as u8;
    w.round_fill(x, y, bw, bh, r, card_bg());
    w.round_frame(x, y, bw, bh, r, line());
    let tw = width(label);
    w.text(x + (bw - tw) / 2, y + (bh - 14) / 2, text(), label);
    (x, y, bw, bh)
}

/// Sidebar navigation item: selected gets a soft fill and an accent bar.
pub fn nav(w: &mut wm::Win, x: i16, y: i16, nw: i16, label: &str, selected: bool) -> (i16, i16, i16, i16) {
    let r = theme::METRICS.radius_control as u8;
    if selected {
        w.round_fill(x, y, nw, 32, r, row_sel());
        w.round_fill(x, y + 7, 3, 18, 1, accent());
        w.text(x + 14, y + 9, text(), label);
    } else {
        w.text(x + 14, y + 9, dim(), label);
    }
    (x, y, nw, 32)
}

/// Progress bar with a percentage caption.
pub fn progress(w: &mut wm::Win, x: i16, y: i16, pw: i16, permille: u16) {
    let fill = (pw as i32 * permille as i32 / 1000) as i16;
    let r = theme::METRICS.radius_progress as u8;

    w.round_fill(x, y, pw, 8, r, line());
    if fill > 2 {
        w.round_fill(x, y, fill, 8, r, accent());
    }
    let mut buf = [0u8; 8];
    let pct = (permille as u32 + 5) / 10;
    let s = fmt_u32(pct, &mut buf);

    w.text(x + pw + 8, y + 1, dim(), s);
}

/// Empty-state hint: a quiet line with a small accent dot.
pub fn empty(w: &mut wm::Win, x: i16, y: i16, label: &str) {
    w.round_fill(x, y + 4, 8, 8, 4, line());
    w.text(x + 16, y, dim(), label);
}

pub fn inside(r: (i16, i16, i16, i16), x: i32, y: i32) -> bool {
    let (rx, ry, rw, rh) = r;

    x >= rx as i32 && x < (rx + rw) as i32 && y >= ry as i32 && y < (ry + rh) as i32
}

/// Height of a list row, so callers do not repeat the number.
pub const ROW_H: i16 = 22;

// ---------------------------------------------------------------------------
// Context menu
// ---------------------------------------------------------------------------

/// Fixed capacity of a context menu. Applications never allocate; sixteen
/// entries leave room for richer app-specific action sets, separators and
/// checked state without heap allocation.
pub const MENU_MAX: usize = 16;
pub const MENU_DISABLED: u8 = 1;
pub const MENU_DANGER: u8 = 2;
pub const MENU_SEPARATOR: u8 = 4;
pub const MENU_CHECKED: u8 = 8;

const MENU_LABEL_MAX: usize = 48;
const MENU_HINT_MAX: usize = 20;
const MENU_ITEM_H: i16 = 26;
const MENU_SEP_H: i16 = 9;

#[derive(Clone, Copy)]
pub struct MenuItem {
    label: [u8; MENU_LABEL_MAX],
    len: u8,
    hint: [u8; MENU_HINT_MAX],
    hint_len: u8,
    pub action: u16,
    pub flags: u8,
}

impl MenuItem {
    /// `label` is stored in translated form so the menu can show dynamic
    /// names (file names, process names) without a lifetime parameter.
    pub fn new(label: &str, action: u16, flags: u8) -> MenuItem {
        let src = lang::tr(label);
        let bytes = src.as_bytes();
        let mut n = bytes.len().min(MENU_LABEL_MAX - 1);
        while n > 0 && n < bytes.len() && (bytes[n] & 0xC0) == 0x80 {
            n -= 1;
        }
        let mut item = MenuItem {
            label: [0u8; MENU_LABEL_MAX],
            len: n as u8,
            hint: [0u8; MENU_HINT_MAX],
            hint_len: 0,
            action,
            flags,
        };
        item.label[..n].copy_from_slice(&bytes[..n]);
        item
    }

    /// Attach a right-aligned shortcut hint (for example "Ctrl+S").
    pub fn with_hint(label: &str, hint: &str, action: u16, flags: u8) -> MenuItem {
        let mut item = MenuItem::new(label, action, flags);
        let bytes = hint.as_bytes();
        let n = bytes.len().min(MENU_HINT_MAX - 1);
        item.hint[..n].copy_from_slice(&bytes[..n]);
        item.hint_len = n as u8;
        item
    }

    pub fn label(&self) -> &str {
        core::str::from_utf8(&self.label[..self.len as usize]).unwrap_or("")
    }

    pub fn hint(&self) -> &str {
        core::str::from_utf8(&self.hint[..self.hint_len as usize]).unwrap_or("")
    }

    fn painted_width(&self) -> i16 {
        let mut w = self.label()[..].chars().fold(0i16, |acc, c| acc + char_adv(c));
        let hint = self.hint();
        if !hint.is_empty() {
            w += hint.chars().fold(0i16, |acc, c| acc + char_adv(c)) + 24;
        }
        if self.flags & MENU_CHECKED != 0 {
            w += 12;
        }
        w
    }

    fn hint_width(&self) -> i16 {
        self.hint()[..].chars().fold(0i16, |acc, c| acc + char_adv(c))
    }

    fn height(&self) -> i16 {
        if self.flags & MENU_SEPARATOR != 0 { MENU_SEP_H } else { MENU_ITEM_H }
    }
}

/// A theme-aware popup menu drawn inside the owning window's client area.
/// The window clips anything outside the client, so `open()` keeps the panel
/// inside `cw`/`ch` rather than depending on WM overlay support.
pub struct Menu {
    shown: bool,
    x: i16,
    y: i16,
    w: i16,
    count: usize,
    hover: i16,
    items: [MenuItem; MENU_MAX],
}

impl Menu {
    pub fn new() -> Menu {
        Menu {
            shown: false,
            x: 0,
            y: 0,
            w: 120,
            count: 0,
            hover: -1,
            items: [MenuItem::new("", 0, 0); MENU_MAX],
        }
    }

    pub fn set(&mut self, items: &[MenuItem]) {
        self.count = items.len().min(MENU_MAX);
        for i in 0..self.count {
            self.items[i] = items[i];
        }
        self.hover = -1;
    }

    pub fn is_open(&self) -> bool { self.shown }

    pub fn close(&mut self) {
        self.shown = false;
        self.hover = -1;
    }

    pub fn open(&mut self, x: i32, y: i32, cw: i16, ch: i16) {
        self.shown = true;
        self.hover = -1;
        let mut widest = 96i16;
        for i in 0..self.count {
            widest = widest.max(self.items[i].painted_width() + 28);
        }
        self.w = widest.min(cw.saturating_sub(8)).max(64);
        let h = self.height();
        let max_x = cw - self.w - 4;
        let max_y = ch - h - 4;
        let px = x as i16;
        let py = y as i16;
        self.x = if max_x <= 4 { 4 } else if px < 4 { 4 } else if px > max_x { max_x } else { px };
        self.y = if max_y <= 4 { 4 } else if py < 4 { 4 } else if py > max_y { max_y } else { py };
    }

    fn height(&self) -> i16 {
        let mut h = 8i16;
        for i in 0..self.count {
            h += self.items[i].height();
        }
        h
    }

    fn index_at(&self, x: i32, y: i32) -> Option<usize> {
        if !self.shown || !inside((self.x, self.y, self.w, self.height()), x, y) {
            return None;
        }
        let mut yy = self.y + 4;
        for i in 0..self.count {
            let ih = self.items[i].height();
            if y >= yy as i32 && y < (yy + ih) as i32 {
                return Some(i);
            }
            yy += ih;
        }
        None
    }

    pub fn contains(&self, x: i32, y: i32) -> bool {
        self.shown && inside((self.x, self.y, self.w, self.height()), x, y)
    }

    pub fn motion(&mut self, x: i32, y: i32) {
        self.hover = match self.index_at(x, y) {
            Some(i) if self.items[i].flags & MENU_DISABLED == 0
                && self.items[i].flags & MENU_SEPARATOR == 0 => i as i16,
            _ => -1,
        };
    }

    /// Resolve a click. Any click closes the menu; only an enabled item
    /// returns its action code.
    pub fn click(&mut self, x: i32, y: i32) -> Option<u16> {
        let action = match self.index_at(x, y) {
            Some(i) if self.items[i].flags & (MENU_DISABLED | MENU_SEPARATOR) == 0 => {
                Some(self.items[i].action)
            }
            _ => None,
        };
        self.close();
        action
    }

    pub fn draw(&self, w: &mut wm::Win) {
        if !self.shown {
            return;
        }
        let h = self.height();
        w.round_fill(self.x, self.y, self.w, h, 8, card_bg());
        w.round_frame(self.x, self.y, self.w, h, 8, line());
        w.fill(self.x + 2, self.y + 4, 2, h - 8, accent());
        let mut yy = self.y + 4;
        for i in 0..self.count {
            let it = &self.items[i];
            if it.flags & MENU_SEPARATOR != 0 {
                w.fill(self.x + 8, yy + 4, self.w - 16, 1, line());
                yy += MENU_SEP_H;
                continue;
            }
            let disabled = it.flags & MENU_DISABLED != 0;
            if i as i16 == self.hover && !disabled {
                w.round_fill(self.x + 4, yy, self.w - 8, MENU_ITEM_H - 2, 5, row_sel());
            }
            if it.flags & MENU_CHECKED != 0 {
                w.round_fill(self.x + 9, yy + (MENU_ITEM_H - 6) / 2, 6, 6, 3, accent());
            }
            let color = if disabled { dim() }
                else if it.flags & MENU_DANGER != 0 { danger() }
                else { text() };
            let lx = if it.flags & MENU_CHECKED != 0 { self.x + 18 } else { self.x + 14 };
            w.text(lx, yy + 5, color, it.label());
            let hint = it.hint();
            if !hint.is_empty() {
                let hx = self.x + self.w - 10 - it.hint_width();
                let lw = it.label()[..].chars().fold(0i16, |acc, c| acc + char_adv(c));
                if hx > lx + lw + 6 {
                    w.text(hx, yy + 5, dim(), hint);
                }
            }
            yy += MENU_ITEM_H;
        }
    }
}
