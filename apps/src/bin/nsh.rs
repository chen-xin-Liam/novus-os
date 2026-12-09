//! `nsh` terminal: a small text-grid window driving the shell engine.
//!
//! The window is a dark, monospaced panel - deliberately unlike the Fluent
//! card UI of the rest of the desktop - so it reads as a real terminal. Input
//! is line-buffered with a few editing keys and a history ring; output and the
//! prompt are rendered through the shell's [`Sink`] into a scrollback ring,
//! then painted as wrapped text runs each frame.

#![no_std]
#![no_main]

use novus_apps::{ipc, shell, sinfo, sys, ui, wm};

// A row is 864 px wide (144 ASCII cells) and 16 px tall, which is exactly
// the Unicode cell height: ASCII keeps its 6x9 face, Chinese and other
// 8/16 px glyphs fit without overlap. Wrapping and the caret use painted
// width, not byte or character counts. The grid itself follows the window:
// the terminal takes a share of the screen and fits as many cells as that
// allows, up to the authored maximum.
const COLS_MAX: usize = 144;
const ROWS_MAX: usize = 26;
const LEFT: i16 = 6;
const TOP: i16 = 6;

/// Columns that fit the current window width.
fn cols() -> i16 {
    let room = (ui::cw() - LEFT * 2) / 6;
    if room < 20 {
        20
    } else if room > COLS_MAX as i16 {
        COLS_MAX as i16
    } else {
        room
    }
}

/// The text area width in pixels.
fn text_px() -> i16 {
    cols() * 6
}

/// Rows that fit the current window height.
fn rows() -> i16 {
    let room = (ui::ch() - TOP * 2) / 16;
    if room < 6 {
        6
    } else if room > ROWS_MAX as i16 {
        ROWS_MAX as i16
    } else {
        room
    }
}

const BG: u32 = 0x0E1117;
const FG: u32 = 0xD4D4D4;
const DIM: u32 = 0x7A8290;

const KEY_ENTER: u32 = wm::KEY_ENTER;
const KEY_BACK: u32 = wm::KEY_BACK;
const KEY_TAB: u32 = wm::KEY_TAB;
const KEY_LEFT: u32 = wm::KEY_LEFT;
const KEY_RIGHT: u32 = wm::KEY_RIGHT;
const KEY_UP: u32 = wm::KEY_UP;
const KEY_DOWN: u32 = wm::KEY_DOWN;
const KEY_HOME: u32 = wm::KEY_HOME;
const KEY_END: u32 = wm::KEY_END;
const KEY_DELETE: u32 = wm::KEY_DELETE;
const KEY_ESC: u32 = wm::KEY_ESC;
const MOD_CTRL: u8 = 0x02;

const LINE_MAX: usize = 320;
const SCROLL_CAP: usize = 512;
const INPUT_MAX: usize = 192;

fn utf8_len(b: u8) -> usize {
    if b < 0x80 {
        1
    } else if (b & 0xE0) == 0xC0 {
        2
    } else if (b & 0xF0) == 0xE0 {
        3
    } else if (b & 0xF8) == 0xF0 {
        4
    } else {
        1 /* stray continuation or invalid lead: consume one byte */
    }
}

/// Byte offset just past the codepoint at `i`, never inside a sequence.
fn next_char(text: &[u8], i: usize) -> usize {
    if i >= text.len() {
        return text.len();
    }
    let end = (i + utf8_len(text[i])).min(text.len());
    if core::str::from_utf8(&text[i..end]).is_ok() {
        end
    } else {
        i + 1
    }
}

/// Byte offset of the codepoint that ends just before `i`.
fn prev_char(text: &[u8], i: usize) -> usize {
    if i == 0 {
        return 0;
    }
    let mut p = i - 1;
    while p > 0 && (text[p] & 0xC0) == 0x80 {
        p -= 1;
    }
    if core::str::from_utf8(&text[p..i]).is_ok() {
        p
    } else {
        i - 1
    }
}

fn char_of(text: &[u8], i: usize) -> char {
    let end = next_char(text, i);
    core::str::from_utf8(&text[i..end])
        .ok()
        .and_then(|s| s.chars().next())
        .unwrap_or('\u{FFFD}')
}

/// End of the row that starts at `start`: the last codepoint boundary whose
/// painted width still fits in text_px().
fn row_end(text: &[u8], start: usize) -> usize {
    let mut i = start;
    let mut w = 0i16;
    while i < text.len() {
        let a = ui::char_adv(char_of(text, i));
        if w + a > text_px() && w > 0 {
            break;
        }
        w += a;
        i = next_char(text, i);
    }
    i
}

