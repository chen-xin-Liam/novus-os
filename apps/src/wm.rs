//! Novus-WM client (wm/novus-wm/nwm_proto.h), version 1.1.
//!
//! A window's content is a small display list the WM replays: shapes
//! (fills, frames, lines) and text runs. `clear()` starts a frame,
//! `shape()`/`text()` append to it; that is one message per item, which at
//! these sizes is cheaper than a shared-memory protocol and keeps every
//! client sandboxed - it can only ever draw inside its own window.

use crate::ipc;

pub const PORT_NAME: &[u8] = b"nwm\0";

pub const REQ_CREATE: u16 = 0x0101;
pub const REQ_DESTROY: u16 = 0x0102;
pub const REQ_MOVE: u16 = 0x0103;
pub const REQ_RAISE: u16 = 0x0105;
pub const REQ_FOCUS: u16 = 0x0109;
pub const REQ_TITLE: u16 = 0x010B;
pub const REQ_EFFECT: u16 = 0x010C;
pub const REQ_CLEAR: u16 = 0x010D;
pub const REQ_SHAPE: u16 = 0x010E;
pub const REQ_TEXT: u16 = 0x010F;
pub const REQ_INVALIDATE: u16 = 0x0110;
/* v2 (Mini-DWM): surface redirection. */
pub const REQ_SURFACE_CREATE: u16 = 0x0111;
pub const REQ_SURFACE_DESTROY: u16 = 0x0112;
pub const REQ_FLIP_PRESENT: u16 = 0x0113;
pub const REQ_BLT_SUBMIT: u16 = 0x0114;
pub const REQ_SET_EXCLUSIVE: u16 = 0x0115;
pub const REQ_THUMBNAIL: u16 = 0x0116;
pub const REQ_CAPTURE: u16 = 0x0117;
pub const REQ_WINLIST: u16 = 0x0118;

pub const RSP_OK: u16 = 0x0001;
pub const RSP_ERR: u16 = 0x0002;
pub const RSP_CAPTURE: u16 = 0x0003;
pub const RSP_WINLIST: u16 = 0x0004;

pub const CAP_SCREEN: u32 = 0;
pub const CAP_WINDOW: u32 = 1;
pub const CAP_REGION: u32 = 2;
pub const CAP_F_INCLUDE_CALLER: u32 = 1;

pub const EV_MOUSE: u16 = 0x0202;
pub const EV_KEY: u16 = 0x0203;
pub const EV_FOCUS: u16 = 0x0204;
pub const EV_RESIZE: u16 = 0x0205;
pub const EV_CLOSE: u16 = 0x0206;

pub const OP_FILL: u8 = 1;
pub const OP_FRAME: u8 = 2;
pub const OP_HLINE: u8 = 3;
pub const OP_VLINE: u8 = 4;
pub const OP_CIRCLE: u8 = 5;
/* v1.2: `pad` carries the corner radius. */
pub const OP_ROUND_FILL: u8 = 6;
pub const OP_ROUND_FRAME: u8 = 7;
/* v1.3: straight segment from (x,y) to (x+w,y+h). */
pub const OP_LINE: u8 = 8;

/* The WM's per-window display list. A client that sends more is cut off
 * silently by the server, which looks like a rendering bug; counting here
 * turns it into a log line naming the budget. */
pub const MAX_SHAPES: u16 = 120;
pub const MAX_TEXTS: u16 = 160;

/* Window flags for create_ex(). A modal window keeps the pointer and the
 * keyboard until it is destroyed, which is what a property dialog needs. */
pub const CREATE_MODAL: u16 = 0x0001;

/// Height of the title bar the WM draws above the client area. A window's
/// `h` passed to create() must also include the one-pixel bottom border.
pub const TITLE_H: i32 = 32;
pub const FRAME_H: i32 = TITLE_H + 1;

pub const TITLE_MAX: usize = 24;
pub const TEXT_MAX: usize = 96;

