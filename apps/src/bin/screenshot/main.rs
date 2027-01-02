//! Novus OS - 截图工具。
//!
//! 全屏、矩形选区、窗口、滚动长截图；复制到系统剪贴板或保存为 PNG。
//! 像素从 WM 直接写进本进程的 vidmem 对象（NWM_REQ_CAPTURE），PNG 由
//! `novus_apps::screenshot_core` 以 stored DEFLATE 流式编码：保存时每次
//! 写不超过 4 KiB，复制时一次写进内核剪贴板的 vidmem 对象。

#![no_std]
#![no_main]

use novus_apps::screenshot_core::{self, Stitch};
use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const DW: i16 = 760;
const DH: i16 = 560;

/* Fixed user virtual addresses for the three vidmem objects. */
const CAP_VA: u64 = 0x2000_0000;
const LONG_VA: u64 = 0x2400_0000;
/* Above the NUC image (0x400000) and stack (below 0xA0000000), and below the
 * anonymous-mapping window at 0x200000000000. Every clipboard copy gets a
 * fresh 16 MiB slot so a reused vidmem handle never collides with a stale PTE. */
const CLIP_VA_BASE: u64 = 0x0000_0001_0000_0000;
const CLIP_VA_STRIDE: u64 = 0x0100_0000;

const MAX_VMEM: u32 = 16 * 1024 * 1024;
const MAX_WINS: usize = 8;
const BTN_COUNT: usize = 6;
const FOOT_H: i16 = 30;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Active {
    None,
    Cap,
    Long,
}

#[derive(Clone, Copy)]
struct WinEntry {
    id: u32,
    len: usize,
    title: [u8; 24],
}

impl WinEntry {
    fn empty() -> WinEntry {
        WinEntry { id: 0, len: 0, title: [0u8; 24] }
    }
    fn title(&self) -> &str {
        core::str::from_utf8(&self.title[..self.len]).unwrap_or("?")
    }
}

struct State {
    cap_handle: u32,
    long_handle: u32,
    long_words: usize,
    clip_va: u64,
    cap_w: u32,
    cap_h: u32,
    long_w: u32,
    long_h: u32,
    long_cap_rows: u32,
    active: Active,
    sel: Option<(i32, i32, i32, i32)>,
    selecting: bool,
    drag_start: Option<(i32, i32)>,
    show_windows: bool,
    wins: [WinEntry; MAX_WINS],
    win_count: usize,
    target: u32,
    note: [u8; 96],
    note_len: usize,
}

impl State {
    fn set_note(&mut self, s: &str) {
        let b = s.as_bytes();
        let n = b.len().min(self.note.len());
        self.note[..n].copy_from_slice(&b[..n]);
        self.note_len = n;
    }
    fn note(&self) -> &str {
        core::str::from_utf8(&self.note[..self.note_len]).unwrap_or("")
    }
}

fn toolbar_y() -> i16 { ui::px(12) }
fn preview_top() -> i32 { ui::px(84) as i32 }
fn footer_y() -> i16 { ui::ch() - ui::px(FOOT_H) }
fn preview_area() -> (i32, i32, i32, i32) {
    (0, preview_top(), ui::cw() as i32, ui::ch() as i32 - preview_top())
}

fn btn_rect(i: usize) -> (i16, i16, i16, i16) {
    let x = ui::px(12) + i as i16 * (ui::px(108) + ui::px(8));
    (x, toolbar_y(), ui::px(108), ui::px(34))
}

fn button_at(x: i32, y: i32) -> Option<usize> {
    for i in 0..BTN_COUNT {
        if ui::inside(btn_rect(i), x, y) {
            return Some(i);
        }
    }
    None
}

fn btn_labels() -> [(&'static str, &'static str); BTN_COUNT] {
    [
        ("全屏", "Screen"),
        ("矩形选区", "Region"),
        ("窗口", "Window"),
        ("长截图", "Long"),
        ("复制", "Copy"),
        ("保存", "Save"),
    ]
}

fn preview_fit(w: u32, h: u32) -> (i32, i32, i32, i32) {
    let (ax, ay, aw, ah) = preview_area();
    screenshot_core::fit_rect(ax, ay, aw, ah, w as i32, h as i32)
}

fn word_slice(va: u64, words: usize) -> &'static mut [u32] {
    unsafe { core::slice::from_raw_parts_mut(va as *mut u32, words) }
}

