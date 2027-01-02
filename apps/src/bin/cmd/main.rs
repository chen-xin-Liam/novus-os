//! Novus OS - 命令行终端（cmd）。
//!
//! 复用 novus_apps::shell 的完整 shell 引擎（内建命令、管道、别名、
//! 历史都在），只是渲染层换成最朴素的行环：128 行 x 96 字节的静态
//! 回滚缓冲。与 nsh 的差别：nsh 是桌面 shell（带任务栏集成与更多
//! 键位），cmd 是一个干净的终端窗口。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, shell, sys, ui, wm};

const CW: i16 = 640;
const CH: i16 = 430;

const RING_MAX: usize = 128;
const LINE_MAX: usize = 96;
const INPUT_MAX: usize = 120;

const OUT_X: i16 = 8;
const OUT_Y: i16 = 8;
const OUT_W: i16 = CW - 16;
const LINE_H: i16 = 15;
const VISIBLE: usize = ((CH - 40) / LINE_H) as usize;

/* 行环：head 起始行，count 有效行。 */
struct Ring {
    lines: [[u8; LINE_MAX]; RING_MAX],
    lens: [usize; RING_MAX],
    head: usize,
    count: usize,
    cur: usize, /* 正在组装的行 */
    curn: usize,
}

impl Ring {
    fn new() -> Ring {
        Ring { lines: [[0; LINE_MAX]; RING_MAX], lens: [0; RING_MAX],
               head: 0, count: 0, cur: 0, curn: 0 }
    }

    fn finish_line(&mut self) {
        let idx = self.cur;
        self.lens[idx] = self.curn;
        self.curn = 0;
        self.cur = (self.cur + 1) % RING_MAX;
        if self.count < RING_MAX {
            self.count += 1;
        } else {
            self.head = (self.head + 1) % RING_MAX;
        }
        self.lines[self.cur] = [0; LINE_MAX];
        self.lens[self.cur] = 0;
    }

    fn write(&mut self, data: &[u8]) {
        for &b in data {
            if b == b'\n' {
                self.finish_line();
            } else if b == b'\r' {
                /* 忽略。 */
            } else {
                if self.curn >= LINE_MAX - 1 {
                    self.finish_line();
                }
                self.lines[self.cur][self.curn] = b;
                self.curn += 1;
            }
        }
    }

    fn line(&self, i: usize) -> &[u8] {
        let idx = (self.head + i) % RING_MAX;
        let n = if idx == self.cur { self.curn } else { self.lens[idx] };
        &self.lines[idx][..n.min(LINE_MAX)]
    }
}

struct OutSink<'a> {
    ring: &'a mut Ring,
}

impl<'a> shell::Sink for OutSink<'a> {
    fn write(&mut self, data: &[u8]) {
        self.ring.write(data);
    }
}

fn draw(win: &mut wm::Win, ring: &Ring, input: &[u8], cursor: usize,
        scroll: usize, accent: u32, busy: bool) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), 0x101418);
    /* 回滚区。 */
    let total = ring.count + 1; /* +1 是正在组装的行 */
    let mut start = scroll.min(total.saturating_sub(VISIBLE));
    let mut y = OUT_Y;
    let shown_lines = VISIBLE - 1; /* 底行留给输入 */
    let mut row = 0;
    while row < shown_lines {
        let li = start + row;
        if li >= total {
            break;
        }
        let text = if li < ring.count {
            let lb = ring.line(li);
            let s = sanitize(lb);
            s
        } else {
            /* 正在组装的行。 */
            let s = sanitize(ring.line(ring.count));
            s
        };
        win.text(OUT_X, y, 0xC8D0DC, text);
        y += LINE_H;
        row += 1;
    }
    let _ = start;
    /* 输入行。 */
    let iy = OUT_Y + ((VISIBLE as i16 - 1) * LINE_H);
    let prompt = core::str::from_utf8(&[b'>', b' ']).unwrap_or("> ");
    win.text(OUT_X, iy, accent, prompt);
    let mut ib = [0u8; INPUT_MAX + 1];
    let mut n = 0;
    for &c in &input[..cursor] {
        if n + 1 < ib.len() { ib[n] = c; n += 1; }
    }
    if n + 1 < ib.len() { ib[n] = b'_'; n += 1; }
    for &c in &input[cursor..] {
        if n + 1 < ib.len() { ib[n] = c; n += 1; }
    }
    let is = core::str::from_utf8(&ib[..n]).unwrap_or("");
    win.text(OUT_X + 18, iy, if busy { 0x808890 } else { 0xE8EEF8 }, is);
    win.invalidate();
}