fn vis_rows(text: &[u8]) -> usize {
    let mut i = 0;
    let mut rows = 1;
    while i < text.len() {
        let e = row_end(text, i);
        i = if e == i { i + 1 } else { e };
        if i < text.len() {
            rows += 1;
        }
    }
    rows
}

/// Drop trailing bytes that would split a codepoint.
fn truncate_utf8(text: &[u8], max: usize) -> usize {
    let mut n = text.len().min(max);
    while n > 0 && n < text.len() && (text[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    n
}

/// Append a byte to the scrollback, splitting on `'\n'`.
struct Scroll {
    buf: [[u8; LINE_MAX]; SCROLL_CAP],
    len: [usize; SCROLL_CAP],
    head: usize,
    count: usize,
    cur: [u8; LINE_MAX],
    cur_len: usize,
}

impl Scroll {
    fn new() -> Scroll {
        Scroll {
            buf: [[0u8; LINE_MAX]; SCROLL_CAP],
            len: [0usize; SCROLL_CAP],
            head: 0,
            count: 0,
            cur: [0u8; LINE_MAX],
            cur_len: 0,
        }
    }

    fn push_byte(&mut self, b: u8) {
        if b == b'\n' {
            self.commit();
            return;
        }
        /* Wrap before a line fills up, and only at a codepoint start, so a
         * long UTF-8 sequence is never split across two scrollback rows. */
        if self.cur_len + 4 > LINE_MAX && (b & 0xC0) != 0x80 {
            self.commit();
        }
        if self.cur_len < LINE_MAX {
            self.cur[self.cur_len] = b;
            self.cur_len += 1;
        }
    }

    fn commit(&mut self) {
        let idx = self.head;
        self.buf[idx][..self.cur_len].copy_from_slice(&self.cur[..self.cur_len]);
        self.len[idx] = self.cur_len;
        self.head = (idx + 1) % SCROLL_CAP;
        if self.count < SCROLL_CAP {
            self.count += 1;
        }
        self.cur_len = 0;
        for b in self.cur.iter_mut() {
            *b = 0;
        }
    }

    fn flush_pending(&mut self) {
        if self.cur_len > 0 {
            self.commit();
        }
    }

    fn clear(&mut self) {
        self.head = 0;
        self.count = 0;
        self.cur_len = 0;
    }
}

/// The terminal's [`shell::Sink`]: writes into the scrollback ring.
struct TermSink<'a> {
    scroll: &'a mut Scroll,
}

impl<'a> shell::Sink for TermSink<'a> {
    fn write(&mut self, data: &[u8]) {
        for &b in data.iter() {
            self.scroll.push_byte(b);
        }
    }
    fn clear_screen(&mut self) {
        self.scroll.clear();
    }
}

/// Paints text runs across visual rows, tracking colour changes and wrapping.
struct Drawer<'a> {
    win: &'a mut wm::Win,
    y: i16,
    x: i16,
    run_x: i16,
    run: [u8; 320],
    run_len: usize,
    run_color: u32,
}

impl<'a> Drawer<'a> {
    fn flush(&mut self) {
        if self.run_len > 0 {
            let s = core::str::from_utf8(&self.run[..self.run_len]).unwrap_or("");
            self.win.text(self.run_x, self.y, self.run_color, s);
            self.run_len = 0;
        }
    }

    fn newline(&mut self) {
        self.flush();
        self.y += 16;
        self.x = LEFT;
    }

    fn push(&mut self, text: &[u8], color: u32) {
        let mut i = 0;
        while i < text.len() {
            let end = next_char(text, i);
            let a = ui::char_adv(char_of(text, i));

            if self.x + a > LEFT + text_px() {
                self.newline();
            }
            if self.run_len > 0 && color != self.run_color {
                self.flush();
            }
            if self.run_len == 0 {
                self.run_x = self.x;
            }
            let mut k = i;
            while k < end && self.run_len < self.run.len() {
                self.run[self.run_len] = text[k];
                self.run_len += 1;
                k += 1;
            }
            self.run_color = color;
            self.x += a;
            i = end;
        }
    }
}

fn render_line(win: &mut wm::Win, text: &[u8], color: u32, skip: &mut usize, y: &mut i16) {
    let rows = vis_rows(text);
    let mut pos = 0usize;

    for _ in 0..rows {
        let end = if pos < text.len() {
            row_end(text, pos)
        } else {
            pos
        };
        if *skip > 0 {
            *skip -= 1;
        } else {
            if end > pos {
                if let Ok(slice) = core::str::from_utf8(&text[pos..end]) {
                    win.text(LEFT, *y, color, slice);
                }
            }
            *y += 16;
        }
        pos = if end == pos { pos + 1 } else { end };
    }
}

