//! Native PDF viewer for Novus OS.
//!
//! Parsing and page-content extraction live in `novus_apps::pdf`; this app
//! supplies the memory arena, loads a PDF into a shared vmem object, renders
//! the visible page region into an ARGB surface (vector paths, images and
//! Unicode text glyphs from the system bitmap font), and draws the toolbar
//! and document outline as native WM shapes/text on top.
//!
//! Controls: drag to select text, Ctrl+C copy, Ctrl+A select all, +/- zoom,
//! mouse wheel scroll, Ctrl+wheel zoom, PgUp/PgDn or Left/Right page turn,
//! Home/End first/last page, G jump to page, F fit width, Tab outline.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use core::alloc::{GlobalAlloc, Layout};
use core::ptr;
use core::sync::atomic::{AtomicUsize, Ordering};

#[path = "../../pdf.rs"]
mod pdf;

use crate::pdf::{PageContent, PathItem, PdfDoc, TextItem};
use novus_apps::inflate;
use novus_apps::{fs, ipc, launch, openwith, sinfo, sys, ui, unicode_data, wm};


/* core::f32 has no libm methods on x86_64-unknown-none; these are enough
 * for pixel coordinate rounding. */
trait F32Ext {
    fn floor(self) -> f32;
    fn ceil(self) -> f32;
    fn round(self) -> f32;
}
impl F32Ext for f32 {
    fn floor(self) -> f32 {
        let t = self as i32 as f32;
        if self < t { t - 1.0 } else { t }
    }
    fn ceil(self) -> f32 {
        let t = self as i32 as f32;
        if self > t { t + 1.0 } else { t }
    }
    fn round(self) -> f32 {
        (self + 0.5).floor()
    }
}

/* ---- memory layout ---------------------------------------------------- */
const PDF_VA: u64 = 0x1000_0000;
const PDF_CAP: usize = 16 * 1024 * 1024;
const PIXEL_VA: u64 = 0x1100_0000;
const FONT_VA: u64 = 0x1200_0000;
const FONT_CAP: usize = 4 * 1024 * 1024;

const WIN_W: i32 = 900;
const WIN_H: i32 = 620;
const SURF_W: usize = WIN_W as usize;
const SURF_H: usize = WIN_H as usize;
const TOOLBAR_H: i16 = 40;
const SIDEBAR_W: i16 = 196;
const SLOT_POLL_TICKS: u32 = 25;
const MAX_SELECT: usize = 16000;

/* ---- static arena allocator ------------------------------------------- */
const HEAP_SIZE: usize = 6 * 1024 * 1024;
const HDR: usize = 16;

#[repr(align(16))]
struct Arena([u8; HEAP_SIZE]);

static mut ARENA: Arena = Arena([0; HEAP_SIZE]);

#[repr(C)]
struct BlockHdr {
    size: usize,
    next: *mut BlockHdr,
}

static mut FREE_HEAD: *mut BlockHdr = ptr::null_mut();
static mut HEAP_READY: bool = false;

#[inline]
fn align_up(v: usize, a: usize) -> usize {
    if a <= 1 { v } else { (v + a - 1) & !(a - 1) }
}

unsafe fn heap_init() {
    if HEAP_READY { return; }
    let base = ptr::addr_of_mut!(ARENA.0) as *mut u8 as usize;
    let base = align_up(base, 16);
    let b = base as *mut BlockHdr;
    (*b).size = HEAP_SIZE - (base - ptr::addr_of_mut!(ARENA.0) as *mut u8 as usize);
    (*b).size &= !15;
    (*b).next = ptr::null_mut();
    FREE_HEAD = b;
    HEAP_READY = true;
}

unsafe fn free_insert(block: *mut BlockHdr) {
    let mut prev: *mut BlockHdr = ptr::null_mut();
    let mut cur = FREE_HEAD;
    let addr = block as usize;
    while !cur.is_null() && (cur as usize) < addr {
        prev = cur;
        cur = (*cur).next;
    }
    (*block).next = cur;
    if !prev.is_null() {
        (*prev).next = block;
    } else {
        FREE_HEAD = block;
    }
    /* coalesce with next */
    let next = (*block).next;
    if !next.is_null() && (block as usize) + (*block).size == (next as usize) {
        (*block).size += (*next).size;
        (*block).next = (*next).next;
    }
    /* coalesce with prev */
    if !prev.is_null() && (prev as usize) + (*prev).size == (block as usize) {
        (*prev).size += (*block).size;
        (*prev).next = (*block).next;
    }
}

struct FreeAlloc;

unsafe impl GlobalAlloc for FreeAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        heap_init();
        let align = layout.align().max(16);
        let need = if layout.size() == 0 { 16 } else { (layout.size() + 15) & !15 };
        let mut prev: *mut BlockHdr = ptr::null_mut();
        let mut cur = FREE_HEAD;
        while !cur.is_null() {
            let blk = cur as usize;
            let payload = blk + HDR;
            let aligned = align_up(payload, align);
            let delta = aligned - payload;
            if delta != 0 && delta < HDR {
                prev = cur;
                cur = (*cur).next;
                continue;
            }
            let total = delta + HDR + need;
            if (*cur).size >= total {
                let old_size = (*cur).size;
                let next = (*cur).next;
                /* detach cur */
                if prev.is_null() { FREE_HEAD = next; } else { (*prev).next = next; }
                let chosen;
                if delta > 0 {
                    /* split off a leading free block of `delta` bytes */
                    let lead = cur;
                    (*lead).size = delta;
                    (*lead).next = ptr::null_mut();
                    free_insert(lead);
                    chosen = (blk + delta) as *mut BlockHdr;
                } else {
                    chosen = cur;
                }
                let csize = old_size - delta;
                let used = HDR + need;
                if csize >= used + HDR {
                    (*chosen).size = used;
                    let rem = (chosen as usize + used) as *mut BlockHdr;
                    (*rem).size = csize - used;
                    (*rem).next = ptr::null_mut();
                    free_insert(rem);
                } else {
                    (*chosen).size = csize;
                }
                return (chosen as usize + HDR) as *mut u8;
            }
            prev = cur;
            cur = (*cur).next;
        }
        ptr::null_mut()
    }

    unsafe fn dealloc(&self, p: *mut u8, _layout: Layout) {
        if p.is_null() { return; }
        let block = (p as usize - HDR) as *mut BlockHdr;
        free_insert(block);
    }
}

#[global_allocator]
static ALLOC: FreeAlloc = FreeAlloc;

/* ---- vmem helpers ----------------------------------------------------- */
fn map_buffer(size: usize, va: u64) -> Option<u32> {
    let handle = sys::vmem_alloc(size as u32, 0);
    if handle == 0 { return None; }
    if sys::vmem_map(handle, va, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 { return None; }
    Some(handle)
}

fn pixels() -> &'static mut [u32] {
    unsafe { core::slice::from_raw_parts_mut(PIXEL_VA as *mut u32, SURF_W * SURF_H) }
}

