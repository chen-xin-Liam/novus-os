#![no_std]
#![no_main]

use novus_apps::{fs, ipc, launch, openwith, sys, ui, wm};

/* A phone camera writes 2-5 MiB for a 12 MP frame (a quality-92 frame with
 * real detail lands at ~5 MB), so the input bank holds 8 MiB; the 2 MiB
 * scratch covers every decoder and the 512x320 pixel surface fits beside it
 * in one 10 MiB video-memory object. */
const INPUT_CAP: usize = 8 * 1024 * 1024;
const WORK_CAP: usize = 2 * 1024 * 1024;
const PIXEL_CAP: usize = 512 * 320;
const INPUT_VA: u64 = 0x1000_0000; /* input + scratch: 0x1000_0000-0x10A0_0000 */
const PIXEL_VA: u64 = 0x1200_0000; /* first free page after that span */
const IMAGE_TOP: i32 = 44;
/* How often an idle window looks for a file handed to it by the file manager:
 * 25 ticks of the 1-tick sleep above, so a swap lands well under a second
 * after the double-click without stat-ing the file system every tick. */
const SLOT_POLL_TICKS: u32 = 25;

extern "C" {
    fn imgview_media_info(file: *const u8, len: u32, frames: *mut u32,
                          delay_ms: *mut u32, width: *mut u32, height: *mut u32,
                          kind: *mut u32, fmt: *mut u32) -> i32;
    fn imgview_media_decode_at(file: *const u8, len: u32, frame: u32,
                               work: *mut u8, work_size: u32,
                               pixels: *mut u32, pixel_cap: u32,
                               dims: *mut u32, delay_ms: *mut u32) -> i32;
}

const KIND_ANIM: u32 = 1;
const KIND_VIDEO: u32 = 2;

struct Media {
    len: u32,
    frames: u32,
    frame: u32,
    delay_ms: u32,
    width: u32,
    height: u32,
    kind: u32,
    fmt: u32,
    playing: bool,
    wait: u32,
    dims: [u32; 2],
}

fn buffer(size: usize, va: u64) -> Option<u32> {
    let handle = sys::vmem_alloc(size as u32, 0);
    if handle == 0 || sys::vmem_map(handle, va, sys::VM_PROT_USER | sys::VM_PROT_WRITE) < 0 {
        return None;
    }
    Some(handle)
}

fn read_media(path: &str, dst: &mut [u8]) -> Result<usize, &'static str> {
    let stat = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE)
        .ok_or("Cannot open file")?;
    if stat.size == 0 || stat.size > dst.len() as u64 {
        return Err("File must be between 1 byte and 8 MiB");
    }
    let fd = fs::open(path, false).ok_or("Cannot open file")?;
    let result = (|| {
        let mut n = 0;
        let size = stat.size as usize;
        while n < size {
            let end = (n + 4096).min(size);
            let got = fs::read(fd, &mut dst[n..end]);
            if got <= 0 {
                return Err("Cannot read file");
            }
            n += got as usize;
        }
        Ok(n)
    })();
    fs::close(fd);
    result
}

fn delay_ticks(delay_ms: u32) -> u32 {
    let t = (delay_ms + 9) / 10;
    if t < 1 { 1 } else if t > 600 { 600 } else { t }
}

fn render(win: &wm::Win, handle: u32, m: &mut Media) -> Result<(), &'static str> {
    let mut dims = [0u32; 2];
    let mut delay = 0u32;
    let rc = unsafe {
        let input = core::slice::from_raw_parts_mut(INPUT_VA as *mut u8, INPUT_CAP);
        imgview_media_decode_at(input.as_ptr(), m.len, m.frame,
                                (INPUT_VA as usize + INPUT_CAP) as *mut u8,
                                WORK_CAP as u32, PIXEL_VA as *mut u32,
                                PIXEL_CAP as u32, dims.as_mut_ptr(), &mut delay)
    };
    if rc != 0 {
        return Err("Cannot decode this file within the media limits");
    }
    if dims != m.dims {
        if !win.surface_fit(handle, IMAGE_TOP, dims[0], dims[1]) {
            return Err("Cannot display media surface");
        }
        m.dims = dims;
    }
    if delay != 0 {
        m.delay_ms = delay;
    }
    Ok(())
}