fn map_buffer(size: u32, va: u64) -> Option<u32> {
    let h = sys::vmem_alloc(size, 0);
    if h == 0 {
        return None;
    }
    if sys::vmem_map(h, va, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
        let _ = sys::vmem_free(h);
        return None;
    }
    Some(h)
}

fn refresh_windows(win: &wm::Win, own_id: u32, st: &mut State) {
    st.win_count = 0;
    st.wins = [WinEntry::empty(); MAX_WINS];
    let mut idx = 0u32;
    while idx < 32 && st.win_count < MAX_WINS {
        let Some(r) = win.window_list(idx) else { break };
        if r.total == 0 || idx >= r.total {
            break;
        }
        idx += 1;
        if r.status != 0 {
            break;
        }
        if r.info.win == own_id || r.info.state != 0 {
            continue;
        }
        let mut e = WinEntry::empty();
        e.id = r.info.win;
        let mut n = 0usize;
        while n < r.info.title.len() && n < e.title.len() && r.info.title[n] != 0 {
            e.title[n] = r.info.title[n];
            n += 1;
        }
        e.len = n;
        st.wins[st.win_count] = e;
        st.win_count += 1;
    }
}

fn activate_cap(win: &wm::Win, st: &mut State, w: u32, h: u32) -> bool {
    st.cap_w = w;
    st.cap_h = h;
    st.active = Active::Cap;
    st.sel = None;
    st.selecting = false;
    st.drag_start = None;
    if !win.surface_fit(st.cap_handle, preview_top(), w, h) {
        st.set_note("无法显示预览");
        return false;
    }
    true
}

fn capture_screen(win: &wm::Win, st: &mut State) -> bool {
    let Some(r) = win.capture(st.cap_handle, wm::CAP_SCREEN, 0, 0, 0, 0, 0, 0) else {
        st.set_note("截图请求失败");
        return false;
    };
    if r.status != 0 || r.width == 0 || r.height == 0 {
        st.set_note("截图失败");
        return false;
    }
    activate_cap(win, st, r.width, r.height)
}

fn capture_window(win: &wm::Win, st: &mut State, target: u32) -> bool {
    let Some(r) = win.capture(st.cap_handle, wm::CAP_WINDOW, target, 0, 0, 0, 0, 0) else {
        st.set_note("截图请求失败");
        return false;
    };
    if r.status != 0 || r.width == 0 || r.height == 0 {
        st.set_note("窗口已关闭或已最小化");
        return false;
    }
    activate_cap(win, st, r.width, r.height)
}

fn capture_source(win: &wm::Win, st: &mut State) -> bool {
    if st.target != 0 {
        capture_window(win, st, st.target)
    } else {
        capture_screen(win, st)
    }
}

fn long_start(win: &wm::Win, st: &mut State) -> bool {
    if !capture_source(win, st) {
        return false;
    }
    let w = st.cap_w as usize;
    let h = st.cap_h as usize;
    let Some(words) = w.checked_mul(h) else { return false };
    let cap = word_slice(CAP_VA, words);
    if st.long_handle == 0 || st.long_words == 0 {
        st.set_note("长截图缓冲区不可用");
        return false;
    }
    let long_words = st.long_words;
    let long = word_slice(LONG_VA, long_words);
    long[..words].copy_from_slice(&cap[..words]);
    st.long_w = st.cap_w;
    st.long_h = st.cap_h;
    st.long_cap_rows = (long_words / w.max(1)) as u32;
    st.active = Active::Long;
    st.sel = None;
    if !win.surface_fit(st.long_handle, preview_top(), st.long_w, st.long_h) {
        st.set_note("无法显示预览");
        return false;
    }
    st.set_note("长截图：滚动目标窗口后按空格/再点长截图追加，Enter 完成");
    true
}