// ---- unicode font (system /Novus/fonts/font.bin + compact index) -------
const FONT_PAGES: usize = 4352;
const FONT_SLOTS: usize = 667;
const FONT_INDEX_LEN: usize = 54060;
const FONT_INDEX_OFF: u64 = 0x3C0000;
const FONT_INDEX_Z: &[u8] = include_bytes!("font_uni_index.z");
const VGA_FONT: &[u8] = include_bytes!("../../../../assets/vga_font_8x16.bin");
static FONT_PTR: AtomicUsize = AtomicUsize::new(0);
static FONT_LEN: AtomicUsize = AtomicUsize::new(0);
static FONT_INDEX_PTR: AtomicUsize = AtomicUsize::new(0);

fn load_font_index() -> bool {
    let dst = unsafe { core::slice::from_raw_parts_mut((FONT_VA + FONT_INDEX_OFF) as *mut u8, FONT_INDEX_LEN) };
    if inflate::zlib_inflate(FONT_INDEX_Z, dst) == Some(FONT_INDEX_LEN) {
        FONT_INDEX_PTR.store((FONT_VA + FONT_INDEX_OFF) as usize, Ordering::Relaxed);
        true
    } else {
        false
    }
}

fn idx_byte(o: usize) -> u8 {
    let p = FONT_INDEX_PTR.load(Ordering::Relaxed) as *const u8;
    if p.is_null() { return 0; }
    unsafe { *p.add(o) }
}
fn idx_u16(o: usize) -> u16 {
    (idx_byte(o) as u16) | ((idx_byte(o + 1) as u16) << 8)
}
fn idx_u32(o: usize) -> u32 {
    (idx_byte(o) as u32)
        | ((idx_byte(o + 1) as u32) << 8)
        | ((idx_byte(o + 2) as u32) << 16)
        | ((idx_byte(o + 3) as u32) << 24)
}

fn load_system_font() {
    let path = "/Novus/fonts/font.bin";
    let Some(st) = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE) else { return };
    if st.size == 0 || st.size > FONT_CAP as u64 { return; }
    let Some(fd) = fs::open(path, false) else { return };
    let buf = unsafe { core::slice::from_raw_parts_mut(FONT_VA as *mut u8, FONT_CAP) };
    let mut n = 0usize;
    let size = st.size as usize;
    let ok = loop {
        if n >= size { break true; }
        let end = (n + 4096).min(size);
        let got = fs::read(fd, &mut buf[n..end]);
        if got <= 0 { break false; }
        n += got as usize;
    };
    fs::close(fd);
    if ok {
        FONT_PTR.store(FONT_VA as usize, Ordering::Relaxed);
        FONT_LEN.store(size, Ordering::Relaxed);
    }
}

struct Glyph {
    src: u8, /* 0 fallback, 1 vga ascii, 2 unifont */
    off: usize,
    wide: bool,
}

fn fallback_row(by: usize) -> u8 {
    match by {
        0 | 15 => 0xFF,
        1..=14 => 0x81,
        _ => 0,
    }
}

fn glyph_for(c: char) -> Glyph {
    let cp = c as u32;
    if cp >= 0x20 && cp <= 0x7E {
        return Glyph { src: 1, off: cp as usize * 16, wide: false };
    }
    if cp >= 0x80 && cp < 0x110000 {
        let page = (cp >> 8) as usize;
        let fp = FONT_PTR.load(Ordering::Relaxed);
        let flen = FONT_LEN.load(Ordering::Relaxed);
        if page < FONT_PAGES && fp != 0 {
            let slot = idx_u16(page * 2) as usize;
            if slot < FONT_SLOTS {
                let bases_off = FONT_PAGES * 2;
                let base = idx_u32(bases_off + slot * 4) as usize;
                let valid_off = bases_off + FONT_SLOTS * 4;
                let wide_off = valid_off + FONT_SLOTS * 32;
                let idx = (cp & 0xFF) as usize;
                let byte = idx_byte(valid_off + slot * 32 + (idx >> 3));
                if (byte & (1 << (idx & 7))) != 0 {
                    let mut rank = 0usize;
                    for b in 0..(idx >> 3) {
                        rank += idx_byte(valid_off + slot * 32 + b).count_ones() as usize;
                    }
                    rank += (byte & ((1u8 << (idx & 7)) - 1)).count_ones() as usize;
                    let off = (base + rank) * 32;
                    if off + 32 <= flen {
                        let wb = idx_byte(wide_off + slot * 32 + (idx >> 3));
                        let wide = (wb & (1 << (idx & 7))) != 0;
                        return Glyph { src: 2, off, wide };
                    }
                }
            }
        }
    }
    Glyph { src: 0, off: 0, wide: unicode_data::adv(c) == 16 }
}

fn glyph_dim(g: &Glyph) -> (usize, usize) {
    if g.src == 2 && g.wide { (16, 16) } else { (8, 16) }
}

fn glyph_bit(g: &Glyph, bx: usize, by: usize) -> bool {
    match g.src {
        1 => {
            if bx >= 8 || by >= 16 || g.off + by >= VGA_FONT.len() { return false; }
            let row = VGA_FONT[g.off + by];
            (row >> (7 - bx)) & 1 != 0
        }
        2 => {
            let fp = FONT_PTR.load(Ordering::Relaxed) as *const u8;
            if fp.is_null() || bx >= 16 || by >= 16 { return false; }
            unsafe {
                let b0 = *fp.add(g.off + by * 2);
                let b1 = *fp.add(g.off + by * 2 + 1);
                let row = ((b0 as u16) << 8) | b1 as u16;
                (row >> (15 - bx)) & 1 != 0
            }
        }
        _ => {
            if bx >= 8 || by >= 16 { return false; }
            (fallback_row(by) >> (7 - bx)) & 1 != 0
        }
    }
}

fn char_units(c: char) -> usize {
    let cp = c as u32;
    if cp < 0x20 || cp == 0x7F { return 0; }
    if cp < 0x80 { return 8; }
    if unicode_data::adv(c) == 0 { 0 } else if unicode_data::adv(c) == 16 { 16 } else { 8 }
}

/* ---- view / rasterisation --------------------------------------------- */
#[derive(Clone, Copy)]
struct Clip {
    x0: i32,
    y0: i32,
    x1: i32,
    y1: i32,
}

impl Clip {
    fn contains(&self, x: i32, y: i32) -> bool {
        x >= self.x0 && x < self.x1 && y >= self.y0 && y < self.y1
    }
}

#[derive(Clone, Copy)]
struct View {
    zoom: f32,
    ox: f32,
    oy: f32,
    pw: f32,
    ph: f32,
    rot: i16,
}

impl View {
    fn map(&self, x: f32, y: f32) -> (f32, f32) {
        let (dx, dy) = match self.rot {
            90 => (self.ph - y, x),
            180 => (self.pw - x, self.ph - y),
            270 => (y, self.pw - x),
            _ => (x, y),
        };
        (self.ox + dx * self.zoom, self.oy + dy * self.zoom)
    }
    fn inv(&self, sx: f32, sy: f32) -> (f32, f32) {
        let dx = (sx - self.ox) / self.zoom;
        let dy = (sy - self.oy) / self.zoom;
        match self.rot {
            90 => (dy, self.ph - dx),
            180 => (self.pw - dx, self.ph - dy),
            270 => (self.pw - dy, dx),
            _ => (dx, dy),
        }
    }
}