fn open_media(path: &str, win: &wm::Win, handle: u32) -> Result<Media, &'static str> {
    if !path.starts_with('/') {
        return Err("Enter an absolute image or video path");
    }
    let mut frames = 0u32;
    let mut delay = 0u32;
    let mut width = 0u32;
    let mut height = 0u32;
    let mut kind = 0u32;
    let mut fmt = 0u32;
    let mut m = Media {
        len: 0, frames: 1, frame: 0, delay_ms: 100, width: 0, height: 0,
        kind: 0, fmt: 0, playing: false, wait: 1, dims: [0, 0],
    };
    unsafe {
        let input = core::slice::from_raw_parts_mut(INPUT_VA as *mut u8, INPUT_CAP);
        m.len = read_media(path, input)? as u32;
        if imgview_media_info(input.as_ptr(), m.len, &mut frames, &mut delay,
                              &mut width, &mut height, &mut kind, &mut fmt) != 0 {
            return Err("Cannot decode this image/video format");
        }
    }
    m.frames = if frames == 0 { 1 } else { frames };
    m.delay_ms = if delay == 0 { 100 } else { delay };
    m.width = width;
    m.height = height;
    m.kind = kind;
    m.fmt = fmt;
    m.playing = m.frames > 1 && (kind == KIND_ANIM || kind == KIND_VIDEO);
    m.wait = delay_ticks(m.delay_ms);
    render(win, handle, &mut m)?;
    Ok(m)
}

fn format_name(fmt: u32) -> &'static str {
    match fmt {
        1 => "JPEG",
        2 => "GIF",
        3 => "PNG",
        4 => "BMP",
        5 => "PNM",
        6 => "TGA",
        7 => "QOI",
        8 => "AVI/MJPEG",
        9 => "MJPEG",
        10 => "ICO",
        _ => "IMAGE",
    }
}

struct Line {
    buf: [u8; 160],
    n: usize,
}

impl Line {
    fn new() -> Self { Line { buf: [0; 160], n: 0 } }
    fn s(&mut self, text: &str) {
        for &b in text.as_bytes() {
            if self.n < self.buf.len() { self.buf[self.n] = b; self.n += 1; }
        }
    }
    fn u(&mut self, mut v: u32) {
        let mut tmp = [0u8; 10];
        let mut k = 0usize;
        if v == 0 { self.s("0"); return; }
        while v > 0 && k < tmp.len() { tmp[k] = b'0' + (v % 10) as u8; v /= 10; k += 1; }
        while k > 0 { k -= 1; if self.n < self.buf.len() { self.buf[self.n] = tmp[k]; self.n += 1; } }
    }
}

fn status_text(m: &Media) -> ([u8; 160], usize) {
    let mut l = Line::new();
    l.s(format_name(m.fmt));
    if m.frames > 1 {
        l.s("  ");
        l.u(m.frame + 1);
        l.s("/");
        l.u(m.frames);
        l.s("  ");
        l.u(m.delay_ms);
        l.s("ms  ");
        if m.playing { l.s("PLAY"); } else { l.s("PAUSED"); }
        l.s("  Space:play  Left/Right:step");
    } else {
        l.s("  ");
        l.u(m.width);
        l.s("x");
        l.u(m.height);
        l.s("  Enter:open  Backspace:erase");
    }
    (l.buf, l.n)
}