fn long_append(win: &wm::Win, st: &mut State) {
    if st.active != Active::Long || st.long_h == 0 {
        long_start(win, st);
        return;
    }
    let saved_w = st.long_w;
    let saved_h = st.long_h;
    if !capture_source(win, st) {
        // capture_source switched active to Cap; restore the long view.
        st.active = Active::Long;
        st.cap_w = saved_w;
        st.cap_h = saved_h;
        let _ = win.surface_fit(st.long_handle, preview_top(), saved_w, saved_h);
        return;
    }
    let fw = st.cap_w;
    let fh = st.cap_h;
    if fw != saved_w {
        st.set_note("窗口宽度变化，无法拼接");
        st.active = Active::Long;
        let _ = win.surface_fit(st.long_handle, preview_top(), saved_w, saved_h);
        return;
    }
    let w = fw as usize;
    let next_words = w * fh as usize;
    let long_words = st.long_words;
    let next_src = word_slice(CAP_VA, next_words);
    let long = word_slice(LONG_VA, long_words);
    let mut base_h = saved_h as usize;
    let res = screenshot_core::stitch(long, w, st.long_cap_rows as usize, &mut base_h,
                                      next_src, fh as usize);
    st.active = Active::Long;
    match res {
        Stitch::Added(n) => {
            st.long_h = base_h as u32;
            let mut s = ui::Buf::new();
            s.s("已追加 ").num(n as u32).s(" 行，共 ").num(base_h as u32).s(" 行");
            let t = s.str().as_bytes();
            let mut buf = [0u8; 96];
            let k = t.len().min(buf.len());
            buf[..k].copy_from_slice(&t[..k]);
            st.note_len = k;
            st.note[..k].copy_from_slice(&buf[..k]);
        }
        Stitch::NoChange => st.set_note("内容未变化，请继续滚动"),
        Stitch::NoOverlap => st.set_note("未找到重叠区域，请小幅滚动后再试"),
        Stitch::Full => st.set_note("已达到长截图最大高度"),
    }
    let _ = win.surface_fit(st.long_handle, preview_top(), st.long_w, st.long_h);
}

/* Current image rectangle to encode: (va, stride, x, y, w, h). */
fn active_image(st: &State) -> Option<(u64, usize, usize, usize, usize, usize)> {
    match st.active {
        Active::None => None,
        Active::Long => {
            if st.long_h == 0 || st.long_w == 0 { None }
            else { Some((LONG_VA, st.long_w as usize, 0, 0, st.long_w as usize, st.long_h as usize)) }
        }
        Active::Cap => {
            if st.cap_w == 0 || st.cap_h == 0 { return None; }
            let (mut x, mut y, mut w, mut h) = (0i32, 0i32, st.cap_w as i32, st.cap_h as i32);
            if let Some((sx, sy, sw, sh)) = st.sel {
                if sw > 0 && sh > 0 {
                    x = sx; y = sy; w = sw; h = sh;
                }
            }
            Some((CAP_VA, st.cap_w as usize, x as usize, y as usize, w as usize, h as usize))
        }
    }
}

fn copy_to_clipboard(sys_port: u64, st: &mut State) -> bool {
    let Some((va, stride, x, y, w, h)) = active_image(st) else {
        st.set_note("没有可复制的截图");
        return false;
    };
    let Some(size) = screenshot_core::png_size(w as u32, h as u32) else {
        st.set_note("选区为空");
        return false;
    };
    if size as u32 > sinfo::CLIP_MAX_BYTES {
        st.set_note("图片过大，无法放入剪贴板");
        return false;
    }
    let Some(r) = sinfo::clipboard_begin_png(sys_port, size as u32, w as u32, h as u32) else {
        st.set_note("剪贴板不可用");
        return false;
    };
    if r.status != 0 || r.handle == 0 {
        st.set_note("剪贴板分配失败");
        return false;
    }
    let clip_va = st.clip_va;
    st.clip_va = st.clip_va.wrapping_add(CLIP_VA_STRIDE);
    if clip_va < CLIP_VA_BASE || clip_va >= 0x0000_4000_0000_0000 {
        st.clip_va = CLIP_VA_BASE;
    }
    if sys::vmem_map(r.handle, clip_va, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
        st.set_note("剪贴板映射失败");
        return false;
    }
    let src = word_slice(va, stride * (y + h));
    let ptr = clip_va as *mut u8;
    let mut pos = 0usize;
    let mut emit = |bytes: &[u8]| -> bool {
        if pos + bytes.len() > size { return false; }
        unsafe { core::ptr::copy_nonoverlapping(bytes.as_ptr(), ptr.add(pos), bytes.len()); }
        pos += bytes.len();
        true
    };
    let ok = screenshot_core::encode_png_region(&src[..], stride, x, y, w, h, &mut emit);
    let _ = sys::vmem_free(r.handle);
    if !ok || pos != size {
        st.set_note("PNG 编码失败");
        return false;
    }
    let Some(done) = sinfo::clipboard_commit(sys_port, r.handle, pos as u32, w as u32, h as u32) else {
        st.set_note("剪贴板提交失败");
        return false;
    };
    if done.status != 0 {
        st.set_note("剪贴板提交失败");
        return false;
    }
    let mut s = ui::Buf::new();
    s.s("已复制到剪贴板 (").num(w as u32).s("x").num(h as u32).s(")");
    let b = s.str().as_bytes();
    let n = b.len().min(st.note.len());
    st.note[..n].copy_from_slice(&b[..n]);
    st.note_len = n;
    true
}