fn set_px(px: &mut [u32], clip: Clip, x: i32, y: i32, color: u32) {
    if clip.contains(x, y) {
        let i = y as usize * SURF_W + x as usize;
        if i < px.len() { px[i] = color; }
    }
}

fn fill_rect(px: &mut [u32], clip: Clip, x: i32, y: i32, w: i32, h: i32, color: u32) {
    let x0 = x.max(clip.x0);
    let y0 = y.max(clip.y0);
    let x1 = (x + w).min(clip.x1);
    let y1 = (y + h).min(clip.y1);
    if x0 >= x1 || y0 >= y1 { return; }
    for yy in y0..y1 {
        let base = yy as usize * SURF_W;
        for xx in x0..x1 {
            let i = base + xx as usize;
            if i < px.len() { px[i] = color; }
        }
    }
}

fn fill_page_rect(px: &mut [u32], view: &View, clip: Clip, x: f32, y: f32, w: f32, h: f32, color: u32) {
    let (ax, ay) = view.map(x, y);
    let (bx, by) = view.map(x + w, y + h);
    let x0 = ax.min(bx).floor() as i32;
    let y0 = ay.min(by).floor() as i32;
    let x1 = ax.max(bx).ceil() as i32;
    let y1 = ay.max(by).ceil() as i32;
    fill_rect(px, clip, x0, y0, x1 - x0, y1 - y0, color);
}

fn draw_glyph(px: &mut [u32], view: &View, clip: Clip, g: &Glyph,
              gx: f32, gy: f32, gw: f32, gh: f32, color: u32) {
    if gw <= 0.01 || gh <= 0.01 { return; }
    let (ax, ay) = view.map(gx, gy);
    let (bx, by) = view.map(gx + gw, gy + gh);
    let (cx, cy) = view.map(gx + gw, gy);
    let (dx, dy) = view.map(gx, gy + gh);
    let minx = ax.min(bx).min(cx).min(dx).floor() as i32;
    let maxx = ax.max(bx).max(cx).max(dx).ceil() as i32;
    let miny = ay.min(by).min(cy).min(dy).floor() as i32;
    let maxy = ay.max(by).max(cy).max(dy).ceil() as i32;
    let x0 = minx.max(clip.x0);
    let x1 = maxx.min(clip.x1);
    let y0 = miny.max(clip.y0);
    let y1 = maxy.min(clip.y1);
    if x0 >= x1 || y0 >= y1 { return; }
    let (bw, bh) = glyph_dim(g);
    for yy in y0..y1 {
        for xx in x0..x1 {
            let (p_x, p_y) = view.inv(xx as f32 + 0.5, yy as f32 + 0.5);
            let u = (p_x - gx) / gw;
            let v = (p_y - gy) / gh;
            if u < 0.0 || u >= 1.0 || v < 0.0 || v >= 1.0 { continue; }
            let bx_i = (u * bw as f32) as usize;
            let by_i = (v * bh as f32) as usize;
            if glyph_bit(g, bx_i.min(bw - 1), by_i.min(bh - 1)) {
                set_px(px, clip, xx, yy, color);
            }
        }
    }
}

fn draw_text_item(px: &mut [u32], view: &View, clip: Clip, t: &TextItem) {
    if t.invisible || t.text.is_empty() || t.width <= 0.05 || t.size <= 0.2 { return; }
    let mut total = 0usize;
    for c in t.text.chars() { total += char_units(c); }
    if total == 0 { return; }
    let sx_unit = t.width / total as f32;
    let gh = t.size;
    let top = t.y - 0.82 * t.size;
    let mut adv = 0.0f32;
    let color = 0xFF00_0000 | (t.color & 0x00FF_FFFF);
    for c in t.text.chars() {
        let units = char_units(c);
        if units == 0 { continue; }
        let gw = units as f32 * sx_unit;
        let g = glyph_for(c);
        draw_glyph(px, view, clip, &g, t.x + adv, top, gw, gh, color);
        adv += gw;
    }
}

fn draw_image(px: &mut [u32], view: &View, clip: Clip, img: &pdf::ImageItem) {
    if img.w <= 0.01 || img.h <= 0.01 { return; }
    let (ax, ay) = view.map(img.x, img.y);
    let (bx, by) = view.map(img.x + img.w, img.y + img.h);
    let (cx, cy) = view.map(img.x + img.w, img.y);
    let (dx, dy) = view.map(img.x, img.y + img.h);
    let minx = ax.min(bx).min(cx).min(dx).floor() as i32;
    let maxx = ax.max(bx).max(cx).max(dx).ceil() as i32;
    let miny = ay.min(by).min(cy).min(dy).floor() as i32;
    let maxy = ay.max(by).max(cy).max(dy).ceil() as i32;
    let x0 = minx.max(clip.x0);
    let x1 = maxx.min(clip.x1);
    let y0 = miny.max(clip.y0);
    let y1 = maxy.min(clip.y1);
    if x0 >= x1 || y0 >= y1 { return; }
    let pw = img.px_w as usize;
    let ph = img.px_h as usize;
    for yy in y0..y1 {
        for xx in x0..x1 {
            let (p_x, p_y) = view.inv(xx as f32 + 0.5, yy as f32 + 0.5);
            let u = (p_x - img.x) / img.w;
            let v = (p_y - img.y) / img.h;
            if u < 0.0 || u >= 1.0 || v < 0.0 || v >= 1.0 { continue; }
            let ix = ((u * pw as f32) as usize).min(pw - 1);
            let iy = ((v * ph as f32) as usize).min(ph - 1);
            let color = if img.gray {
                let i = iy * pw + ix;
                if i >= img.data.len() { continue; }
                let g = img.data[i] as u32;
                0xFF00_0000 | (g << 16) | (g << 8) | g
            } else {
                let i = (iy * pw + ix) * 3;
                if i + 2 >= img.data.len() { continue; }
                0xFF00_0000 | ((img.data[i] as u32) << 16)
                    | ((img.data[i + 1] as u32) << 8) | img.data[i + 2] as u32
            };
            set_px(px, clip, xx, yy, color);
        }
    }
}

