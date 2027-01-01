//! Novus OS - 画图。
//!
//! 画布是一块 vmem 共享内存位图（XRGB8888），通过 WM 的 surface
//! 直接合成，绕开每帧 120 个 shape 的显示列表预算。工具：画笔、
//! 橡皮、油漆桶（4 向泛洪填充，栈放在第二块 vmem 里）、清空。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 520;
const CH: i16 = 430;

const CANVAS_X: i16 = 10;
const CANVAS_Y: i16 = 64;
const CANVAS_W: u32 = 500;
const CANVAS_H: u32 = 340;

const CANVAS_VA: u64 = 0x1200_0000;
const STACK_VA: u64 = 0x1400_0000;

const PALETTE: [u32; 16] = [
    0x000000, 0xFFFFFF, 0xC0C0C0, 0x808080,
    0xFF0000, 0x00AA00, 0x0000FF, 0xFFFF00,
    0xFF9900, 0xAA00FF, 0xFF66AA, 0x00AAAA,
    0x552200, 0x88CC00, 0x3366AA, 0x201010,
];

const TOOL_PEN: u8 = 0;
const TOOL_ERASER: u8 = 1;
const TOOL_FILL: u8 = 2;

struct State {
    tool: u8,
    color: u32,
    painting: bool,
    last: (i32, i32),
    dirty: bool,
}

#[derive(Clone, Copy)]
struct Frame {
    px: *mut u32,
    stack: *mut u32,
}

impl State {
    fn new() -> State {
        State { tool: TOOL_PEN, color: 0x000000, painting: false, last: (0, 0), dirty: false }
    }
}

unsafe fn canvas_buf(f: Frame) -> (&'static mut [u32], &'static mut [u32]) {
    let n = (CANVAS_W * CANVAS_H) as usize;
    (core::slice::from_raw_parts_mut(f.px, n),
     core::slice::from_raw_parts_mut(f.stack, n))
}

fn plot(px: &mut [u32], x: i32, y: i32, color: u32) {
    if x < 0 || y < 0 || x >= CANVAS_W as i32 || y >= CANVAS_H as i32 {
        return;
    }
    px[(y as u32 * CANVAS_W + x as u32) as usize] = color;
}

fn line(px: &mut [u32], x0: i32, y0: i32, x1: i32, y1: i32, color: u32, thick: u32) {
    let dx = (x1 - x0).abs();
    let dy = -(y1 - y0).abs();
    let sx = if x0 < x1 { 1 } else { -1 };
    let sy = if y0 < y1 { 1 } else { -1 };
    let mut err = dx + dy;
    let (mut x, mut y) = (x0, y0);
    loop {
        if thick >= 2 {
            plot(px, x, y, color);
            plot(px, x + 1, y, color);
            plot(px, x, y + 1, color);
            plot(px, x + 1, y + 1, color);
        } else {
            plot(px, x, y, color);
        }
        if x == x1 && y == y1 {
            break;
        }
        let e2 = 2 * err;
        if e2 > -dy {
            err -= dy;
            x += sx;
        }
        if e2 < dx {
            err += dx;
            y += sy;
        }
    }
}

/* 4 向泛洪填充：目标格染色，栈在 vmem 里，容量即画布像素数，
 * 最坏情况也不会溢出。 */
fn flood(px: &mut [u32], stack: &mut [u32], sx: i32, sy: i32, color: u32) {
    if sx < 0 || sy < 0 || sx >= CANVAS_W as i32 || sy >= CANVAS_H as i32 {
        return;
    }
    let target = px[(sy as u32 * CANVAS_W + sx as u32) as usize];
    if target == color {
        return;
    }
    let mut sp = 0usize;
    stack[sp] = (sy as u32 * CANVAS_W + sx as u32) as u32;
    sp += 1;
    while sp > 0 {
        sp -= 1;
        let idx = stack[sp] as usize;
        if px[idx] != target {
            continue;
        }
        px[idx] = color;
        let x = (idx as u32) % CANVAS_W;
        let y = (idx as u32) / CANVAS_W;
        if x > 0 {
            stack[sp] = idx as u32 - 1;
            sp += 1;
        }
        if x + 1 < CANVAS_W {
            stack[sp] = idx as u32 + 1;
            sp += 1;
        }
        if y > 0 {
            stack[sp] = idx as u32 - CANVAS_W;
            sp += 1;
        }
        if y + 1 < CANVAS_H {
            stack[sp] = idx as u32 + CANVAS_W;
            sp += 1;
        }
    }
}

fn clear_canvas(px: &mut [u32]) {
    for v in px.iter_mut() {
        *v = 0xFFFFFF;
    }
}

fn palette_rect(i: usize) -> (i16, i16, i16, i16) {
    (10 + (i as i16) * 26, 8, 22, 20)
}

const TOOLS: [(&str, u8); 3] = [("画笔", TOOL_PEN), ("橡皮", TOOL_ERASER), ("填充", TOOL_FILL)];