fn sanitize(bytes: &[u8]) -> &str {
    /* 回滚行按字节切分可能截断多字节 UTF-8 序列：取最长合法前缀。 */
    let mut end = bytes.len();
    while end > 0 {
        if let Ok(s) = core::str::from_utf8(&bytes[..end]) {
            return s;
        }
        end -= 1;
    }
    ""
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] cmd up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("命令行终端", "Command Prompt"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let accent = ui::accent();

    let mut sh = shell::Shell::new(sys_port);
    let mut ring = Ring::new();
    ring.write(b"Novus OS cmd - type 'help'.\n");
    let mut input = [0u8; INPUT_MAX];
    let mut ilen = 0usize;
    let mut cursor = 0usize;
    let mut hist_idx = sh.history_len();
    let mut scroll = 0usize;
    draw(&mut win, &ring, &input[..ilen], cursor, scroll, accent, false);

    loop {
        let mut redraw = false;
        let mut quit = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL => {
                    let total = ring.count + 1;
                    if m.wheel > 0 {
                        /* Positive is away from the user: scroll back. */
                        scroll = scroll.saturating_sub(1);
                    } else if m.wheel < 0 {
                        scroll = (scroll + 1).min(total.saturating_sub(VISIBLE));
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, mods) => {
                    if k == wm::KEY_ESC {
                        quit = true;
                        break;
                    }
                    match k {
                        wm::KEY_ENTER => {
                            /* 回显命令行，然后交给 shell 引擎执行。 */
                            let mut echo = [0u8; INPUT_MAX + 2];
                            let mut n = 0;
                            echo[n] = b'>'; n += 1;
                            echo[n] = b' '; n += 1;
                            for &c in &input[..ilen] {
                                if n < echo.len() { echo[n] = c; n += 1; }
                            }
                            echo[n] = b'\n'; n += 1;
                            ring.write(&echo[..n]);
                            let mut sink = OutSink { ring: &mut ring };
                            let rc = sh.run_line(&input[..ilen], &mut sink);
                            drop(sink);
                            if rc != 0 {
                                let mut sb = [0u8; 24];
                                let mut sn = 0;
                                let v = rc as i32;
                                if v < 0 {
                                    sb[sn] = b'-'; sn += 1;
                                }
                                let mut mag = (if v < 0 { -(v as i64) } else { v as i64 });
                                let mut digits = [0u8; 12];
                                let mut dn = 0;
                                loop {
                                    digits[dn] = b'0' + (mag % 10) as u8;
                                    dn += 1;
                                    mag /= 10;
                                    if mag == 0 { break; }
                                }
                                for &d in digits[..dn].iter().rev() {
                                    if sn < sb.len() { sb[sn] = d; sn += 1; }
                                }
                                let mut tail = b"\n".as_slice();
                                let _ = &mut tail;
                                let line = core::str::from_utf8(&sb[..sn]).unwrap_or("");
                                /* "rc = N" 提示行。 */
                                let mut out = [0u8; 32];
                                let mut on = 0;
                                for &c in b"rc=" { out[on] = c; on += 1; }
                                for &c in line.as_bytes() {
                                    if on < out.len() - 1 { out[on] = c; on += 1; }
                                }
                                out[on] = b'\n'; on += 1;
                                ring.write(&out[..on]);
                            }
                            ilen = 0;
                            cursor = 0;
                            hist_idx = sh.history_len();
                            scroll = 0;
                            redraw = true;
                        }
                        wm::KEY_BACK => {
                            if cursor > 0 {
                                let mut start = cursor - 1;
                                while start > 0 && input[start] & 0xC0 == 0x80 {
                                    start -= 1;
                                }
                                let n = cursor - start;
                                for i in cursor..ilen {
                                    input[i - n] = input[i];
                                }
                                cursor = start;
                                ilen -= n;
                            }
                            redraw = true;
                        }
                        wm::KEY_LEFT => {
                            if cursor > 0 {
                                cursor -= 1;
                                while cursor > 0 && input[cursor] & 0xC0 == 0x80 {
                                    cursor -= 1;
                                }
                            }
                            redraw = true;
                        }
                        wm::KEY_RIGHT => {
                            if cursor < ilen {
                                cursor += 1;
                                while cursor < ilen && input[cursor] & 0xC0 == 0x80 {
                                    cursor += 1;
                                }
                            }
                            redraw = true;
                        }
                        wm::KEY_UP => {
                            if hist_idx > 0 {
                                hist_idx -= 1;
                                if let Some(h) = sh.history(hist_idx) {
                                    let n = h.len().min(INPUT_MAX);
                                    input[..n].copy_from_slice(&h[..n]);
                                    ilen = n;
                                    cursor = n;
                                }
                            }
                            redraw = true;
                        }
                        wm::KEY_DOWN => {
                            if hist_idx + 1 < sh.history_len() {
                                hist_idx += 1;
                                if let Some(h) = sh.history(hist_idx) {
                                    let n = h.len().min(INPUT_MAX);
                                    input[..n].copy_from_slice(&h[..n]);
                                    ilen = n;
                                    cursor = n;
                                }
                            } else {
                                hist_idx = sh.history_len();
                                ilen = 0;
                                cursor = 0;
                            }
                            redraw = true;
                        }
                        c if (mods & 0x02) == 0
                            && (0x20..=0x10FFFF).contains(&c)
                            && c != 0x7F =>
                        {
                            if let Some(ch) = core::char::from_u32(c) {
                                let mut enc = [0u8; 4];
                                let bytes = ch.encode_utf8(&mut enc).as_bytes();
                                let n = bytes.len();
                                if ilen + n < INPUT_MAX {
                                    for i in (cursor..ilen).rev() {
                                        input[i + n] = input[i];
                                    }
                                    input[cursor..cursor + n].copy_from_slice(bytes);
                                    cursor += n;
                                    ilen += n;
                                }
                            }
                            redraw = true;
                        }
                        _ => {}
                    }
                }
                _ => {}
            }
        }
        if quit {
            win.destroy();
            sys::exit(0);
        }
        if redraw {
            draw(&mut win, &ring, &input[..ilen], cursor, scroll, accent, false);
        }
        sys::sleep_ticks(1);
    }
}