fn fill_poly(px: &mut [u32], clip: Clip, polys: &[[f32; 2]], color: u32) {
    if polys.len() < 3 { return; }
    let mut min_y = f32::MAX;
    let mut max_y = f32::MIN;
    for p in polys {
        if p[1] < min_y { min_y = p[1]; }
        if p[1] > max_y { max_y = p[1]; }
    }
    let mut y0 = (min_y.floor() as i32).max(clip.y0);
    let mut y1 = (max_y.ceil() as i32).min(clip.y1);
    if y0 >= y1 { return; }
    if y0 < clip.y0 { y0 = clip.y0; }
    if y1 > clip.y1 { y1 = clip.y1; }
    let mut xs = [0.0f32; 256];
    for yy in y0..y1 {
        let yc = yy as f32 + 0.5;
        let mut n = 0usize;
        let len = polys.len();
        for i in 0..len {
            let a = polys[i];
            let b = polys[(i + 1) % len];
            let (ya, yb) = (a[1], b[1]);
            if (ya <= yc && yb > yc) || (yb <= yc && ya > yc) {
                if n < xs.len() {
                    let t = (yc - ya) / (yb - ya);
                    xs[n] = a[0] + t * (b[0] - a[0]);
                    n += 1;
                }
            }
        }
        /* insertion sort */
        for i in 1..n {
            let v = xs[i];
            let mut j = i;
            while j > 0 && xs[j - 1] > v { xs[j] = xs[j - 1]; j -= 1; }
            xs[j] = v;
        }
        let pairs = n / 2;
        for k in 0..pairs {
            let a = xs[k * 2];
            let b = xs[k * 2 + 1];
            let sx0 = (a - 0.5).ceil() as i32;
            let sx1 = (b - 0.5).ceil() as i32;
            let x0 = sx0.max(clip.x0);
            let x1 = sx1.min(clip.x1);
            if x0 < x1 {
                let base = yy as usize * SURF_W;
                for xx in x0..x1 {
                    let i = base + xx as usize;
                    if i < px.len() { px[i] = color; }
                }
            }
        }
    }
}

fn draw_line(px: &mut [u32], clip: Clip, x0: f32, y0: f32, x1: f32, y1: f32, width: f32, color: u32) {
    let dx = x1 - x0;
    let dy = y1 - y0;
    let steps = dx.abs().max(dy.abs()).ceil() as i32;
    let r = (width * 0.5).max(0.5);
    if steps <= 0 {
        let ir = r.ceil() as i32;
        fill_rect(px, clip, x0.floor() as i32 - ir + 1, y0.floor() as i32 - ir + 1, ir * 2, ir * 2, color);
        return;
    }
    let thin = width <= 1.2;
    for i in 0..=steps {
        let t = i as f32 / steps as f32;
        let cx = x0 + dx * t;
        let cy = y0 + dy * t;
        if thin {
            set_px(px, clip, cx.floor() as i32, cy.floor() as i32, color);
        } else {
            let ix = cx.floor() as i32;
            let iy = cy.floor() as i32;
            let ir = r.ceil() as i32;
            fill_rect(px, clip, ix - ir + 1, iy - ir + 1, ir * 2, ir * 2, color);
        }
    }
}

fn draw_path(px: &mut [u32], view: &View, clip: Clip, path: &PathItem) {
    let mut screen_subs: Vec<Vec<[f32; 2]>> = Vec::new();
    for sp in &path.subpaths {
        let mut v = Vec::with_capacity(sp.pts.len());
        for p in &sp.pts {
            let (sx, sy) = view.map(p[0], p[1]);
            v.push([sx, sy]);
        }
        if v.len() >= 2 { screen_subs.push(v); }
    }
    if let Some(fill) = path.fill {
        let color = 0xFF00_0000 | (fill & 0x00FF_FFFF);
        for sp in &screen_subs {
            fill_poly(px, clip, sp, color);
        }
    }
    if let Some(stroke) = path.stroke {
        let color = 0xFF00_0000 | (stroke & 0x00FF_FFFF);
        let lw = (path.width * view.zoom).max(0.7);
        for (si, sp) in screen_subs.iter().enumerate() {
            let closed = path.subpaths.get(si).map_or(false, |s| s.closed);
            let n = sp.len();
            if n < 2 { continue; }
            let edges = if closed { n } else { n - 1 };
            for i in 0..edges {
                let a = sp[i];
                let b = sp[(i + 1) % n];
                draw_line(px, clip, a[0], a[1], b[0], b[1], lw, color);
            }
        }
    }
}

/* ---- viewer state ----------------------------------------------------- */
#[derive(Clone, Copy)]
struct Selection {
    start: usize,
    end: usize,
}

struct Viewer {
    doc: Option<PdfDoc<'static>>,
    content: Option<PageContent>,
    order: Vec<usize>,
    page_idx: usize,
    zoom: f32,
    scroll_x: f32,
    scroll_y: f32,
    sidebar: bool,
    selection: Option<Selection>,
    dragging: bool,
    clipboard: String,
    status: [u8; 128],
    status_n: usize,
    goto_mode: bool,
    goto_buf: [u8; 8],
    goto_n: usize,
    path: [u8; 254],
    error: Option<&'static str>,
    dirty: bool,
}

impl Viewer {
    fn new() -> Self {
        Viewer {
            doc: None,
            content: None,
            order: Vec::new(),
            page_idx: 0,
            zoom: 1.0,
            scroll_x: 0.0,
            scroll_y: 0.0,
            sidebar: false,
            selection: None,
            dragging: false,
            clipboard: String::new(),
            status: [0u8; 128],
            status_n: 0,
            goto_mode: false,
            goto_buf: [0u8; 8],
            goto_n: 0,
            path: [0u8; 254],
            error: None,
            dirty: true,
        }
    }

    fn viewport(&self) -> (i16, i16, i16, i16) {
        let w = WIN_W as i16 - if self.sidebar { SIDEBAR_W } else { 0 };
        (0, TOOLBAR_H, w, WIN_H as i16 - TOOLBAR_H)
    }

    fn view(&self) -> Option<View> {
        let doc = self.doc.as_ref()?;
        let page = doc.page(self.page_idx)?;
        let (vx, vy, vw, vh) = self.viewport();
        let pw = page.width();
        let ph = page.height();
        let rot = ((page.rotate % 360) + 360) % 360;
        let (dw, dh) = if rot == 90 || rot == 270 { (ph, pw) } else { (pw, ph) };
        let z = self.zoom;
        let sw = dw * z;
        let sh = dh * z;
        let ox = if sw <= vw as f32 { vx as f32 + (vw as f32 - sw) * 0.5 } else { vx as f32 - self.scroll_x };
        let oy = if sh <= vh as f32 { vy as f32 + (vh as f32 - sh) * 0.5 } else { vy as f32 - self.scroll_y };
        Some(View { zoom: z, ox, oy, pw, ph, rot })
    }

    fn clamp_scroll(&mut self) {
        let Some(doc) = self.doc.as_ref() else { return };
        let Some(page) = doc.page(self.page_idx) else { return };
        let (_, _, vw, vh) = self.viewport();
        let pw = page.width();
        let ph = page.height();
        let rot = ((page.rotate % 360) + 360) % 360;
        let (dw, dh) = if rot == 90 || rot == 270 { (ph, pw) } else { (pw, ph) };
        let mx = (dw * self.zoom - vw as f32).max(0.0);
        let my = (dh * self.zoom - vh as f32).max(0.0);
        if self.scroll_x < 0.0 { self.scroll_x = 0.0; }
        if self.scroll_x > mx { self.scroll_x = mx; }
        if self.scroll_y < 0.0 { self.scroll_y = 0.0; }
        if self.scroll_y > my { self.scroll_y = my; }
    }