fn tool_rect(i: usize) -> (i16, i16, i16, i16) {
    (10 + (i as i16) * 80, 34, 72, 24)
}
fn clear_rect() -> (i16, i16, i16, i16) { (CW - 82, 34, 72, 24) }

fn draw_ui(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.text(CANVAS_X, CANVAS_Y - 4 + 0, ui::text(), "");
    /* 标题一行。 */
    win.text(10, CANVAS_Y - 10 - 16, ui::dim(), ui::l("画图", "Paint"));
    for (i, c) in PALETTE.iter().enumerate() {
        let (x, y, w, h) = palette_rect(i);
        win.fill(x, y, w, h, *c);
        if *c == st.color {
            win.frame(x - 2, y - 2, w + 4, h + 4, ui::text());
        }
    }
    for (i, (label, kind)) in TOOLS.iter().enumerate() {
        let (x, y, w, h) = tool_rect(i);
        if st.tool == *kind {
            ui::button(win, x, y, w, h, label, accent);
        } else {
            ui::ghost(win, x, y, w, h, label);
        }
    }
    let (x, y, w, h) = clear_rect();
    ui::ghost(win, x, y, w, h, ui::l("清空", "Clear"));
    /* 当前色指示。 */
    win.fill(x - 30, y, 22, h, st.color);
    win.frame(x - 30, y, 22, h, ui::line());
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] paint up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("画图", "Paint"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let accent = ui::accent();

    /* 画布 + 泛洪栈，两块 vmem。 */
    let bytes = (CANVAS_W * CANVAS_H * 4) as u32;
    let ok = (|| -> Option<Frame> {
        let h1 = sys::vmem_alloc(bytes, 0);
        if h1 == 0 || sys::vmem_map(h1, CANVAS_VA, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
            return None;
        }
        let h2 = sys::vmem_alloc(bytes, 0);
        if h2 == 0 || sys::vmem_map(h2, STACK_VA, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
            return None;
        }
        win.surface_create(h1, CANVAS_X as i32, CANVAS_Y as i32, CANVAS_W, CANVAS_H);
        Some(Frame { px: CANVAS_VA as *mut u32, stack: STACK_VA as *mut u32 })
    })();
    let Some(frame) = ok else {
        sys::write(b"[APP] paint: vmem unavailable\n");
        win.destroy();
        sys::exit(4)
    };
    unsafe {
        let (px, _) = canvas_buf(frame);
        clear_canvas(&mut px[..]);
    }
    let mut st = State::new();
    draw_ui(&mut win, &st, accent);

    loop {
        let mut ui_redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_DOWN
                    && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    let mut handled = false;
                    for i in 0..PALETTE.len() {
                        if ui::inside(palette_rect(i), mx, my) {
                            st.color = PALETTE[i];
                            handled = true;
                        }
                    }
                    for (i, (_, kind)) in TOOLS.iter().enumerate() {
                        if ui::inside(tool_rect(i), mx, my) {
                            st.tool = *kind;
                            handled = true;
                        }
                    }
                    if ui::inside(clear_rect(), mx, my) {
                        unsafe {
                            let (mut px, _) = canvas_buf(frame);
                            clear_canvas(&mut px[..]);
                        }
                        handled = true;
                    }
                    if handled {
                        ui_redraw = true;
                        continue;
                    }
                    /* 画布起点。 */
                    let cx = m.x - CANVAS_X as i32;
                    let cy = m.y - CANVAS_Y as i32;
                    if cx >= 0 && cy >= 0 && cx < CANVAS_W as i32 && cy < CANVAS_H as i32 {
                        unsafe {
                            let (mut px, mut stack) = canvas_buf(frame);
                            match st.tool {
                                TOOL_PEN => {
                                    line(&mut px[..], cx, cy, cx, cy, st.color, 2);
                                }
                                TOOL_ERASER => {
                                    line(&mut px[..], cx, cy, cx, cy, 0xFFFFFF, 6);
                                }
                                _ => {
                                    flood(&mut px[..], &mut stack[..], cx, cy, st.color);
                                }
                            }
                        }
                        st.painting = true;
                        st.last = (cx, cy);
                        st.dirty = true;
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_MOVE && st.painting => {
                    let cx = m.x - CANVAS_X as i32;
                    let cy = m.y - CANVAS_Y as i32;
                    unsafe {
                        let (mut px, _) = canvas_buf(frame);
                        match st.tool {
                            TOOL_PEN => {
                                line(&mut px[..], st.last.0, st.last.1, cx, cy, st.color, 2);
                            }
                            TOOL_ERASER => {
                                line(&mut px[..], st.last.0, st.last.1, cx, cy, 0xFFFFFF, 6);
                            }
                            _ => {}
                        }
                    }
                    st.last = (cx, cy);
                    st.dirty = true;
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_UP => {
                    st.painting = false;
                    let _ = m;
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC => {
                    win.destroy();
                    sys::exit(0);
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            ui_redraw = true;
        }
        if st.dirty {
            st.dirty = false;
            win.invalidate();
        }
        if ui_redraw {
            draw_ui(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