fn build_prompt(shell: &shell::Shell, buf: &mut [u8]) -> usize {
    let mut n = 0;
    for &b in b"user@novus:" {
        if n + 1 < buf.len() {
            buf[n] = b;
            n += 1;
        }
    }
    let cwd = truncate_utf8(&shell.cwd[..shell.cwd_len], buf.len() - n - 1);
    for &b in &shell.cwd[..cwd] {
        if n + 1 < buf.len() {
            buf[n] = b;
            n += 1;
        }
    }
    for &b in b"$ " {
        if n + 1 < buf.len() {
            buf[n] = b;
            n += 1;
        }
    }
    n
}

fn render(win: &mut wm::Win, shell: &shell::Shell, scroll: &Scroll, input: &[u8], ilen: usize, cursor: usize) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), BG);

    let mut y = TOP;
    // The prompt and the edit buffer wrap together, measured in pixels.
    let mut input_rows = {
        let mut line = [0u8; 384];
        let mut ln = build_prompt(shell, &mut line);
        for k in 0..ilen {
            if ln + 1 < line.len() {
                line[ln] = input[k];
                ln += 1;
            }
        }
        vis_rows(&line[..ln])
    };
    if input_rows == 0 {
        input_rows = 1;
    }
    let avail = if rows() > input_rows as i16 {
        (rows() - input_rows as i16) as usize
    } else {
        0
    };

    let mut t = 0usize;
    for i in 0..scroll.count {
        let li = (scroll.head + SCROLL_CAP - scroll.count + i) % SCROLL_CAP;
        t += vis_rows(&scroll.buf[li][..scroll.len[li]]);
    }
    let mut skip = if t > avail { t - avail } else { 0 };

    for i in 0..scroll.count {
        let li = (scroll.head + SCROLL_CAP - scroll.count + i) % SCROLL_CAP;
        render_line(win, &scroll.buf[li][..scroll.len[li]], FG, &mut skip, &mut y);
    }

    // Input line, coloured, with the caret drawn inline at the edit position.
    let accent = ui::accent();
    let mut drawer = Drawer {
        win,
        y,
        x: LEFT,
        run_x: LEFT,
        run: [0u8; 320],
        run_len: 0,
        run_color: FG,
    };
    drawer.push(b"user@novus:", accent);
    drawer.push(&shell.cwd[..shell.cwd_len], DIM);
    drawer.push(b"$ ", accent);
    let before = &input[..cursor];
    let after = &input[cursor..ilen];
    drawer.push(before, FG);
    let caret_x = drawer.x;
    let caret_y = drawer.y;
    drawer.push(after, FG);
    drawer.flush();
    /* One cell wide in the active face, not a fixed 7 px from the bitmap
     * font: the caret has to sit on the same grid as the characters. */
    let cell = ui::char_adv('M');

    drawer.win.fill(caret_x, caret_y, cell, 13, accent);
}

/// The terminal's [`shell::Sink`] for the text console: bytes go straight to
/// the on-screen framebuffer console (and are mirrored to the serial line).
/// Status keywords (error/pass/...) are highlighted with ANSI colour; the
/// kernel console parses SGR, and a serial terminal shows them too.
struct SerialSink {
    line: [u8; 1024],
    n: usize,
}

impl SerialSink {
    fn flush_line(&mut self) {
        if self.n == 0 {
            return;
        }
        let mut out = [0u8; 4096];
        let mut o = 0usize;
        let buf = &self.line[..self.n];
        let mut i = 0usize;
        while i < buf.len() {
            let seg = i;
            while i < buf.len() && !is_word(buf[i]) {
                i += 1;
            }
            copy_to(&mut out, &mut o, &buf[seg..i]);
            if i >= buf.len() {
                break;
            }
            let w0 = i;
            while i < buf.len() && is_word(buf[i]) {
                i += 1;
            }
            let word = &buf[w0..i];
            match color_for(word) {
                Some(code) => {
                    copy_to(&mut out, &mut o, b"\x1b[");
                    copy_to(&mut out, &mut o, code);
                    copy_to(&mut out, &mut o, b"m");
                    copy_to(&mut out, &mut o, word);
                    copy_to(&mut out, &mut o, b"\x1b[0m");
                }
                None => copy_to(&mut out, &mut o, word),
            }
        }
        if o > 0 {
            sys::console_write(&out[..o]);
        }
        self.n = 0;
    }
}