    fn set_status(&mut self, s: &str) {
        let b = s.as_bytes();
        let n = b.len().min(self.status.len());
        self.status[..n].copy_from_slice(&b[..n]);
        self.status_n = n;
    }

    fn status_str(&self) -> &str {
        core::str::from_utf8(&self.status[..self.status_n]).unwrap_or("")
    }

    fn load_page(&mut self, idx: usize) {
        let Some(doc) = self.doc.as_mut() else { return };
        if doc.page_count() == 0 { return; }
        let idx = idx.min(doc.page_count() - 1);
        self.page_idx = idx;
        self.selection = None;
        match doc.extract_page(idx) {
            Ok(content) => {
                let mut order: Vec<usize> = (0..content.texts.len()).collect();
                order.sort_by(|&a, &b| {
                    let ta = &content.texts[a];
                    let tb = &content.texts[b];
                    if (ta.y - tb.y).abs() > 2.0 {
                        ta.y.partial_cmp(&tb.y).unwrap_or(core::cmp::Ordering::Equal)
                    } else {
                        ta.x.partial_cmp(&tb.x).unwrap_or(core::cmp::Ordering::Equal)
                    }
                });
                self.order = order;
                self.content = Some(content);
                self.error = None;
            }
            Err(e) => {
                self.content = None;
                self.order.clear();
                self.error = Some(e);
            }
        }
        self.clamp_scroll();
        self.dirty = true;
    }

    fn fit_width(&mut self) {
        let Some(doc) = self.doc.as_ref() else { return };
        let Some(page) = doc.page(self.page_idx) else { return };
        let (_, _, vw, _) = self.viewport();
        let rot = ((page.rotate % 360) + 360) % 360;
        let dw = if rot == 90 || rot == 270 { page.height() } else { page.width() };
        if dw <= 0.0 { return; }
        self.zoom = (vw as f32 / dw).clamp(0.25, 4.0);
        self.scroll_x = 0.0;
        self.scroll_y = 0.0;
        self.clamp_scroll();
        self.dirty = true;
    }

    fn zoom_by(&mut self, factor: f32) {
        let old = self.zoom;
        let new = (old * factor).clamp(0.25, 4.0);
        if (new - old).abs() < 0.001 { return; }
        let (_, _, vw, vh) = self.viewport();
        self.scroll_x = (self.scroll_x + vw as f32 * 0.5) * (new / old) - vw as f32 * 0.5;
        self.scroll_y = (self.scroll_y + vh as f32 * 0.5) * (new / old) - vh as f32 * 0.5;
        self.zoom = new;
        self.clamp_scroll();
        self.dirty = true;
    }

    fn reset_zoom(&mut self) {
        let old = self.zoom;
        if (old - 1.0).abs() < 0.001 { return; }
        let (_, _, vw, vh) = self.viewport();
        self.scroll_x = (self.scroll_x + vw as f32 * 0.5) * (1.0 / old) - vw as f32 * 0.5;
        self.scroll_y = (self.scroll_y + vh as f32 * 0.5) * (1.0 / old) - vh as f32 * 0.5;
        self.zoom = 1.0;
        self.clamp_scroll();
        self.dirty = true;
    }

    fn scroll_by(&mut self, dx: f32, dy: f32) {
        self.scroll_x += dx;
        self.scroll_y += dy;
        self.clamp_scroll();
        self.dirty = true;
    }