struct FileSink {
    fd: u64,
    buf: [u8; 1024],
    len: usize,
    ok: bool,
}

impl FileSink {
    fn put(&mut self, data: &[u8]) -> bool {
        if !self.ok {
            return false;
        }
        let mut used = 0usize;
        while used < data.len() {
            let room = self.buf.len() - self.len;
            let n = room.min(data.len() - used);
            self.buf[self.len..self.len + n].copy_from_slice(&data[used..used + n]);
            self.len += n;
            used += n;
            if self.len == self.buf.len() && !self.flush() {
                return false;
            }
        }
        true
    }
    fn flush(&mut self) -> bool {
        let mut off = 0usize;
        while off < self.len {
            let n = fs::write(self.fd, &self.buf[off..self.len]);
            if n <= 0 {
                self.ok = false;
                return false;
            }
            off += n as usize;
        }
        self.len = 0;
        true
    }
}

fn save_png(fd: u64, va: u64, stride: usize, x: usize, y: usize, w: usize, h: usize) -> bool {
    let src = word_slice(va, stride * (y + h));
    let mut sink = FileSink { fd, buf: [0u8; 1024], len: 0, ok: true };
    let ok = {
        let mut emit = |bytes: &[u8]| -> bool { sink.put(bytes) };
        screenshot_core::encode_png_region(&src[..], stride, x, y, w, h, &mut emit)
    };
    let flushed = sink.flush();
    ok && flushed && sink.ok
}

fn save_to_disk(st: &mut State) -> bool {
    let Some((va, stride, x, y, w, h)) = active_image(st) else {
        st.set_note("没有可保存的截图");
        return false;
    };
    let _ = fs::mkdir("/Users/alice/Pictures");
    let now = sys::localtime().unwrap_or(sys::LocalTime::default());
    let mut name_buf = [0u8; 72];
    let nlen = screenshot_core::file_name(now.year as u32, now.month as u32,
                                         now.day as u32, now.hour as u32,
                                         now.minute as u32, now.second as u32,
                                         0, &mut name_buf);
    let name = core::str::from_utf8(&name_buf[..nlen]).unwrap_or("screenshot.png");
    let dirs = ["/Users/alice/Pictures/", "/tmp/"];
    for dir in dirs.iter() {
        for suffix in 0..64u32 {
            let mut base = [0u8; 72];
            let bn = if suffix == 0 {
                name.len().min(base.len())
            } else {
                // Insert -N before .png.
                let stem_len = name.len().saturating_sub(4);
                let mut k = stem_len.min(base.len());
                base[..k].copy_from_slice(&name.as_bytes()[..k]);
                let mut num = [0u8; 8];
                let mut sn = 0usize;
                let mut v = suffix;
                loop {
                    num[sn] = b'0' + (v % 10) as u8;
                    sn += 1;
                    v /= 10;
                    if v == 0 || sn == num.len() { break; }
                }
                if k < base.len() { base[k] = b'-'; k += 1; }
                let mut j = sn;
                while j > 0 && k < base.len() {
                    j -= 1;
                    base[k] = num[j];
                    k += 1;
                }
                for &b in &name.as_bytes()[stem_len..] {
                    if k < base.len() { base[k] = b; k += 1; }
                }
                k
            };
            let mut path = [0u8; 128];
            let mut pn = 0usize;
            for &b in dir.as_bytes() {
                if pn < path.len() { path[pn] = b; pn += 1; }
            }
            for &b in &base[..bn] {
                if pn < path.len() { path[pn] = b; pn += 1; }
            }
            let Ok(ps) = core::str::from_utf8(&path[..pn]) else { continue };
            let flags = fs::O_WRONLY | fs::O_CREAT | fs::O_EXCL | fs::O_TRUNC;
            let Ok(fd) = fs::openat(fs::AT_FDCWD, ps, flags) else { continue };
            let ok = save_png(fd, va, stride, x, y, w, h);
            let _ = fs::fsync(fd, false);
            fs::close(fd);
            if ok {
                let mut s = ui::Buf::new();
                s.s("已保存: ").s(core::str::from_utf8(&base[..bn]).unwrap_or("screenshot.png"));
                let b = s.str().as_bytes();
                let n = b.len().min(st.note.len());
                st.note[..n].copy_from_slice(&b[..n]);
                st.note_len = n;
                return true;
            }
            st.set_note("写入 PNG 失败");
            return false;
        }
    }
    st.set_note("保存失败：没有可写目录");
    false
}