impl Drop for SerialSink {
    fn drop(&mut self) {
        self.flush_line();
    }
}

impl shell::Sink for SerialSink {
    fn write(&mut self, data: &[u8]) {
        for &b in data {
            if self.n < self.line.len() {
                self.line[self.n] = b;
                self.n += 1;
            }
            if b == b'\n' {
                self.flush_line();
            } else if self.n >= self.line.len() {
                self.flush_line();
            }
        }
    }
    fn clear_screen(&mut self) {
        sys::console_write(b"\x1b[2J\x1b[H");
    }
}

fn is_word(b: u8) -> bool {
    b.is_ascii_alphabetic()
}

fn color_for(word: &[u8]) -> Option<&'static [u8]> {
    let mut low = [0u8; 32];
    if word.len() == 0 || word.len() > low.len() {
        return None;
    }
    for i in 0..word.len() {
        low[i] = word[i].to_ascii_lowercase();
    }
    let w = &low[..word.len()];
    match w {
        b"pass" | b"passed" | b"ok" | b"okay" | b"success" | b"succeed" | b"true"
        | b"done" => Some(b"32"),
        b"error" | b"err" | b"fail" | b"failed" | b"failure" | b"false" | b"fatal" => {
            Some(b"31")
        }
        b"warn" | b"warning" | b"caution" => Some(b"33"),
        _ => None,
    }
}

fn copy_to(dst: &mut [u8], o: &mut usize, src: &[u8]) {
    let mut i = 0usize;
    while i < src.len() && *o < dst.len() {
        dst[*o] = src[i];
        *o += 1;
        i += 1;
    }
}

/// Number of UTF-8 characters in a run. This is what ESC[C/ESC[D/ESC[G are
/// counted in: the kernel console keeps its caret as a byte offset and steps it
/// one character at a time (`next_char`/`prev_char`), so a wide CJK character
/// counts as one step even though it is drawn two cells wide. Counting display
/// columns here instead made the caret jump past the start of the input (and
/// straight over the prompt) after editing a line that contained CJK.
fn con_chars(s: &[u8]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;
    while i < s.len() {
        let b = s[i];
        if (b & 0xC0) != 0x80 {
            n += 1;
        }
        i += 1;
    }
    n
}

fn con_prev_char(s: &[u8], mut i: usize) -> usize {
    if i == 0 {
        return 0;
    }
    i -= 1;
    while i > 0 && (s[i] & 0xC0) == 0x80 {
        i -= 1;
    }
    i
}

fn con_next_char(s: &[u8], mut i: usize) -> usize {
    if i >= s.len() {
        return s.len();
    }
    i += 1;
    while i < s.len() && (s[i] & 0xC0) == 0x80 {
        i += 1;
    }
    i
}