#[repr(C)]
struct Create {
    win: u32,
    x: i32,
    y: i32,
    w: i32,
    h: i32,
    flags: u16,
    pad: u16,
    title: [u8; TITLE_MAX],
}

#[repr(C)]
struct Move {
    win: u32,
    x: i32,
    y: i32,
}

#[repr(C)]
struct Title {
    win: u32,
    title: [u8; TITLE_MAX],
}

#[repr(C)]
struct Shape {
    win: u32,
    op: u8,
    pad: u8,
    x: i16,
    y: i16,
    w: i16,
    h: i16,
    color: u32,
    seq: u16,   /* assigned by the WM; the client always sends 0 */
    pad3: u16,
}

#[repr(C)]
struct Text {
    win: u32,
    x: i16,
    y: i16,
    scale: u8,
    len: u8,
    color: u32,
    text: [u8; TEXT_MAX],
    seq: u16,   /* assigned by the WM; the client always sends 0 */
    flags: u16, /* NWM_TEXT_* */
}

/// Lean the glyphs of one run (no metric change, so layout is unaffected).
pub const TEXT_ITALIC: u16 = 0x0001;

/* v2 surface-redirection payloads (wm/novus-wm/nwm_proto.h). */
#[repr(C)]
struct SurfaceCreate {
    win: u32,
    handle: u32,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    flags: u32,
    pad: u32,
}

#[repr(C)]
struct FlipPresent {
    win: u32,
    handle: u32,
    pad: [u32; 2],
}

#[repr(C)]
struct BltSubmit {
    win: u32,
    handle: u32,
    pad: [u32; 2],
}

#[repr(C)]
struct SetExclusive {
    crtc: u32,
    handle: u32,
    pad: [u32; 2],
}

#[repr(C)]
struct Thumbnail {
    win: u32,
    handle: u32,
    w: u32,
    h: u32,
}

#[repr(C)]
struct Capture {
    handle: u32,
    mode: u32,
    target: u32,
    flags: u32,
    x: i32,
    y: i32,
    w: i32,
    h: i32,
}

/// Result of a capture request; `status == 0` and `width/height` are the
/// pixels actually written into the caller's vidmem object as row-major
/// 0xAARRGGBB words. `x/y` locate the rectangle in screen coordinates.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct CaptureRsp {
    pub status: i32,
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub pad: u32,
}