    fn open_document(&mut self, path: &str, win: &wm::Win) {
        if !path.starts_with('/') {
            self.error = Some("Please choose a PDF file");
            self.dirty = true;
            return;
        }
        /* drop the old parser before overwriting its input buffer */
        self.doc = None;
        self.content = None;
        self.order.clear();
        self.selection = None;
        let pbytes = path.as_bytes();
        let n = pbytes.len().min(self.path.len());
        self.path[..n].copy_from_slice(&pbytes[..n]);
        let Some(st) = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE) else {
            self.error = Some("Cannot open file");
            self.dirty = true;
            return;
        };
        if st.size < 8 || st.size > PDF_CAP as u64 {
            self.error = Some("File is not a supported PDF (max 16 MiB)");
            self.dirty = true;
            return;
        }
        let Some(fd) = fs::open(path, false) else {
            self.error = Some("Cannot open file");
            self.dirty = true;
            return;
        };
        let buf = unsafe { core::slice::from_raw_parts_mut(PDF_VA as *mut u8, PDF_CAP) };
        let size = st.size as usize;
        let mut got_total = 0usize;
        let mut ok = true;
        while got_total < size {
            let end = (got_total + 4096).min(size);
            let got = fs::read(fd, &mut buf[got_total..end]);
            if got <= 0 { ok = false; break; }
            got_total += got as usize;
        }
        fs::close(fd);
        if !ok || got_total != size {
            self.error = Some("Cannot read file");
            self.dirty = true;
            return;
        }
        let data: &'static [u8] = unsafe { core::slice::from_raw_parts(PDF_VA as *const u8, size) };
        match PdfDoc::open(data) {
            Ok(doc) => {
                let has_outline = !doc.outline().is_empty();
                self.sidebar = has_outline;
                self.doc = Some(doc);
                self.page_idx = 0;
                self.clipboard.clear();
                self.error = None;
                win.set_title("PDF Viewer");
                self.load_page(0);
                self.fit_width();
                if self.error.is_some() {
                    self.set_status("打开失败");
                } else {
                    self.set_status("已打开 PDF");
                }
            }
            Err(e) => {
                self.doc = None;
                self.content = None;
                self.order.clear();
                self.error = Some(e);
                self.set_status("打开失败");
            }
        }
        self.dirty = true;
    }

    fn goto(&mut self, idx: usize) {
        let n = self.doc.as_ref().map_or(0, |d| d.page_count());
        if n == 0 { return; }
        self.page_idx = idx.min(n - 1);
        self.selection = None;
        let Some(doc) = self.doc.as_mut() else { return };
        match doc.extract_page(self.page_idx) {
            Ok(content) => {
                let mut order: Vec<usize> = (0..content.texts.len()).collect();
                order.sort_by(|&a, &b| {
                    let ta = &content.texts[a];
                    let tb = &content.texts[b];
                    if (ta.y - tb.y).abs() > 2.0 {
                        ta.y.partial_cmp(&tb.y).unwrap_or(core::cmp::Ordering::Equal)
                    } else {
                        ta.x.partial_cmp(&tb.x).unwrap_or(core::cmp::Ordering::Equal)
                    }
                });
                self.order = order;
                self.content = Some(content);
                self.error = None;
            }
            Err(e) => {
                self.content = None;
                self.order.clear();
                self.error = Some(e);
            }
        }
        self.clamp_scroll();
        self.dirty = true;
    }

    /* ---- text selection / copy ---- */
    fn hit_text(&self, page_x: f32, page_y: f32) -> Option<usize> {
        let content = self.content.as_ref()?;
        let mut best: Option<(usize, f32)> = None;
        for (pos, &idx) in self.order.iter().enumerate() {
            let t = &content.texts[idx];
            if t.invisible { continue; }
            let r = t.rect();
            let dx = if page_x < r[0] { r[0] - page_x } else if page_x > r[2] { page_x - r[2] } else { 0.0 };
            let dy = if page_y < r[1] { r[1] - page_y } else if page_y > r[3] { page_y - r[3] } else { 0.0 };
            let d = dx * dx + dy * dy;
            if d < 100.0 || d == 0.0 {
                if best.map_or(true, |(_, bd)| d < bd) {
                    best = Some((pos, d));
                }
            }
        }
        best.map(|(p, _)| p)
    }

    fn selection_text(&self) -> String {
        let Some(content) = self.content.as_ref() else { return String::new() };
        let Some(sel) = self.selection else {
            return content.text_all();
        };
        let mut out = String::new();
        let a = sel.start.min(sel.end);
        let b = sel.start.max(sel.end);
        let mut last_y: Option<f32> = None;
        let mut last_x1 = 0.0f32;
        let mut last_size = 10.0f32;
        for pos in a..=b {
            if pos >= self.order.len() { break; }
            let t = &content.texts[self.order[pos]];
            if t.invisible && t.text.trim().is_empty() { continue; }
            if let Some(ly) = last_y {
                if (t.y - ly).abs() > (last_size.max(t.size) * 0.45).max(3.0) {
                    if !out.ends_with('\n') { out.push('\n'); }
                } else if t.x - last_x1 > last_size.max(t.size) * 0.22 {
                    if !out.ends_with(' ') && !out.ends_with('\n') && !t.text.starts_with(' ') {
                        out.push(' ');
                    }
                }
            }
            out.push_str(&t.text);
            last_y = Some(t.y);
            last_x1 = t.x + t.width;
            last_size = t.size;
        }
        if out.len() > MAX_SELECT { out.truncate(MAX_SELECT); }
        out
    }

    fn copy_selection(&mut self) {
        if self.doc.is_none() { return; }
        let s = self.selection_text();
        let n = s.chars().count();
        self.clipboard = s;
        let msg_zh = if n == 0 { "没有可复制的文本" } else { "已复制到剪贴板" };
        if n == 0 {
            self.set_status(msg_zh);
        } else {
            let mut buf = [0u8; 96];
            let b = msg_zh.as_bytes();
            let mut k = b.len().min(70);
            buf[..k].copy_from_slice(&b[..k]);
            buf[k] = b' '; k += 1;
            let mut digits = [0u8; 8];
            let mut dn = 0;
            let mut x = n;
            if x == 0 { digits[0] = b'0'; dn = 1; }
            while x > 0 { digits[dn] = b'0' + (x % 10) as u8; x /= 10; dn += 1; }
            while dn > 0 && k < 90 { dn -= 1; buf[k] = digits[dn]; k += 1; }
            buf[k] = b' '; k += 1;
            buf[k] = b'x'; k += 1;
            buf[k] = b' '; k += 1;
            buf[k] = b'c'; k += 1;
            let s2 = unsafe { core::str::from_utf8_unchecked(&buf[..k]) };
            self.set_status(s2);
        }
        self.dirty = true;
    }

    /* ---- rendering ---- */
    fn render(&self) {
        let px = pixels();
        let bg = 0xFF00_0000 | (ui::bg() & 0x00FF_FFFF);
        for p in px.iter_mut() { *p = bg; }
        let (vx, vy, vw, vh) = self.viewport();
        let clip = Clip { x0: vx as i32, y0: vy as i32, x1: (vx + vw) as i32, y1: (vy + vh) as i32 };
        fill_rect(px, Clip { x0: 0, y0: 0, x1: SURF_W as i32, y1: SURF_H as i32 }, 0, 0, SURF_W as i32, SURF_H as i32, bg);
        let canvas = 0xFF00_0000 | (ui::canvas() & 0x00FF_FFFF);
        fill_rect(px, clip, vx as i32, vy as i32, vw as i32, vh as i32, canvas);
        let Some(view) = self.view() else { return };
        let Some(content) = self.content.as_ref() else { return };
        let psx = view.map(0.0, 0.0);
        let pex = view.map(view.pw, view.ph);
        let pminx = psx.0.min(pex.0).floor() as i32 - 1;
        let pminy = psx.1.min(pex.1).floor() as i32 - 1;
        let pmaxx = psx.0.max(pex.0).ceil() as i32 + 1;
        let pmaxy = psx.1.max(pex.1).ceil() as i32 + 1;
        /* subtle page shadow/border, then white sheet */
        fill_rect(px, clip, pminx + 2, pminy + 2, pmaxx - pminx, pmaxy - pminy, 0xFF000000);
        fill_rect(px, clip, pminx, pminy, pmaxx - pminx, pmaxy - pminy, 0xFFFFFFFF);
        fill_rect(px, clip, pminx, pminy, pmaxx - pminx, 1, 0xFF9CA3AF);
        fill_rect(px, clip, pminx, pmaxy - 1, pmaxx - pminx, 1, 0xFF9CA3AF);
        fill_rect(px, clip, pminx, pminy, 1, pmaxy - pminy, 0xFF9CA3AF);
        fill_rect(px, clip, pmaxx - 1, pminy, 1, pmaxy - pminy, 0xFF9CA3AF);

        for img in &content.images { draw_image(px, &view, clip, img); }
        for path in &content.paths { draw_path(px, &view, clip, path); }
        if let Some(sel) = self.selection {
            let a = sel.start.min(sel.end);
            let b = sel.start.max(sel.end);
            for pos in a..=b {
                if pos >= self.order.len() { break; }
                let t = &content.texts[self.order[pos]];
                if t.invisible { continue; }
                let r = t.rect();
                fill_page_rect(px, &view, clip, r[0], r[1], r[2] - r[0], r[3] - r[1], 0xFFB8D8FF);
            }
        }
        for t in &content.texts { draw_text_item(px, &view, clip, t); }
    }

    fn draw_ui(&self, win: &mut wm::Win) {
        /* Toolbar background */
        win.fill(0, 0, WIN_W as i16, TOOLBAR_H, ui::card_bg());
        win.fill(0, TOOLBAR_H - 1, WIN_W as i16, 1, ui::line());
        let labels_toggle = ui::l("目录", "Outline");
        let labels_prev = ui::l("上一页", "Prev");
        let labels_next = ui::l("下一页", "Next");
        let labels_fit = ui::l("适宽", "Fit");
        let labels_copy = ui::l("复制", "Copy");
        let y = 6i16;
        let h = 28i16;
        if self.sidebar {
            ui::button(win, TB_X[0], y, TB_W[0], h, labels_toggle, ui::accent());
        } else {
            ui::ghost(win, TB_X[0], y, TB_W[0], h, labels_toggle);
        }
        ui::ghost(win, TB_X[1], y, TB_W[1], h, labels_prev);
        /* page indicator / goto field */
        let mut page_label = ui::Buf::new();
        if self.goto_mode {
            page_label.s(ui::l("转到 ", "Go "));
            if self.goto_n > 0 {
                page_label.s(core::str::from_utf8(&self.goto_buf[..self.goto_n]).unwrap_or(""));
            } else {
                page_label.s("_");
            }
        } else {
            page_label.num((self.page_idx + 1) as u32);
            page_label.s(" / ");
            page_label.num(self.doc.as_ref().map_or(0, |d| d.page_count()) as u32);
        }
        if self.goto_mode {
            ui::button(win, TB_X[2], y, TB_W[2], h, page_label.str(), ui::accent());
        } else {
            ui::ghost(win, TB_X[2], y, TB_W[2], h, page_label.str());
        }
        ui::ghost(win, TB_X[3], y, TB_W[3], h, labels_next);
        ui::ghost(win, TB_X[4], y, TB_W[4], h, "-");
        let mut zl = ui::Buf::new();
        let zpct = (self.zoom * 100.0).round() as u32;
        zl.num(zpct);
        zl.s("%");
        ui::ghost(win, TB_X[5], y, TB_W[5], h, zl.str());
        ui::ghost(win, TB_X[6], y, TB_W[6], h, "+");
        ui::ghost(win, TB_X[7], y, TB_W[7], h, labels_fit);
        ui::ghost(win, TB_X[8], y, TB_W[8], h, labels_copy);
        /* status on the right */
        let st = self.status_str();
        if !st.is_empty() {
            let maxw: i16 = (WIN_W as i16 - (TB_X[8] + TB_W[8]) - 12).max(40);
            let fit = ui::fit(st, maxw);
            let tw = ui::width(fit);
            win.text(WIN_W as i16 - 8 - tw, 13, ui::dim(), fit);
        }
        /* outline sidebar */
        if self.sidebar {
            let sx = WIN_W as i16 - SIDEBAR_W;
            win.fill(sx, TOOLBAR_H, SIDEBAR_W, WIN_H as i16 - TOOLBAR_H, ui::bg());
            win.fill(sx, TOOLBAR_H, 1, WIN_H as i16 - TOOLBAR_H, ui::line());
            win.text(sx + 12, TOOLBAR_H + 9, ui::text(), ui::l("目录", "Contents"));
            if let Some(doc) = self.doc.as_ref() {
                let ol = doc.outline();
                let row_h = 21i16;
                let y0 = TOOLBAR_H + 32;
                let max_rows = ((WIN_H as i16 - y0 - 8) / row_h).max(0) as usize;
                for (i, item) in ol.iter().take(max_rows.min(20)).enumerate() {
                    let ry = y0 + i as i16 * row_h;
                    let sel = item.page == self.page_idx;
                    if sel {
                        win.fill(sx + 1, ry, SIDEBAR_W - 2, row_h, ui::row_sel());
                        win.fill(sx + 1, ry + 4, 3, row_h - 8, ui::accent());
                    }
                    let indent = 10 + (item.depth.min(4) as i16) * 10;
                    let label = ui::fit(&item.title, SIDEBAR_W - indent - 10);
                    win.text(sx + indent, ry + 4, if sel { ui::text() } else { ui::dim() }, label);
                }
                if ol.is_empty() {
                    win.text(sx + 12, TOOLBAR_H + 40, ui::dim(), ui::l("无目录", "No outline"));
                }
            }
        }
        if let Some(doc) = self.doc.as_ref() {
            if let Some(page) = doc.page(self.page_idx) {
                let mut b = ui::Buf::new();
                let w = page.width() as u32;
                let h = page.height() as u32;
                b.num(w).s("x").num(h);
                win.text(8, WIN_H as i16 - 16, ui::dim(), b.str());
            }
        }
        if let Some(err) = self.error {
            let msg = ui::fit(err, WIN_W as i16 - 40);
            win.text(20, TOOLBAR_H + 16, ui::danger(), msg);
        }
    }
}