fn handle_button(win: &wm::Win, st: &mut State, i: usize, own_id: u32, sys_port: u64) {
    match i {
        0 => {
            st.target = 0;
            st.show_windows = false;
            if capture_screen(win, st) {
                let (w, h) = (st.cap_w, st.cap_h);
                let mut s = ui::Buf::new();
                s.s("已截取全屏 ").num(w).s("x").num(h);
                let b = s.str().as_bytes();
                let n = b.len().min(st.note.len());
                st.note[..n].copy_from_slice(&b[..n]);
                st.note_len = n;
            }
        }
        1 => {
            st.target = 0;
            st.show_windows = false;
            if capture_screen(win, st) {
                st.selecting = true;
                st.set_note("在预览上拖拽鼠标选择区域");
            }
        }
        2 => {
            refresh_windows(win, own_id, st);
            st.show_windows = !st.show_windows;
            if st.show_windows {
                st.set_note("点击列表中的窗口进行截图（点击「窗口」关闭列表）");
            }
        }
        3 => {
            st.show_windows = false;
            if st.active == Active::Long && st.long_h > 0 {
                long_append(win, st);
            } else {
                st.set_note("长截图：滚动目标窗口后按空格/再点长截图追加，Enter 完成");
                let _ = long_start(win, st);
            }
        }
        4 => {
            let _ = copy_to_clipboard(sys_port, st);
        }
        5 => {
            let _ = save_to_disk(st);
        }
        _ => {}
    }
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());

    /* Toolbar. */
    let labels = btn_labels();
    for (i, (zh, en)) in labels.iter().enumerate() {
        let (x, y, w, h) = btn_rect(i);
        let selected = match i {
            1 => st.selecting,
            2 => st.show_windows,
            3 => st.active == Active::Long,
            _ => false,
        };
        let bg = if selected { accent } else { ui::card_bg() };
        win.round_fill(x, y, w, h, 6, bg);
        if !selected {
            win.round_frame(x, y, w, h, 6, ui::line());
        }
        let label = ui::l(zh, en);
        let tw = ui::width(label);
        win.text(x + (w - tw) / 2, y + (h - 12) / 2, if selected { ui::on_color(accent) } else { ui::text() }, label);
    }

    /* Info / dimensions line. */
    let mut info = ui::Buf::new();
    match st.active {
        Active::None => { info.s(ui::l("尚未截图", "No screenshot yet")); }
        Active::Cap => {
            info.s(ui::l("截图 ", "Shot ")).num(st.cap_w).s("x").num(st.cap_h);
            if let Some((_, _, sw, sh)) = st.sel {
                if sw > 0 && sh > 0 {
                    info.s(ui::l("  选区 ", "  Selection ")).num(sw as u32).s("x").num(sh as u32);
                }
            }
        }
        Active::Long => {
            info.s(ui::l("长截图 ", "Long shot ")).num(st.long_w).s("x").num(st.long_h);
        }
    }
    win.text(ui::px(14), ui::px(56), ui::dim(), info.str());

    /* Preview. The WM draws the fitted vidmem surface under the client
     * rectangle below preview_top(); selection/list overlays go above it. */
    if st.active == Active::None {
        let (ax, ay, _aw, ah) = preview_area();
        let cx = ax + 24;
        let cy = ay + ah / 2 - 10;
        win.text(cx as i16, cy as i16, ui::dim(),
                 ui::l("点击「全屏」「矩形选区」或「窗口」开始截图",
                       "Click Screen, Region or Window to take a screenshot"));
    }

    if st.active == Active::Cap && st.selecting {
        if let Some((sx, sy, sw, sh)) = st.sel {
            if sw > 0 && sh > 0 {
                let fit = preview_fit(st.cap_w, st.cap_h);
                let px = fit.0 + (sx as i64 * fit.2 as i64 / st.cap_w as i64) as i32;
                let py = fit.1 + (sy as i64 * fit.3 as i64 / st.cap_h as i64) as i32;
                let pw = (sw as i64 * fit.2 as i64 / st.cap_w as i64) as i32;
                let ph = (sh as i64 * fit.3 as i64 / st.cap_h as i64) as i32;
                win.frame(px as i16, py as i16, pw.max(1) as i16, ph.max(1) as i16, accent);
                win.frame((px - 1) as i16, (py - 1) as i16, (pw + 2).max(1) as i16,
                          (ph + 2).max(1) as i16, ui::on_color(accent));
            }
        }
    }

    if st.show_windows {
        let px = ui::px(12);
        let py = ui::px(84);
        let pw = ui::cw() - ui::px(24);
        let ph = (ui::px(40 + 26 * st.win_count.max(1) as i16 + 16)).min(ui::ch() - py - ui::px(50));
        win.round_fill(px, py, pw, ph, 8, ui::card_bg());
        win.round_frame(px, py, pw, ph, 8, ui::line());
        win.text(px + 12, py + 10, accent, ui::l("选择要截取的窗口", "Choose a window to capture"));
        if st.win_count == 0 {
            win.text(px + 12, py + 40, ui::dim(), ui::l("没有可截取的其他窗口", "No other windows"));
        }
        for i in 0..st.win_count {
            let ry = py + ui::px(40) + i as i16 * ui::px(26);
            let e = &st.wins[i];
            win.fill(px + 8, ry, pw - 16, ui::px(24), ui::bg());
            let mut b = ui::Buf::new();
            b.num((i + 1) as u32).s(". ").s(ui::fit(e.title(), pw - 32));
            win.text(px + 16, ry + 6, ui::text(), b.str());
        }
    }

    /* Footer status strip. */
    let fy = footer_y();
    win.fill(0, fy, ui::cw(), ui::px(FOOT_H), ui::card_bg());
    win.text(ui::px(14), fy + ui::px(8), ui::dim(), ui::fit(st.note(), ui::cw() - ui::px(28)));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] screenshot up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, DW, DH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("截图工具", "Screenshot"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, DW, DH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let own_id = win.id;

    let (sw, sh) = ui::display_size(sys_port);
    let sw = (sw as u32).max(1);
    let sh = (sh as u32).max(1);
    let cap_bytes = sw.saturating_mul(sh).saturating_mul(4);
    if cap_bytes == 0 || cap_bytes > MAX_VMEM {
        sys::write(b"[APP] screenshot: screen too large\n");
        win.destroy();
        sys::exit(4);
    }
    let Some(cap_handle) = map_buffer(cap_bytes, CAP_VA) else {
        sys::write(b"[APP] screenshot: capture buffer alloc failed\n");
        win.destroy();
        sys::exit(5);
    };
    let long_bytes = (cap_bytes.saturating_mul(4)).min(MAX_VMEM);
    let long_alloc = if long_bytes > cap_bytes { long_bytes } else { cap_bytes };
    let long_handle = map_buffer(long_alloc, LONG_VA).unwrap_or(0);
    let long_words = if long_handle != 0 { (long_alloc / 4) as usize } else { 0 };

    let mut st = State {
        cap_handle,
        long_handle,
        long_words,
        clip_va: CLIP_VA_BASE,
        cap_w: sw,
        cap_h: sh,
        long_w: 0,
        long_h: 0,
        long_cap_rows: 0,
        active: Active::None,
        sel: None,
        selecting: false,
        drag_start: None,
        show_windows: false,
        wins: [WinEntry::empty(); MAX_WINS],
        win_count: 0,
        target: 0,
        note: [0u8; 96],
        note_len: 0,
    };
    st.set_note("全屏/矩形选区/窗口/长截图 · 复制到剪贴板 · 保存 PNG");
    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    if st.long_handle != 0 { let _ = sys::vmem_free(st.long_handle); }
                    let _ = sys::vmem_free(cap_handle);
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC {
                        if st.show_windows {
                            st.show_windows = false;
                        } else if st.selecting {
                            st.selecting = false;
                            st.drag_start = None;
                        } else {
                            if st.long_handle != 0 { let _ = sys::vmem_free(st.long_handle); }
                            let _ = sys::vmem_free(cap_handle);
                            win.destroy();
                            sys::exit(0);
                        }
                        redraw = true;
                    } else if k == '1' as u32 { handle_button(&win, &mut st, 0, own_id, sys_port); redraw = true; }
                    else if k == '2' as u32 { handle_button(&win, &mut st, 1, own_id, sys_port); redraw = true; }
                    else if k == '3' as u32 { handle_button(&win, &mut st, 2, own_id, sys_port); redraw = true; }
                    else if k == '4' as u32 { handle_button(&win, &mut st, 3, own_id, sys_port); redraw = true; }
                    else if k == ' ' as u32 { handle_button(&win, &mut st, 3, own_id, sys_port); redraw = true; }
                    else if k == 'c' as u32 || k == 'C' as u32 { handle_button(&win, &mut st, 4, own_id, sys_port); redraw = true; }
                    else if k == 's' as u32 || k == 'S' as u32 || k == wm::KEY_ENTER { handle_button(&win, &mut st, 5, own_id, sys_port); redraw = true; }
                }
                wm::Ev::Mouse(m) => {
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT {
                        if st.show_windows {
                            let px = ui::px(12);
                            let py = ui::px(84);
                            let pw = ui::cw() - ui::px(24);
                            let ry = py + ui::px(40);
                            let mut hit = None;
                            for i in 0..st.win_count {
                                let r = (px + 8, ry + i as i16 * ui::px(26), pw - 16, ui::px(24));
                                if ui::inside(r, m.x, m.y) {
                                    hit = Some(i);
                                    break;
                                }
                            }
                            if let Some(i) = hit {
                                st.show_windows = false;
                                let target = st.wins[i].id;
                                st.target = target;
                                if capture_window(&win, &mut st, target) {
                                    st.set_note("已截取窗口；拖动窗口后可刷新列表");
                                }
                            } else if !ui::inside((px, py, pw, ui::px(40 + 26 * st.win_count.max(1) as i16 + 16)), m.x, m.y) {
                                st.show_windows = false;
                            }
                            redraw = true;
                            continue;
                        }
                        if let Some(b) = button_at(m.x, m.y) {
                            handle_button(&win, &mut st, b, own_id, sys_port);
                            redraw = true;
                            continue;
                        }
                        if st.selecting && st.active == Active::Cap {
                            let (ax, ay, aw, ah) = preview_area();
                            if m.x >= ax && m.y >= ay && m.x < ax + aw && m.y < ay + ah {
                                let fit = preview_fit(st.cap_w, st.cap_h);
                                let (ix, iy) = screenshot_core::map_preview_point(
                                    m.x, m.y, fit, st.cap_w as i32, st.cap_h as i32);
                                st.drag_start = Some((ix, iy));
                                st.sel = Some((ix, iy, 0, 0));
                                redraw = true;
                            }
                        }
                    } else if m.kind == wm::MOUSE_MOVE && st.selecting && st.active == Active::Cap {
                        if let Some((sx, sy)) = st.drag_start {
                            let fit = preview_fit(st.cap_w, st.cap_h);
                            let (ix, iy) = screenshot_core::map_preview_point(
                                m.x, m.y, fit, st.cap_w as i32, st.cap_h as i32);
                            let (rx, ry, rw, rh) = screenshot_core::selection_rect(
                                sx, sy, ix, iy, st.cap_w as i32, st.cap_h as i32);
                            st.sel = Some((rx, ry, rw, rh));
                            redraw = true;
                        }
                    } else if m.kind == wm::MOUSE_UP && st.selecting && st.active == Active::Cap {
                        if st.drag_start.is_some() {
                            st.drag_start = None;
                            st.selecting = false;
                            if let Some((_, _, rw, rh)) = st.sel {
                                if rw > 0 && rh > 0 {
                                    let mut b = ui::Buf::new();
                                    b.s("已选区 ").num(rw as u32).s("x").num(rh as u32).s("，可复制或保存");
                                    let t = b.str().as_bytes();
                                    let n = t.len().min(st.note.len());
                                    st.note[..n].copy_from_slice(&t[..n]);
                                    st.note_len = n;
                                } else {
                                    st.set_note("选区为空，重新点击「矩形选区」选择");
                                }
                            }
                            redraw = true;
                        }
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
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