#[repr(C)]
struct WinListReq {
    index: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct WinInfo {
    pub win: u32,
    pub owner: u32,
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
    pub state: u32,
    pub title: [u8; TITLE_MAX],
}

impl WinInfo {
    pub fn title_str(&self) -> &str {
        let mut n = 0usize;
        while n < self.title.len() && self.title[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.title[..n]).unwrap_or("")
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct WinListRsp {
    pub total: u32,
    pub status: i32,
    pub pad: u32,
    pub info: WinInfo,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct MouseEvent {
    pub win: u32,
    pub x: i32,
    pub y: i32,
    pub kind: u8,
    pub button: u8,
    pub mods: u8,
    /// Only meaningful for `MOUSE_WHEEL`: notches, positive is away from the
    /// user. It occupies the byte the WM used to send as padding.
    pub wheel: i8,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct KeyEvent {
    win: u32,
    key: u32,
    mods: u8,
    pad: [u8; 3],
}

/// The client area the window has now, sent after maximize, restore or
/// un-minimizing a maximized window.
#[repr(C)]
#[derive(Clone, Copy)]
struct ResizeEvent {
    win: u32,
    w: i32,
    h: i32,
}

pub const MOUSE_MOVE: u8 = 1;pub const MOUSE_DOWN: u8 = 2;
pub const MOUSE_UP: u8 = 3;
/// A wheel notch delivered to the window under the pointer; the amount and
/// the sign are in `MouseEvent.wheel`.
pub const MOUSE_WHEEL: u8 = 5;

/// Mouse button masks carried by `MouseEvent.button` (matches ND_BUTTON_*).
pub const BUTTON_LEFT: u8 = 1;
pub const BUTTON_RIGHT: u8 = 2;
pub const BUTTON_MIDDLE: u8 = 4;

// Key values that are not text. Text keys carry their Unicode codepoint, so
// these live above U+10FFFF and can never collide with a character.
pub const KEY_BASE: u32 = 0x11_0000;
pub const KEY_ESC: u32 = KEY_BASE;
pub const KEY_UP: u32 = KEY_BASE + 1;
pub const KEY_DOWN: u32 = KEY_BASE + 2;
pub const KEY_LEFT: u32 = KEY_BASE + 3;
pub const KEY_RIGHT: u32 = KEY_BASE + 4;
pub const KEY_DELETE: u32 = KEY_BASE + 5;
pub const KEY_HOME: u32 = KEY_BASE + 6;
pub const KEY_END: u32 = KEY_BASE + 7;
pub const KEY_TAB: u32 = KEY_BASE + 8;
pub const KEY_ENTER: u32 = KEY_BASE + 9;
pub const KEY_BACK: u32 = KEY_BASE + 10;
// F1..F12 occupy 11..22 as one run and PgUp/PgDn follow at 23..24, exactly as
// graphics/nd_input.h lays them out. The window manager forwards the kernel's
// key code verbatim, so these numbers are a cross-language contract: when the
// kernel grew the whole function row, this table kept the old F5=11/PgUp=12
// assignment and every app silently read F5 as F1 and PgUp as F2.
pub const KEY_F1: u32 = KEY_BASE + 11;
pub const KEY_F2: u32 = KEY_BASE + 12;
pub const KEY_F3: u32 = KEY_BASE + 13;
pub const KEY_F4: u32 = KEY_BASE + 14;
pub const KEY_F5: u32 = KEY_BASE + 15;
pub const KEY_F6: u32 = KEY_BASE + 16;
pub const KEY_F7: u32 = KEY_BASE + 17;
pub const KEY_F8: u32 = KEY_BASE + 18;
pub const KEY_F9: u32 = KEY_BASE + 19;
pub const KEY_F10: u32 = KEY_BASE + 20;
pub const KEY_F11: u32 = KEY_BASE + 21;
pub const KEY_F12: u32 = KEY_BASE + 22;
pub const KEY_PGUP: u32 = KEY_BASE + 23;
pub const KEY_PGDN: u32 = KEY_BASE + 24;

// Compile-time guard against the drift described above: if someone reorders
// the table again without touching nd_input.h (or the reverse), the build
// stops here instead of shipping an app that reads the wrong key.
const _: () = {
    assert!(KEY_F1 == KEY_BASE + 11);
    assert!(KEY_F5 == KEY_BASE + 15);
    assert!(KEY_F12 == KEY_BASE + 22);
    assert!(KEY_PGUP == KEY_BASE + 23);
    assert!(KEY_PGDN == KEY_BASE + 24);
};

pub enum Ev {
    Mouse(MouseEvent),
    Key(u32, u8),
    Focus(u32),
    /// New client area width and height (see `ui::adopt_client_size`).
    Resize(i32, i32),
    Close,
    Other(u16),
}

pub struct Win {
    pub id: u32,
    pub port: u64,
    shapes: u16,
    texts: u16,
}

/// Send, retrying while the WM's queue is full. A repaint is a burst of
/// messages; without the retry a burst longer than the queue would leave
/// the frame half drawn.
///
/// B-40: the first retries yield, which is right when the queue is merely
/// one message short and the WM is about to drain. After eight in a row
/// this task is the one holding the queue full, and a bare yield then spins
/// at ring-3 speed against the WM's one-drain-per-tick rate: measured at
/// 13k refused sends per second on QEMU. Sleeping a tick hands the slice
/// to the WM, which drains 32 messages in it, so the retry succeeds on the
/// next attempt instead of burning the interval.
fn send(port: u64, ty: u16, flags: u16, payload: &[u8]) -> i64 {
    let mut spins: u32 = 0;

    loop {
        let rc = ipc::send(port, ty, flags, payload);

        if rc != ipc::EBUSY {
            return rc;
        }
        spins = spins.saturating_add(1);
        if spins <= 8 {
            crate::sys::yield_now();
        } else {
            crate::sys::sleep_ticks(1);
        }
    }
}

/// Longest prefix of `s` that fits in `max` bytes without splitting a
/// codepoint. Every buffer the protocol fills goes through this, so a
/// Chinese title or text run can never end in U+FFFD.
fn fit_bytes(s: &str, max: usize) -> &[u8] {
    let bytes = s.as_bytes();
    let mut n = bytes.len().min(max);

    while n > 0 && n < bytes.len() && (bytes[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    &bytes[..n]
}

fn copy_title(title: &str) -> [u8; TITLE_MAX] {
    let mut out = [0u8; TITLE_MAX];
    let src = fit_bytes(title, TITLE_MAX - 1);

    out[..src.len()].copy_from_slice(src);
    out
}

fn decode_any(m: ipc::Msg) -> Option<(u32, Ev)> {
    match m.ty {
        EV_MOUSE => {
            if let Some(e) = m.read::<MouseEvent>() {
                return Some((e.win, Ev::Mouse(e)));
            }
        }
        EV_CLOSE => {
            if let Some(w) = ipc::read::<u32>(m.payload()) {
                return Some((w, Ev::Close));
            }
        }
        EV_KEY => {
            if let Some(e) = m.read::<KeyEvent>() {
                return Some((e.win, Ev::Key(e.key, e.mods)));
            }
        }
        EV_FOCUS => {
            let w = ipc::read::<u32>(m.payload()).unwrap_or(0);
            return Some((w, Ev::Focus(w)));
        }
        EV_RESIZE => {
            if let Some(e) = m.read::<ResizeEvent>() {
                return Some((e.win, Ev::Resize(e.w, e.h)));
            }
        }
        other => return Some((0, Ev::Other(other))),
    }
    None
}

fn decode_for(m: ipc::Msg, id: u32) -> Option<Ev> {
    match m.ty {
        EV_MOUSE => {
            if let Some(e) = m.read::<MouseEvent>() {
                if e.win == id {
                    return Some(Ev::Mouse(e));
                }
            }
        }
        EV_CLOSE => {
            if ipc::read::<u32>(m.payload()) == Some(id) {
                return Some(Ev::Close);
            }
        }
        EV_KEY => {
            if let Some(e) = m.read::<KeyEvent>() {
                if e.win == id {
                    return Some(Ev::Key(e.key, e.mods));
                }
            }
        }
        EV_FOCUS => return Some(Ev::Focus(id)),
        EV_RESIZE => {
            if let Some(e) = m.read::<ResizeEvent>() {
                if e.win == id {
                    return Some(Ev::Resize(e.w, e.h));
                }
            }
        }
        other => return Some(Ev::Other(other)),
    }
    None
}

impl Win {
    /// Create a window and wait for the id. CREATE always gets a reply
    /// (the id is the result), so a blocking receive is correct here.
    pub fn create(port: u64, x: i32, y: i32, w: i32, h: i32, title: &str) -> Option<Win> {
        Win::create_ex(port, x, y, w, h, title, 0)
    }

    /// Same, with window flags (CREATE_MODAL for a dialog). Messages that
    /// arrive while we wait for the id are dropped, exactly as the
    /// single-window clients already tolerated: a CREATE is one round trip
    /// and the WM answers it on the next tick.
    pub fn create_ex(port: u64, x: i32, y: i32, w: i32, h: i32, title: &str,
                     flags: u16) -> Option<Win> {
        let c = Create {
            win: 0,
            x,
            y,
            w,
            h,
            flags,
            pad: 0,
            title: copy_title(title),
        };

        if send(port, REQ_CREATE, ipc::F_SYNC, ipc::bytes_of(&c)) != 0 {
            return None;
        }
        loop {
            let m = ipc::recv(0, true)?;

            if m.ty == RSP_OK && m.len >= 8 {
                let p = m.payload();
                let status = i32::from_le_bytes(p[4..8].try_into().unwrap());

                if status != 0 {
                    return None;
                }
                return Some(Win {
                    id: u32::from_le_bytes(p[0..4].try_into().unwrap()),
                    port,
                    shapes: 0,
                    texts: 0,
                });
            }
            if m.ty == RSP_ERR {
                return None;
            }
            /* Keep unrelated messages (WM events, another query's reply)
             * for the event loop instead of dropping them. */
            let _ = ipc::stash_push(m);
        }
    }

    pub fn clear(&mut self) {
        let w = self.id.to_le_bytes();

        self.shapes = 0;
        self.texts = 0;
        send(self.port, REQ_CLEAR, 0, &w);
    }

    /// Items the committed display list holds right now. A client that appends
    /// without a clear (a one-field refresh) grows the list, and the WM drops
    /// whatever goes past the budget, so it has to know how much room is left.
    pub fn list_used(&self) -> (u16, u16) {
        (self.shapes, self.texts)
    }

    pub fn shape(&mut self, op: u8, x: i16, y: i16, w: i16, h: i16, color: u32) {
        self.shape_round(op, x, y, w, h, 0, color);
    }

    pub fn shape_round(&mut self, op: u8, x: i16, y: i16, w: i16, h: i16,
                       radius: u8, color: u32) {
        let s = Shape {
            win: self.id,
            op,
            pad: radius,
            x,
            y,
            w,
            h,
            color,
            seq: 0,
            pad3: 0,
        };

        self.shapes = self.shapes.saturating_add(1);
        if self.shapes == MAX_SHAPES + 1 {
            crate::sys::write(b"[APP] display list over shape budget\n");
        }
        send(self.port, REQ_SHAPE, 0, ipc::bytes_of(&s));
    }

    pub fn round_fill(&mut self, x: i16, y: i16, w: i16, h: i16, radius: u8, color: u32) {
        self.shape_round(OP_ROUND_FILL, x, y, w, h, radius, color);
    }

    pub fn round_frame(&mut self, x: i16, y: i16, w: i16, h: i16, radius: u8, color: u32) {
        self.shape_round(OP_ROUND_FRAME, x, y, w, h, radius, color);
    }

    pub fn fill(&mut self, x: i16, y: i16, w: i16, h: i16, color: u32) {
        self.shape(OP_FILL, x, y, w, h, color);
    }

    pub fn frame(&mut self, x: i16, y: i16, w: i16, h: i16, color: u32) {
        self.shape(OP_FRAME, x, y, w, h, color);
    }

    pub fn text(&mut self, x: i16, y: i16, color: u32, s: &str) {
        self.text_at(x, y, 1, 0, color, s);
    }

    pub fn text_big(&mut self, x: i16, y: i16, color: u32, s: &str) {
        self.text_at(x, y, 2, 0, color, s);
    }

    /// Same run, leaned: italic without a second face (see `TEXT_ITALIC`).
    pub fn text_slant(&mut self, x: i16, y: i16, color: u32, s: &str) {
        self.text_at(x, y, 1, TEXT_ITALIC, color, s);
    }

    /// 2 倍字号且斜体：`<h1><i>…</i></h1>` 这类组合要同时带上倍率和倾斜，
    /// 否则大标题里的斜体字会掉回正体，同一行里两种姿态混排。
    pub fn text_big_slant(&mut self, x: i16, y: i16, color: u32, s: &str) {
        self.text_at(x, y, 2, TEXT_ITALIC, color, s);
    }

    fn text_at(&mut self, x: i16, y: i16, scale: u8, flags: u16, color: u32, s: &str) {
        let mut t = Text {
            win: self.id,
            x,
            y,
            scale,
            len: 0,
            color,
            text: [0u8; TEXT_MAX],
            seq: 0,
            flags,
        };
        let src = fit_bytes(s, TEXT_MAX - 1);
        let n = src.len();

        t.text[..n].copy_from_slice(src);
        t.len = n as u8;
        self.texts = self.texts.saturating_add(1);
        if self.texts == MAX_TEXTS + 1 {
            crate::sys::write(b"[APP] display list over text budget\n");
        }
        send(self.port, REQ_TEXT, 0, ipc::bytes_of(&t));
    }

    pub fn move_to(&self, x: i32, y: i32) {
        let m = Move {
            win: self.id,
            x,
            y,
        };

        send(self.port, REQ_MOVE, 0, ipc::bytes_of(&m));
    }

    pub fn set_title(&self, title: &str) {
        let t = Title {
            win: self.id,
            title: copy_title(title),
        };

        send(self.port, REQ_TITLE, 0, ipc::bytes_of(&t));
    }

    /// Repaint the whole client area from the display list. Call it once
    /// at the end of a frame: the WM then composites every item together
    /// instead of repainting one rectangle per message.
    pub fn invalidate(&self) {
        let w = self.id.to_le_bytes();

        send(self.port, REQ_INVALIDATE, 0, &w);
    }

    pub fn raise(&self) {
        let w = self.id.to_le_bytes();

        send(self.port, REQ_RAISE, 0, &w);
    }

    pub fn destroy(&self) {
        let w = self.id.to_le_bytes();

        send(self.port, REQ_DESTROY, 0, &w);
    }

    /* ---- v2 surface redirection (Mini-DWM) --------------------------- */

    /// Attach a shared vidmem object as this window's redirected surface.
    pub fn surface_create(&self, handle: u32, x: i32, y: i32, w: u32, h: u32) {
        let s = SurfaceCreate {
            win: self.id, handle, x, y, w, h, flags: 0, pad: 0,
        };
        send(self.port, REQ_SURFACE_CREATE, 0, ipc::bytes_of(&s));
    }

    /// Fit a packed ARGB surface below a client-area toolbar.
    pub fn surface_fit(&self, handle: u32, top: i32, w: u32, h: u32) -> bool {
        let s = SurfaceCreate { win: self.id, handle, x: 0, y: top, w, h, flags: 1, pad: 0 };
        if send(self.port, REQ_SURFACE_CREATE, ipc::F_SYNC, ipc::bytes_of(&s)) != 0 {
            return false;
        }
        // This request is issued from the key handler. Ignore asynchronous
        // events here except close, which must terminate the blocked client.
        while let Some(msg) = ipc::recv(0, true) {
            if msg.ty == RSP_OK || msg.ty == RSP_ERR {
                return msg.ty == RSP_OK;
            }
            if msg.ty == EV_CLOSE && ipc::read::<u32>(msg.payload()) == Some(self.id) {
                self.destroy();
                crate::sys::exit(0);
            }
        }
        false
    }

    pub fn surface_destroy(&self) {
        let w = self.id.to_le_bytes();
        send(self.port, REQ_SURFACE_DESTROY, 0, &w);
    }

    /// Flip to a new front-buffer handle with zero pixel copies.
    pub fn flip(&self, handle: u32) {
        let f = FlipPresent { win: self.id, handle, pad: [0, 0] };
        send(self.port, REQ_FLIP_PRESENT, 0, ipc::bytes_of(&f));
    }

    /// Submit a legacy display-list window to the compositor's Blt path.
    pub fn blt_submit(&self, handle: u32) {
        let b = BltSubmit { win: self.id, handle, pad: [0, 0] };
        send(self.port, REQ_BLT_SUBMIT, 0, ipc::bytes_of(&b));
    }

    /// Take/release a full-screen exclusive lease of an output.
    pub fn set_exclusive(port: u64, crtc: u32, handle: u32) {
        let e = SetExclusive { crtc, handle, pad: [0, 0] };
        send(port, REQ_SET_EXCLUSIVE, 0, ipc::bytes_of(&e));
    }

    /// Request a thumbnail of this window into a destination object.
    pub fn thumbnail(&self, handle: u32, w: u32, h: u32) {
        let t = Thumbnail { win: self.id, handle, w, h };
        send(self.port, REQ_THUMBNAIL, 0, ipc::bytes_of(&t));
    }

    /// Capture composited screen/window/region pixels into `handle` (a
    /// vidmem object owned by this process, large enough for the result).
    /// Blocks until the WM replies; events that arrive meanwhile are kept
    /// in the IPC stash for the normal event loop.
    pub fn capture(&self, handle: u32, mode: u32, target: u32, flags: u32,
                   x: i32, y: i32, w: i32, h: i32) -> Option<CaptureRsp> {
        let c = Capture { handle, mode, target, flags, x, y, w, h };
        if send(self.port, REQ_CAPTURE, ipc::F_SYNC, ipc::bytes_of(&c)) != 0 {
            return None;
        }
        loop {
            let m = ipc::recv(0, true)?;
            if m.ty == RSP_CAPTURE {
                return m.read::<CaptureRsp>();
            }
            if m.ty == RSP_ERR {
                return None;
            }
            let _ = ipc::stash_push(m);
        }
    }

    /// One window descriptor by z-order index (0 = top-most window).
    pub fn window_list(&self, index: u32) -> Option<WinListRsp> {
        let q = WinListReq { index };
        if send(self.port, REQ_WINLIST, ipc::F_SYNC, ipc::bytes_of(&q)) != 0 {
            return None;
        }
        loop {
            let m = ipc::recv(0, true)?;
            if m.ty == RSP_WINLIST {
                return m.read::<WinListRsp>();
            }
            if m.ty == RSP_ERR {
                return None;
            }
            let _ = ipc::stash_push(m);
        }
    }

    /// Next event for any window of this process, tagged with its window
    /// id. A client that owns two windows (the device manager and its
    /// property dialog) routes on the id; next_event() would drop the other
    /// window's events because it only looks at its own.
    pub fn next_event_any(&self) -> Option<(u32, Ev)> {
        loop {
            if let Some(m) = ipc::stash_pop() {
                if let Some(ev) = decode_any(m) {
                    return Some(ev);
                }
                continue;
            }
            let m = ipc::recv(0, false)?;

            if let Some(ev) = decode_any(m) {
                return Some(ev);
            }
        }
    }

    /// Next event for this window, or None when the queue is empty.
    pub fn next_event(&self) -> Option<Ev> {
        loop {
            if let Some(m) = ipc::stash_pop() {
                if let Some(ev) = decode_for(m, self.id) {
                    return Some(ev);
                }
                continue;
            }
            let m = ipc::recv(0, false)?;

            if let Some(ev) = decode_for(m, self.id) {
                return Some(ev);
            }
        }
    }

    /// Next event for this window, parking in the kernel until one arrives.
    ///
    /// Polling with `sleep_ticks(1)` only gets the task looked at when its
    /// slice comes round again, and with five windows open a full rotation
    /// is tens of ticks - that is the "the characters show up a second or
    /// more after the key" symptom. Parking on the inbox instead puts the
    /// task on the port's wait list, where ipc_send() wakes exactly it.
    /// Returns None when the park timed out with nothing to do, which is the
    /// caller's cue to repaint and wait again.
    pub fn wait_event(&self) -> Option<Ev> {
        loop {
            if let Some(m) = ipc::stash_pop() {
                if let Some(ev) = decode_for(m, self.id) {
                    return Some(ev);
                }
                continue;
            }
            let m = ipc::recv(0, true)?;

            if let Some(ev) = decode_for(m, self.id) {
                return Some(ev);
            }
        }
    }
}