fn draw(win: &mut wm::Win, path: &[u8], error: Option<&'static str>, media: Option<&Media>) {
    win.clear();
    let label = core::str::from_utf8(path).unwrap_or("");
    let mut start = label.len().saturating_sub(48);
    while !label.is_char_boundary(start) { start += 1; }
    win.text(8, 6, ui::text(), if path.is_empty() {
        "Absolute image/video path, then Enter"
    } else { &label[start..] });
    if let Some(m) = media {
        let (buf, n) = status_text(m);
        let s = core::str::from_utf8(&buf[..n]).unwrap_or("");
        if error.is_none() {
            win.text(8, 24, ui::dim(), s);
        }
    }
    if let Some(message) = error {
        if media.is_some() {
            win.fill(0, IMAGE_TOP as i16, i16::MAX, i16::MAX, ui::bg());
        }
        win.text(8, IMAGE_TOP as i16 + 4, ui::text(), message);
    }
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    let Some(port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(mut win) = wm::Win::create(port, 180, 120, 512, 364 + wm::FRAME_H, "Media Player")
        else { sys::exit(1) };

    let handle = buffer(INPUT_CAP + WORK_CAP, INPUT_VA)
        .and_then(|_| buffer(PIXEL_CAP * 4, PIXEL_VA));
    let mut path = [0u8; 254];
    let mut len = 0usize;
    let mut slot = [0u8; 254];
    let mut error: Option<&'static str> =
        if handle.is_none() { Some("Media memory unavailable") } else { None };
    let mut media: Option<Media> = None;
    /* A launcher (fileman) may already have left a path for us. */
    if let Some(n) = launch::take(openwith::VIEWER, &mut slot) {
        path[..n].copy_from_slice(&slot[..n]);
        len = n;
        if let Some(handle) = handle {
            let target = core::str::from_utf8(&path[..len]).unwrap_or("");
            match open_media(target, &win, handle) {
                Ok(m) => { media = Some(m); error = None; }
                Err(e) => { error = Some(e); }
            }
        }
    }
    let mut idle = 0u32;
    draw(&mut win, &path[..len], error, media.as_ref());
    loop {
        let mut key_events = false;
        let mut swap_path = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => { win.destroy(); sys::exit(0); }
                wm::Ev::Key(key, _) => {
                    key_events = true;
                    match key {
                        wm::KEY_ENTER => {
                            if let Some(handle) = handle {
                                let target = core::str::from_utf8(&path[..len]).unwrap_or("");
                                match open_media(target, &win, handle) {
                                    Ok(m) => { media = Some(m); error = None; }
                                    Err(e) => { error = Some(e); }
                                }
                            }
                        }
                        wm::KEY_BACK => {
                            if len > 0 {
                                len -= 1;
                                while len > 0 && path[len] & 0xc0 == 0x80 { len -= 1; }
                            }
                        }
                        wm::KEY_LEFT | wm::KEY_RIGHT | wm::KEY_HOME | wm::KEY_END
                            if media.is_some() => {
                            if let Some(handle) = handle {
                                if let Some(m) = media.as_mut() {
                                    if m.frames > 1 {
                                        m.playing = false;
                                        match key {
                                            wm::KEY_LEFT => {
                                                m.frame = if m.frame == 0 { m.frames - 1 } else { m.frame - 1 };
                                            }
                                            wm::KEY_RIGHT => {
                                                m.frame = (m.frame + 1) % m.frames;
                                            }
                                            wm::KEY_HOME => m.frame = 0,
                                            _ => m.frame = m.frames - 1,
                                        }
                                        match render(&win, handle, m) {
                                            Ok(()) => {
                                                m.wait = delay_ticks(m.delay_ms);
                                                error = None;
                                            }
                                            Err(e) => { m.playing = false; error = Some(e); }
                                        }
                                    }
                                }
                            }
                        }
                        0x20 if media.as_ref().map_or(false, |m| m.frames > 1) => {
                            if let Some(m) = media.as_mut() {
                                m.playing = !m.playing;
                                if m.playing { m.wait = delay_ticks(m.delay_ms); }
                            }
                        }
                        value => {
                            if let Some(ch) = char::from_u32(value).filter(|ch| !ch.is_control()) {
                                let mut bytes = [0u8; 4];
                                let encoded = ch.encode_utf8(&mut bytes).as_bytes();
                                if len + encoded.len() <= path.len() {
                                    path[len..len + encoded.len()].copy_from_slice(encoded);
                                    len += encoded.len();
                                }
                            }
                        }
                    }
                }
                _ => {}
            }
        }
        idle += 1;
        if idle >= SLOT_POLL_TICKS {
            idle = 0;
            if let Some(n) = launch::take(openwith::VIEWER, &mut slot) {
                path[..n].copy_from_slice(&slot[..n]);
                len = n;
                swap_path = true;
                wake_window(&win);
                if let Some(handle) = handle {
                    let target = core::str::from_utf8(&path[..len]).unwrap_or("");
                    match open_media(target, &win, handle) {
                        Ok(m) => { media = Some(m); error = None; }
                        Err(e) => { error = Some(e); }
                    }
                }
            }
        }
        let mut frame_advanced = false;
        if let Some(handle) = handle {
            if let Some(m) = media.as_mut() {
                if m.playing && m.frames > 1 {
                    if m.wait > 0 { m.wait -= 1; }
                    if m.wait == 0 {
                        m.frame = (m.frame + 1) % m.frames;
                        match render(&win, handle, m) {
                            Ok(()) => {
                                m.wait = delay_ticks(m.delay_ms);
                                frame_advanced = true;
                            }
                            Err(e) => { m.playing = false; error = Some(e); }
                        }
                    }
                }
            }
        }
        if key_events || swap_path || frame_advanced {
            draw(&mut win, &path[..len], error, media.as_ref());
        }
        sys::sleep_ticks(1);
    }
}

fn wake_window(win: &wm::Win) {
    /* The launcher that handed the path is the window under the pointer, so it
     * was just raised by the click that chose the file. Swapping the media
     * without raising this window left the new picture behind the file manager. */
    win.raise();
}