/* ---- toolbar geometry ------------------------------------------------- */
const TB_X: [i16; 9] = [8, 78, 148, 238, 308, 346, 398, 436, 498];
const TB_W: [i16; 9] = [64, 64, 84, 64, 32, 46, 32, 56, 56];

fn tb_hit(x: i32, y: i32) -> Option<usize> {
    if y < 0 || y >= TOOLBAR_H as i32 { return None; }
    for i in 0..TB_X.len() {
        let rx = TB_X[i] as i32;
        if x >= rx && x < rx + TB_W[i] as i32 { return Some(i); }
    }
    None
}

fn outline_row_at(y: i32) -> Option<usize> {
    let y0 = TOOLBAR_H as i32 + 32;
    if y < y0 { return None; }
    let row = (y - y0) / 21;
    if row < 0 || row >= 20 { return None; }
    Some(row as usize)
}

fn handle_toolbar(v: &mut Viewer, idx: usize) {
    match idx {
        0 => {
            v.sidebar = !v.sidebar;
            if v.sidebar {
                v.clamp_scroll();
            } else {
                v.fit_width();
            }
            v.dirty = true;
            /* keep current zoom when opening; when closing fit width is fine */
            if v.sidebar { v.clamp_scroll(); }
        }
        1 => {
            if v.page_idx > 0 { v.goto(v.page_idx - 1); }
        }
        2 => {
            v.goto_mode = !v.goto_mode;
            v.goto_n = 0;
            v.dirty = true;
        }
        3 => {
            let n = v.doc.as_ref().map_or(0, |d| d.page_count());
            if v.page_idx + 1 < n { v.goto(v.page_idx + 1); }
        }
        4 => v.zoom_by(0.85),
        5 => v.reset_zoom(),
        6 => v.zoom_by(1.18),
        7 => v.fit_width(),
        8 => v.copy_selection(),
        _ => {}
    }
}

fn parse_goto(buf: &[u8], n: usize, pages: usize) -> Option<usize> {
    if n == 0 || pages == 0 { return None; }
    let mut v = 0usize;
    for &b in &buf[..n] {
        if !b.is_ascii_digit() { return None; }
        v = v.saturating_mul(10).saturating_add((b - b'0') as usize);
    }
    if v == 0 { None } else { Some((v - 1).min(pages - 1)) }
}