/// Emit `ESC[<n><final>`. The kernel console parses D (left), C (right),
/// G (absolute column) and K (erase to end of line), which is all the editor
/// below needs to move and rewrite the current row.
fn con_csi(n: usize, final_byte: u8) {
    let mut out = [0u8; 24];
    let mut o = 0usize;
    out[o] = 0x1b;
    o += 1;
    out[o] = b'[';
    o += 1;
    let mut digits = [0u8; 10];
    let mut d = 0usize;
    let mut v = n;
    loop {
        digits[d] = b'0' + (v % 10) as u8;
        d += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    while d > 0 {
        d -= 1;
        out[o] = digits[d];
        o += 1;
    }
    out[o] = final_byte;
    o += 1;
    sys::console_write(&out[..o]);
}

/// Rewrite the row from `from` to the end of the line and put the caret back at
/// `caret`. Used after any edit, so the console row and the shell buffer can
/// never disagree.
fn con_redraw_tail(input: &[u8], ilen: usize, from: usize, caret: usize) {
    if from < ilen {
        sys::console_write(&input[from..ilen]);
    }
    sys::console_write(b"\x1b[K");
    let back = con_chars(&input[caret..ilen]);
    if back > 0 {
        con_csi(back, b'D');
    }
}

fn con_remove_range(input: &mut [u8], ilen: &mut usize, from: usize, to: usize) {
    if from >= to || to > *ilen {
        return;
    }
    let n = to - from;
    let mut i = from;
    while i + n < *ilen {
        input[i] = input[i + n];
        i += 1;
    }
    *ilen -= n;
}

/// Replace the edit line with `hist`. The row is rewritten as a whole: park the
/// caret at the start of the input area (ESC[G is absolute), erase to the end of
/// the row, then write the recalled text, which leaves the caret at its end.
fn con_recall(input: &mut [u8], ilen: &mut usize, icre: &mut usize, hist: &[u8], pcols: usize) {
    con_csi(pcols + 1, b'G');
    sys::console_write(b"\x1b[K");
    let l = truncate_utf8(hist, INPUT_MAX);
    input[..l].copy_from_slice(&hist[..l]);
    *ilen = l;
    *icre = l;
    if l > 0 {
        sys::console_write(&input[..l]);
    }
}

/// Runs the shell over the text console, with no window manager. Chosen
/// automatically when the WM port is absent (e.g. the "no desktop" boot
/// option, which never initialises graphics and draws straight to the
/// framebuffer).
fn console_mode() -> ! {
    let mut shell = shell::Shell::new(0);
    let mut prompt = [0u8; 128];
    let mut input = [0u8; INPUT_MAX];
    let mut ilen = 0usize;

    sys::console_write(b"\x1b[2J\x1b[H");
    sys::console_write(b"\x1b[36mNovus OS nsh (console)\x1b[0m - type 'help'.\r\n");

    /* Caret position inside `input`, in bytes. The console used to be
     * append-only: Left/Right/Home/End did nothing and Delete erased the
     * character *before* the caret. The kernel now forwards those keys as ANSI
     * sequences and parses the cursor escapes emitted here, so editing happens
     * where the caret actually is. */
    let mut icre;
    let mut esc = 0u8; /* 0 none, 1 after ESC, 2 inside ESC[ */
    let mut esc_num = 0u32;
    /* Index into the shell history while the user walks it with Up/Down; equal
     * to history_len() means "the line being edited". */
    let mut hist_idx = shell.history_len();

    loop {
        let plen = build_prompt(&shell, &mut prompt);
        /* The kernel counts ESC[G columns in characters, and a CJK path in the
         * prompt is one character per 3 bytes, so hand it the character count
         * rather than the byte length. */
        let pcols = con_chars(&prompt[..plen]);
        sys::console_write(b"\x1b[36m");
        sys::console_write(&prompt[..plen]);
        sys::console_write(b"\x1b[0m");
        icre = 0;

        /* Read one command line, with in-line editing. */
        let mut buf = [0u8; 64];
        'line: loop {
            let n = sys::console_read(&mut buf) as usize;
            if n == 0 {
                /* B-39: no bytes this poll -- park for a tick (10 ms) so an
                 * idle shell prompt stops burning a core. */
                sys::sleep_ticks(1);
                continue;
            }
            for k in 0..n {
                let b = buf[k];
                if esc == 1 {
                    if b == b'[' {
                        esc = 2;
                        esc_num = 0;
                    } else {
                        esc = 0;
                    }
                    continue;
                }
                if esc == 2 {
                    if b.is_ascii_digit() {
                        esc_num = esc_num * 10 + (b - b'0') as u32;
                        if esc_num > 9999 {
                            esc_num = 9999;
                        }
                        continue;
                    }
                    let param = if esc_num == 0 { 1 } else { esc_num as usize };
                    esc = 0;
                    esc_num = 0;
                    match b {
                        b'D' | b'C' => {
                            let mut left = param;
                            let mut moved = 0usize;
                            while left > 0 {
                                let to = if b == b'D' {
                                    con_prev_char(&input[..ilen], icre)
                                } else {
                                    con_next_char(&input[..ilen], icre)
                                };
                                if to == icre {
                                    break;
                                }
                                icre = to;
                                moved += 1;
                                left -= 1;
                            }
                            if moved > 0 {
                                con_csi(moved, b);
                            }
                        }
                        b'H' | b'F' => {
                            let ahead = con_chars(&input[icre..ilen]);
                            if b == b'H' {
                                icre = 0;
                                con_csi(pcols + 1, b'G');
                            } else {
                                icre = ilen;
                                if ahead > 0 {
                                    con_csi(ahead, b'C');
                                }
                            }
                        }
                        /* Up/Down walk the command history, the same way they do
                         * in the graphical terminal. Before this the console
                         * dropped them: the kernel sent ESC[A/ESC[B and nothing
                         * on the other end understood it, so the recall that
                         * nsh already had was unreachable without a desktop. */
                        b'A' | b'B' => {
                            let hlen = shell.history_len();
                            if b == b'A' {
                                if hlen > 0 {
                                    if hist_idx > 0 {
                                        hist_idx -= 1;
                                    }
                                    if let Some(h) = shell.history(hist_idx) {
                                        con_recall(&mut input, &mut ilen, &mut icre, h, pcols);
                                    }
                                }
                            } else {
                                if hist_idx < hlen {
                                    hist_idx += 1;
                                }
                                if hist_idx >= hlen {
                                    /* Past the newest entry: back to a blank
                                     * line, as an editor leaves the draft. */
                                    con_recall(&mut input, &mut ilen, &mut icre, b"", pcols);
                                } else if let Some(h) = shell.history(hist_idx) {
                                    con_recall(&mut input, &mut ilen, &mut icre, h, pcols);
                                }
                            }
                        }
                        b'~' => match param {
                            3 => {
                                /* Delete: drop the character to the *right* of
                                 * the caret. */
                                if icre < ilen {
                                    let to = con_next_char(&input[..ilen], icre);
                                    con_remove_range(&mut input, &mut ilen, icre, to);
                                    con_redraw_tail(&input, ilen, icre, icre);
                                }
                            }
                            1 | 7 => {
                                icre = 0;
                                con_csi(pcols + 1, b'G');
                            }
                            4 | 8 => {
                                let ahead = con_chars(&input[icre..ilen]);
                                icre = ilen;
                                if ahead > 0 {
                                    con_csi(ahead, b'C');
                                }
                            }
                            _ => {}
                        },
                        _ => {}
                    }
                    continue;
                }
                match b {
                    0x1b => esc = 1,
                    0x0d | 0x0a => {
                        if icre < ilen {
                            let ahead = con_chars(&input[icre..ilen]);
                            con_csi(ahead, b'C');
                        }
                        sys::console_write(b"\r\n");
                        {
                            let mut sink = SerialSink { line: [0u8; 1024], n: 0 };
                            shell.run_line(&input[..ilen], &mut sink);
                        }
                        if ilen > 0 {
                            shell.push_history(&input[..ilen]);
                        }
                        ilen = 0;
                        hist_idx = shell.history_len();
                        break 'line;
                    }
                    0x7f | 0x08 => {
                        if icre > 0 {
                            let from = con_prev_char(&input[..ilen], icre);
                            con_remove_range(&mut input, &mut ilen, from, icre);
                            icre = from;
                            con_redraw_tail(&input, ilen, icre, icre);
                        }
                    }
                    0x03 => {
                        if icre < ilen {
                            let ahead = con_chars(&input[icre..ilen]);
                            con_csi(ahead, b'C');
                        }
                        sys::console_write(b"^C\r\n");
                        ilen = 0;
                        hist_idx = shell.history_len();
                        break 'line;
                    }
                    0x15 => {
                        if ilen > 0 {
                            icre = 0;
                            con_csi(pcols + 1, b'G');
                            sys::console_write(b"\x1b[K");
                            ilen = 0;
                        }
                    }
                    /* The remaining readline bindings the kernel already
                     * delivers as control bytes (^A/^E/^K/^W). They were
                     * silently dropped before, so a mistyped word in the middle
                     * of a long command had to be fixed one Backspace at a
                     * time. */
                    0x01 => {
                        /* ^A: caret to the start of the input area. */
                        if icre > 0 {
                            let back = con_chars(&input[..icre]);
                            con_csi(back, b'D');
                            icre = 0;
                        }
                    }
                    0x05 => {
                        /* ^E: caret to the end of the line. */
                        if icre < ilen {
                            let ahead = con_chars(&input[icre..ilen]);
                            con_csi(ahead, b'C');
                            icre = ilen;
                        }
                    }
                    0x0b => {
                        /* ^K: kill from the caret to the end of the line. */
                        if icre < ilen {
                            sys::console_write(b"\x1b[K");
                            ilen = icre;
                        }
                    }
                    0x17 => {
                        /* ^W: delete the word (and the blanks) before the
                         * caret. */
                        if icre > 0 {
                            let mut from = icre;
                            while from > 0 {
                                let p = con_prev_char(&input[..ilen], from);
                                let c = input[p];
                                if c == b' ' || c == b'\t' {
                                    from = p;
                                } else {
                                    break;
                                }
                            }
                            let mut start = from;
                            while start > 0 {
                                let p = con_prev_char(&input[..ilen], start);
                                let c = input[p];
                                if c == b' ' || c == b'\t' {
                                    break;
                                }
                                start = p;
                            }
                            let back = con_chars(&input[start..icre]);
                            con_remove_range(&mut input, &mut ilen, start, icre);
                            icre = start;
                            if back > 0 {
                                con_csi(back, b'D');
                            }
                            con_redraw_tail(&input, ilen, icre, icre);
                        }
                    }
                    _ => {
                        if b >= 0x20 && ilen < INPUT_MAX {
                            /* Insert at the caret, then rewrite the tail. */
                            let mut i = ilen;
                            while i > icre {
                                input[i] = input[i - 1];
                                i -= 1;
                            }
                            input[icre] = b;
                            ilen += 1;
                            icre += 1;
                            con_redraw_tail(&input, ilen, icre - 1, icre);
                        }
                    }
                }
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    /* No window manager means no graphics: fall back to the text console,
     * drawn straight to the framebuffer. This is how the "no desktop" boot
     * option reaches a pure-text prompt without loading the UI. */
    if ipc::lookup(wm::PORT_NAME).is_none() {
        console_mode();
    }
    window_mode()
}

fn menu_command(shell: &mut shell::Shell, scroll: &mut Scroll, cmd: &str) {
    let mut eb = [0u8; 200];
    let mut en = build_prompt(shell, &mut eb);

    for &b in cmd.as_bytes() {
        if en < 198 {
            eb[en] = b;
            en += 1;
        }
    }
    eb[en] = b'\n';
    en += 1;
    for &b in &eb[..en] {
        scroll.push_byte(b);
    }
    {
        let mut sink = TermSink { scroll };
        shell.run_line(cmd.as_bytes(), &mut sink);
    }
    scroll.flush_pending();
}

/// Graphical terminal: a window on the Novus desktop.
fn window_mode() -> ! {
    let wm_port = match ipc::lookup(wm::PORT_NAME) {
        Some(p) => p,
        None => loop {},
    };
    let sys_port = match ipc::lookup(sinfo::PORT_NAME) {
        Some(p) => p,
        None => 0,
    };
    ui::init(sys_port);

    let (wx, wy, cw, ch) = ui::window_size(sys_port, 876, 428);
    let mut win = match wm::Win::create(wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H, "终端") {
        Some(w) => w,
        None => sys::exit(1),
    };
    ui::set_layout(cw, ch, 876, 428);

    let mut shell = shell::Shell::new(sys_port);
    let mut scroll = Scroll::new();
    let welcome = b"Novus OS nsh - type 'help'.\n";
    for &b in welcome.iter() {
        scroll.push_byte(b);
    }

    let mut input = [0u8; INPUT_MAX];
    let mut ilen = 0usize;
    let mut cursor = 0usize;
    let mut hist_idx = shell.history_len();
    let mut menu = ui::Menu::new();

    /* Repaint only when the view can have changed. wait_event() comes back
     * empty when its park timed out with nothing to do, and repainting then
     * redrew an identical frame - a full window fill plus every scrollback row
     * every park timeout, which is pure background load competing with the
     * window manager for the same CPU. */
    let mut dirty = true;

    loop {
        if dirty {
            render(&mut win, &shell, &scroll, &input, ilen, cursor);
            menu.draw(&mut win);
            win.invalidate();
        }

        let ev = win.wait_event();
        dirty = ev.is_some();

        match ev {
            Some(wm::Ev::Key(key, mods)) => match key {
                k if k == wm::KEY_ESC && menu.is_open() => menu.close(),
                KEY_ENTER => {
                    let mut eb = [0u8; 200];
                    let mut en = build_prompt(&shell, &mut eb);
                    for k in 0..ilen {
                        if en < 198 {
                            eb[en] = input[k];
                            en += 1;
                        }
                    }
                    eb[en] = b'\n';
                    en += 1;
                    for k in 0..en {
                        scroll.push_byte(eb[k]);
                    }
                    {
                        let mut sink = TermSink { scroll: &mut scroll };
                        shell.run_line(&input[..ilen], &mut sink);
                        scroll.flush_pending();
                    }
                    if ilen > 0 {
                        shell.push_history(&input[..ilen]);
                    }
                    ilen = 0;
                    cursor = 0;
                    hist_idx = shell.history_len();
                }
                KEY_BACK => {
                    if cursor > 0 {
                        let start = prev_char(&input[..ilen], cursor);
                        let cut = cursor - start;
                        let mut k = start;
                        while k + cut < ilen {
                            input[k] = input[k + cut];
                            k += 1;
                        }
                        ilen -= cut;
                        cursor = start;
                    }
                }
                KEY_DELETE => {
                    if cursor < ilen {
                        let end = next_char(&input[..ilen], cursor);
                        let cut = end - cursor;
                        let mut k = cursor;
                        while k + cut < ilen {
                            input[k] = input[k + cut];
                            k += 1;
                        }
                        ilen -= cut;
                    }
                }
                KEY_LEFT => {
                    cursor = prev_char(&input[..ilen], cursor);
                }
                KEY_RIGHT => {
                    cursor = next_char(&input[..ilen], cursor);
                }
                KEY_HOME => cursor = 0,
                KEY_END => cursor = ilen,
                KEY_UP => {
                    if shell.history_len() > 0 {
                        if hist_idx > 0 {
                            hist_idx -= 1;
                        }
                        if let Some(h) = shell.history(hist_idx) {
                            let l = truncate_utf8(&h, INPUT_MAX);
                            input[..l].copy_from_slice(&h[..l]);
                            ilen = l;
                            cursor = l;
                        }
                    }
                }
                KEY_DOWN => {
                    if hist_idx < shell.history_len() {
                        hist_idx += 1;
                    }
                    if hist_idx >= shell.history_len() {
                        ilen = 0;
                        cursor = 0;
                    } else if let Some(h) = shell.history(hist_idx) {
                        let l = truncate_utf8(&h, INPUT_MAX);
                        input[..l].copy_from_slice(&h[..l]);
                        ilen = l;
                        cursor = l;
                    }
                }
                KEY_TAB => {}
                KEY_ESC => {}
                _ => {
                    if (mods & MOD_CTRL) == 0 && key >= 0x20 && key <= 0x10FFFF {
                        if let Some(ch) = core::char::from_u32(key) {
                            let mut enc = [0u8; 4];
                            let s = ch.encode_utf8(&mut enc);
                            let add = s.len();

                            if ilen + add <= INPUT_MAX {
                                let mut k = ilen;
                                while k > cursor {
                                    input[k + add - 1] = input[k - 1];
                                    k -= 1;
                                }
                                for (j, &b) in s.as_bytes().iter().enumerate() {
                                    input[cursor + j] = b;
                                }
                                ilen += add;
                                cursor += add;
                            }
                        }
                    } else if (mods & MOD_CTRL) != 0 {
                        if key == b'c' as u32 {
                            let mut eb = [0u8; 200];
                            let mut en = build_prompt(&shell, &mut eb);
                            for k in 0..ilen {
                                if en < 196 {
                                    eb[en] = input[k];
                                    en += 1;
                                }
                            }
                            eb[en] = b'^';
                            en += 1;
                            eb[en] = b'C';
                            en += 1;
                            eb[en] = b'\n';
                            en += 1;
                            for k in 0..en {
                                scroll.push_byte(eb[k]);
                            }
                            ilen = 0;
                            cursor = 0;
                            hist_idx = shell.history_len();
                        } else if key == b'l' as u32 {
                            scroll.clear();
                        }
                    }
                }
            },
            Some(wm::Ev::Close) => sys::exit(0),
            Some(wm::Ev::Focus(_)) => {}
            Some(wm::Ev::Mouse(m)) => {
                if menu.is_open() && m.kind == wm::MOUSE_MOVE {
                    menu.motion(m.x, m.y);
                } else if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT {
                    if !menu.is_open() {
                        menu.set(&[
                            ui::MenuItem::new("清屏", 1, 0),
                            ui::MenuItem::new("命令帮助", 2, 0),
                            ui::MenuItem::new("命令历史", 3, 0),
                            ui::MenuItem::new("当前用户", 4, 0),
                            ui::MenuItem::new("磁盘列表", 5, 0),
                        ]);
                        menu.open(m.x, m.y, ui::cw(), ui::ch());
                    } else if let Some(action) = menu.click(m.x, m.y) {
                        match action {
                            1 => scroll.clear(),
                            2 => menu_command(&mut shell, &mut scroll, "help"),
                            3 => menu_command(&mut shell, &mut scroll, "history"),
                            4 => menu_command(&mut shell, &mut scroll, "whoami"),
                            5 => menu_command(&mut shell, &mut scroll, "drives"),
                            _ => {}
                        }
                    } else {
                        menu.close();
                    }
                } else if menu.is_open()
                    && m.kind == wm::MOUSE_DOWN
                    && m.button == wm::BUTTON_LEFT
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        match action {
                            1 => scroll.clear(),
                            2 => menu_command(&mut shell, &mut scroll, "help"),
                            3 => menu_command(&mut shell, &mut scroll, "history"),
                            4 => menu_command(&mut shell, &mut scroll, "whoami"),
                            5 => menu_command(&mut shell, &mut scroll, "drives"),
                            _ => {}
                        }
                    } else {
                        menu.close();
                    }
                }
            }
            Some(wm::Ev::Other(_)) => {}
            /* wait_event() parks on the inbox and only comes back empty when
             * its park timed out, so the loop just repaints and parks again.
             * Polling with sleep_ticks(1) here instead made every keystroke
             * wait for this task's turn in the rotation. */
            None => {}
        }
    }
}