fn wake_window(win: &wm::Win) {
    win.raise();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    let Some(port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };
    ui::init(sys_port);
    let Some(mut win) = wm::Win::create(port, 140, 70, WIN_W, WIN_H + wm::FRAME_H, "PDF Viewer")
        else { sys::exit(1) };

    let pdf_handle = map_buffer(PDF_CAP, PDF_VA);
    let pixel_handle = map_buffer(SURF_W * SURF_H * 4, PIXEL_VA);
    let font_handle = map_buffer(FONT_CAP, FONT_VA);
    let ok_mem = pdf_handle.is_some() && pixel_handle.is_some() && font_handle.is_some();
    if ok_mem {
        let _ = load_font_index();
        load_system_font();
    }

    let mut v = Viewer::new();
    if !ok_mem {
        v.error = Some("PDF viewer memory unavailable");
    }
    if let Some(h) = pixel_handle {
        if !win.surface_fit(h, 0, SURF_W as u32, SURF_H as u32) {
            v.error = Some("Cannot create display surface");
        }
    }

    /* launcher may already have dropped a path */
    let mut slot = [0u8; 254];
    if let Some(n) = launch::take(openwith::PDFVIEWER, &mut slot) {
        let path = core::str::from_utf8(&slot[..n]).unwrap_or("");
        v.open_document(path, &win);
    } else {
        v.set_status(ui::l("请从文件管理器打开 PDF 文件", "Open a PDF from the file manager"));
    }
    v.render();
    v.dirty = true;
    let mut idle = 0u32;
    loop {
        if v.dirty {
            v.render();
            win.clear();
            v.draw_ui(&mut win);
            win.invalidate();
            v.dirty = false;
        }
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => { win.destroy(); sys::exit(0); }
                wm::Ev::Key(key, mods) => {
                    const MOD_CTRL: u8 = 0x02;
                    let ctrl = (mods & MOD_CTRL) != 0;
                    if v.goto_mode {
                        match key {
                            wm::KEY_ESC => { v.goto_mode = false; v.dirty = true; }
                            wm::KEY_BACK => {
                                if v.goto_n > 0 { v.goto_n -= 1; v.dirty = true; }
                            }
                            wm::KEY_ENTER => {
                                let n = v.doc.as_ref().map_or(0, |d| d.page_count());
                                if let Some(idx) = parse_goto(&v.goto_buf, v.goto_n, n) {
                                    v.goto(idx);
                                    v.goto_mode = false;
                                }
                                v.dirty = true;
                            }
                            k if (b'0' as u32..=b'9' as u32).contains(&k) => {
                                if v.goto_n < v.goto_buf.len() {
                                    v.goto_buf[v.goto_n] = k as u8;
                                    v.goto_n += 1;
                                    v.dirty = true;
                                }
                            }
                            _ => {}
                        }
                        continue;
                    }
                    match key {
                        k if ctrl && (k == 'c' as u32 || k == 'C' as u32) => v.copy_selection(),
                        k if ctrl && (k == 'a' as u32 || k == 'A' as u32) => {
                            if !v.order.is_empty() {
                                v.selection = Some(Selection { start: 0, end: v.order.len() - 1 });
                            }
                            v.dirty = true;
                        }
                        k if ctrl && (k == '+' as u32 || k == '=' as u32) => v.zoom_by(1.18),
                        k if ctrl && (k == '-' as u32 || k == '_' as u32) => v.zoom_by(0.85),
                        wm::KEY_LEFT | wm::KEY_PGUP => {
                            if v.page_idx > 0 { v.goto(v.page_idx - 1); }
                        }
                        wm::KEY_RIGHT | wm::KEY_PGDN => {
                            let n = v.doc.as_ref().map_or(0, |d| d.page_count());
                            if v.page_idx + 1 < n { v.goto(v.page_idx + 1); }
                        }
                        wm::KEY_HOME => v.goto(0),
                        wm::KEY_END => {
                            let n = v.doc.as_ref().map_or(0, |d| d.page_count());
                            if n > 0 { v.goto(n - 1); }
                        }
                        wm::KEY_UP => v.scroll_by(0.0, -60.0),
                        wm::KEY_DOWN => v.scroll_by(0.0, 60.0),
                        wm::KEY_TAB => { handle_toolbar(&mut v, 0); }
                        wm::KEY_ESC => {
                            if v.selection.is_some() {
                                v.selection = None;
                                v.dirty = true;
                            }
                        }
                        k if k == '+' as u32 || k == '=' as u32 => v.zoom_by(1.18),
                        k if k == '-' as u32 || k == '_' as u32 => v.zoom_by(0.85),
                        k if k == 'f' as u32 || k == 'F' as u32 => v.fit_width(),
                        k if k == 'g' as u32 || k == 'G' as u32 => {
                            v.goto_mode = true;
                            v.goto_n = 0;
                            v.dirty = true;
                        }
                        k if k == ' ' as u32 => {
                            v.scroll_by(0.0, (WIN_H as i16 - TOOLBAR_H) as f32 * 0.8);
                        }
                        _ => {}
                    }
                }
                wm::Ev::Mouse(m) => {
                    let mx = m.x;
                    let my = m.y;
                    match m.kind {
                        wm::MOUSE_DOWN if m.button & wm::BUTTON_LEFT != 0 => {
                            if let Some(idx) = tb_hit(mx, my) {
                                handle_toolbar(&mut v, idx);
                                continue;
                            }
                            let (vx, vy, vw, vh) = v.viewport();
                            let sx = WIN_W as i16 - SIDEBAR_W;
                            if v.sidebar && mx >= sx as i32 && mx < WIN_W && my >= TOOLBAR_H as i32 {
                                if let Some(row) = outline_row_at(my) {
                                    let target = v.doc.as_ref().and_then(|d| d.outline().get(row).map(|o| o.page));
                                    if let Some(p) = target { v.goto(p); }
                                }
                                continue;
                            }
                            if mx >= vx as i32 && mx < (vx + vw) as i32
                                && my >= vy as i32 && my < (vy + vh) as i32
                            {
                                if let Some(view) = v.view() {
                                    let (pxp, pyp) = view.inv(mx as f32, my as f32);
                                    if let Some(pos) = v.hit_text(pxp, pyp) {
                                        v.selection = Some(Selection { start: pos, end: pos });
                                        v.dragging = true;
                                    } else {
                                        v.selection = None;
                                        v.dragging = false;
                                    }
                                    v.dirty = true;
                                }
                            }
                        }
                        wm::MOUSE_MOVE => {
                            if v.dragging {
                                let (vx, vy, vw, vh) = v.viewport();
                                if mx >= vx as i32 && mx < (vx + vw) as i32
                                    && my >= vy as i32 && my < (vy + vh) as i32
                                {
                                    if let Some(view) = v.view() {
                                        let (pxp, pyp) = view.inv(mx as f32, my as f32);
                                        if let Some(pos) = v.hit_text(pxp, pyp) {
                                            if let Some(sel) = v.selection.as_mut() {
                                                sel.end = pos;
                                                v.dirty = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        wm::MOUSE_UP => {
                            v.dragging = false;
                        }
                        wm::MOUSE_WHEEL => {
                            let steps = m.wheel as f32;
                            if (m.mods & 0x02) != 0 {
                                if steps > 0.0 { v.zoom_by(1.18); } else if steps < 0.0 { v.zoom_by(0.85); }
                            } else if steps != 0.0 {
                                v.scroll_by(0.0, -steps * 52.0);
                            }
                        }
                        _ => {}
                    }
                }
                _ => {}
            }
        }
        /* idle: poll launch slot to pick up another file from fileman */
        idle += 1;
        if idle >= SLOT_POLL_TICKS {
            idle = 0;
            if let Some(n) = launch::take(openwith::PDFVIEWER, &mut slot) {
                let path = core::str::from_utf8(&slot[..n]).unwrap_or("");
                if !path.is_empty() {
                    v.open_document(path, &win);
                    wake_window(&win);
                }
            }
        }
        if v.dirty {
            v.render();
            win.clear();
            v.draw_ui(&mut win);
            win.invalidate();
            v.dirty = false;
        }
        sys::sleep_ticks(1);
    }
}
