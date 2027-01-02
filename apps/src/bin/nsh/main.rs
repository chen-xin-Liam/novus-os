//! `nsh` terminal: a small text-grid window driving the shell engine.
//!
//! The window is a dark, monospaced panel - deliberately unlike the Fluent
//! card UI of the rest of the desktop - so it reads as a real terminal. Input
//! is line-buffered with a few editing keys and a history ring; output and the
//! prompt are rendered through the shell's [`Sink`] into a scrollback ring,
//! then painted as wrapped text runs each frame.

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, shell, sinfo, sys, ui, wm};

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
const KEY_PGUP: u32 = wm::KEY_PGUP;
const KEY_PGDN: u32 = wm::KEY_PGDN;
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

/// Visual rows the whole scrollback occupies, in the current window width.
fn history_rows(scroll: &Scroll) -> usize {
    let mut t = 0usize;
    for i in 0..scroll.count {
        let li = (scroll.head + SCROLL_CAP - scroll.count + i) % SCROLL_CAP;
        t += vis_rows(&scroll.buf[li][..scroll.len[li]]);
    }
    t
}

/// How far back the view can go: one full box of history above the bottom.
fn max_view(scroll: &Scroll) -> usize {
    history_rows(scroll).saturating_sub(rows() as usize)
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
    fn is_tty(&self) -> bool {
        true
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
    shell.prompt(buf)
}

/// Linux-style coloured prompt for the text console: green `user@novus:`,
/// blue `/cwd`, default white terminator (`#` for root, `$` otherwise).
/// Returns (raw_len including ANSI escapes, visible_len for cursor math).
fn build_console_prompt(shell: &shell::Shell, raw: &mut [u8],
                        vis: &mut [u8]) -> (usize, usize) {
    let user: &[u8] = match shell.get_var(b"USER") {
        Some(v) if !v.is_empty() => v,
        _ => b"user",
    };
    let cwd = &shell.cwd[..shell.cwd_len];
    let mut rn = 0usize;
    let mut vn = 0usize;
    for &b in b"\x1b[92m" {
        if rn < raw.len() { raw[rn] = b; rn += 1; }
    }
    for &b in user.iter().chain(b"@novus:".iter()) {
        if rn < raw.len() { raw[rn] = b; rn += 1; }
        if vn < vis.len() { vis[vn] = b; vn += 1; }
    }
    for &b in b"\x1b[94m" {
        if rn < raw.len() { raw[rn] = b; rn += 1; }
    }
    for &b in cwd.iter() {
        if rn < raw.len() { raw[rn] = b; rn += 1; }
        if vn < vis.len() { vis[vn] = b; vn += 1; }
    }
    for &b in b"\x1b[0m" {
        if rn < raw.len() { raw[rn] = b; rn += 1; }
    }
    let suffix: &[u8] = if user == b"root" { b"# " } else { b"$ " };
    for &b in suffix.iter() {
        if rn < raw.len() { raw[rn] = b; rn += 1; }
        if vn < vis.len() { vis[vn] = b; vn += 1; }
    }
    (rn, vn)
}

/// Read one line from the text console for the login prompt. `mask` hides
/// the typed characters (password). Returns the byte length; an empty line
/// on Enter gives 0, Ctrl-C clears and returns 0.
fn con_prompt_line(prompt: &[u8], buf: &mut [u8], mask: bool) -> usize {
    sys::console_write(prompt);
    let mut n = 0usize;
    loop {
        let mut chunk = [0u8; 32];
        let r = sys::console_read(&mut chunk) as usize;
        if r == 0 {
            sys::sleep_ticks(1);
            continue;
        }
        let mut k = 0usize;
        while k < r {
            let b = chunk[k];
            k += 1;
            match b {
                0x0d | 0x0a => {
                    sys::console_write(b"\r\n");
                    return n;
                }
                0x7f | 0x08 => {
                    if n > 0 {
                        n -= 1;
                        sys::console_write(b"\x08 \x08");
                    }
                }
                0x15 => {
                    while n > 0 {
                        n -= 1;
                        sys::console_write(b"\x08 \x08");
                    }
                }
                0x03 => {
                    sys::console_write(b"^C\r\n");
                    return 0;
                }
                c if c >= 0x20 => {
                    if n < buf.len() {
                        buf[n] = c;
                        n += 1;
                        if mask {
                            sys::console_write(b"*");
                        } else {
                            sys::console_write(&[c]);
                        }
                    }
                }
                _ => {}
            }
        }
    }
}

/// Text-console login gate, called once before the REPL starts.
///
/// Live medium: the session is already authenticated (session_init marks a
/// live root logged in) and the shell runs as root without asking. An
/// installed system asks for the account's user name and password; a text
/// install that has no account yet walks through creating the local
/// account first (the same SESSION_OP_SETUP the graphical first-boot
/// wizard uses, with the Terms of Use accepted on the console).
fn console_login(shell: &mut shell::Shell) {
    let state = sys::session_state();
    if state < 0 {
        return; /* no session service: keep the old behaviour */
    }
    let live = state & 1 != 0;
    let logged = state & 2 != 0;
    let ready = state & 4 != 0;
    let mut user = [0u8; 32];
    let mut pass = [0u8; 64];
    if !live && !logged {
        if ready {
            loop {
                let un = con_prompt_line(b"novus login: ", &mut user, false);
                if un == 0 {
                    continue;
                }
                let pn = con_prompt_line(b"Password: ", &mut pass, true);
                let rc = sys::session(2, &user, un, &pass, pn);
                pass = [0u8; 64];
                if rc == 0 {
                    break;
                }
                if rc == -3 {
                    sys::console_write(b"\x1b[91mLogin locked, try again later\x1b[0m\r\n");
                } else {
                    sys::console_write(b"\x1b[91mLogin incorrect\x1b[0m\r\n");
                }
            }
        } else {
            sys::console_write(
                b"First boot: create the local account\r\n");
            loop {
                let un = con_prompt_line(b"New username: ", &mut user, false);
                if un == 0 {
                    sys::console_write(b"\x1b[91mThe name cannot be empty\x1b[0m\r\n");
                    continue;
                }
                let pn = con_prompt_line(b"New password: ", &mut pass, true);
                if pn == 0 {
                    sys::console_write(b"\x1b[91mThe password cannot be empty\x1b[0m\r\n");
                    continue;
                }
                let mut again = [0u8; 64];
                let an = con_prompt_line(b"Confirm password: ", &mut again, true);
                if an != pn || again[..an] != pass[..pn] {
                    sys::console_write(b"\x1b[91mThe passwords do not match\x1b[0m\r\n");
                    pass = [0u8; 64];
                    continue;
                }
                let _ = sys::session_accept_terms();
                let rc = sys::session(1, &user, un, &pass, pn);
                pass = [0u8; 64];
                if rc == 0 {
                    break;
                }
                sys::console_write(b"\x1b[91mAccount setup failed (code ");
                let mut b = [0u8; 12];
                let s = ui::fmt_u32(rc.unsigned_abs() as u32, &mut b);
                sys::console_write(s.as_bytes());
                sys::console_write(b")\x1b[0m\r\n");
            }
        }
    }
    if let Some((name, n)) = sys::session_whoami() {
        let s = core::str::from_utf8(&name[..n]).unwrap_or("user");
        shell.set_var(b"USER", s.as_bytes());
    }
}

fn render(
    win: &mut wm::Win,
    shell: &shell::Shell,
    scroll: &Scroll,
    input: &[u8],
    ilen: usize,
    cursor: usize,
    view: usize,
) {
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

    /* At the bottom the edit line owns the last rows; while looking back the
     * terminal is history only, so the whole box is history and `view` counts
     * rows above the bottom edge of that window. */
    let budget = if view > 0 { rows() as usize } else { avail };
    let t = history_rows(scroll);
    let mut skip = t.saturating_sub(budget).saturating_sub(view);

    for i in 0..scroll.count {
        let li = (scroll.head + SCROLL_CAP - scroll.count + i) % SCROLL_CAP;
        render_line(win, &scroll.buf[li][..scroll.len[li]], FG, &mut skip, &mut y);
    }

    /* Scrolled back: the prompt and the caret belong to the bottom of the
     * history, so they are not painted at all instead of floating mid-screen. */
    if view > 0 {
        return;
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

/* ---- Tab completion -------------------------------------------------------
 * Tab used to be dead at both ends: the kernel console dropped it (it sits
 * above ND_KEY_BASE, so the "not text" gate ate it before the byte path that
 * only forwards >= 0x20), and even once delivered both front ends threw it
 * away.
 * One press now extends the word before the caret to the longest common prefix
 * of what can come next - command names in command position, directory entries
 * inside a word that names a path - and appends a space, or a slash when the
 * single match is a directory. */

/// Longest name completion will ever produce: a directory entry's name field is
/// 57 bytes including the terminator.
const COMP_MAX: usize = 56;

/// Bytes that end a shell word for completion. Anything that starts a new
/// token, a redirect or a quoted run leaves the word alone.
fn word_break(b: u8) -> bool {
    matches!(
        b,
        b' ' | b'\t'
            | b'|'
            | b';'
            | b'&'
            | b'<'
            | b'>'
            | b'('
            | b')'
            | b'\''
            | b'"'
            | b'$'
    )
}

fn word_start(input: &[u8], icre: usize) -> usize {
    let mut i = icre;
    while i > 0 && !word_break(input[i - 1]) {
        i -= 1;
    }
    i
}

/// Longest common prefix of the candidate names, plus enough context to decide
/// what to append once there is only one candidate left.
struct Comp {
    lcp: [u8; COMP_MAX],
    len: usize,
    hits: usize,
    dir: bool,
}

impl Comp {
    fn new() -> Comp {
        Comp { lcp: [0u8; COMP_MAX], len: 0, hits: 0, dir: false }
    }

    fn offer(&mut self, name: &[u8], is_dir: bool) {
        if name.is_empty() {
            return;
        }
        if self.hits == 0 {
            let n = name.len().min(COMP_MAX);
            self.lcp[..n].copy_from_slice(&name[..n]);
            self.len = n;
            self.dir = is_dir;
        } else {
            let mut k = 0usize;
            while k < self.len && k < name.len() && self.lcp[k] == name[k] {
                k += 1;
            }
            self.len = k;
        }
        self.hits += 1;
    }
}

/// Insert `s` at the caret, shifting the tail right. Returns false when the
/// input buffer has no room, in which case nothing changed.
fn insert_bytes(input: &mut [u8], ilen: &mut usize, icre: &mut usize, s: &[u8]) -> bool {
    if *ilen + s.len() > input.len() {
        return false;
    }
    let mut i = *ilen;
    while i > *icre {
        input[i + s.len() - 1] = input[i - 1];
        i -= 1;
    }
    input[*icre..*icre + s.len()].copy_from_slice(s);
    *ilen += s.len();
    *icre += s.len();
    true
}

/// What one Tab press would insert, and where the word it completes starts.
/// Shared by the text console (which has to walk the caret back with ANSI
/// escapes before rewriting the row) and the window terminal (which only
/// rewrites the input buffer), so the two cannot drift apart - the window
/// terminal's Tab was wired to nothing while the console had completion.
struct Completion {
    ws: usize,
    tail: [u8; COMP_MAX + 1],
    n: usize,
}

/// Resolve the word under the caret to the bytes a Tab press should append:
/// the rest of the shared prefix, then a space, or a slash when the single
/// match is a directory. `None` when there is nothing to add - no match, or
/// several matches that share no byte beyond what is already typed.
fn complete_word(shell: &shell::Shell, line: &[u8], icre: usize) -> Option<Completion> {
    let ws = word_start(line, icre);
    let typed = icre - ws;
    if typed == 0 {
        return None;
    }
    let mut comp = Comp::new();
    /* Bytes of the word that the candidates share with it: the whole word for a
     * command name, only the last component when it names a path. The longest
     * common prefix is measured against the candidates alone, so the append
     * point has to be this prefix length - using the word length there made
     * `cd /te` complete to `/tep/`, one byte of "temp" short of the start. */
    let mut plen = typed;
    {
        let word = &line[ws..icre];
        let slash = word.iter().rposition(|&b| b == b'/');
        if ws == 0 && slash.is_none() && word.first() != Some(&b'.') {
            shell::cmds::each_command(|n| {
                let nb = n.as_bytes();
                if nb.starts_with(word) {
                    comp.offer(nb, false);
                }
            });
        } else {
            /* Inside a path: only the last component is completed, and the
             * part before it is what gets opened. */
            let (dir, pat) = match slash {
                Some(i) => {
                    plen = word.len() - i - 1;
                    (&word[..i + 1], &word[i + 1..])
                }
                None => (&word[..0], word),
            };
            let mut base = [0u8; shell::PATH_MAX];
            let blen = if dir.is_empty() {
                shell.abs_path(b".", &mut base)
            } else {
                shell.abs_path(dir, &mut base)
            };
            let bstr = match core::str::from_utf8(&base[..blen]) {
                Ok(s) => s,
                Err(_) => return None,
            };
            if let Some(fd) = fs::opendir(bstr) {
                while let Some(Some(e)) = fs::readdir(fd) {
                    let nm = e.name().as_bytes();
                    let dot = nm.first() == Some(&b'.');
                    if dot && (nm == b"." || nm == b"..") {
                        continue;
                    }
                    if dot && pat.first() != Some(&b'.') {
                        continue;
                    }
                    if nm.starts_with(pat) {
                        comp.offer(nm, e.mode == fs::MODE_DIR);
                    }
                }
                fs::close(fd);
            }
        }
    }
    /* Several matches with nothing left to add is a dead end; a single match
     * still gets its separator even when the name is already complete, which is
     * what makes `cd /tmp` + Tab move on to the next word. */
    if comp.hits == 0 || comp.len < plen || (comp.hits > 1 && comp.len == plen) {
        return None;
    }

    let mut c = Completion { ws, tail: [0u8; COMP_MAX + 1], n: 0 };
    let mut tn = comp.len - plen;
    c.tail[..tn].copy_from_slice(&comp.lcp[plen..comp.len]);
    if comp.hits == 1 {
        c.tail[tn] = if comp.dir { b'/' } else { b' ' };
        tn += 1;
    }
    c.n = tn;
    Some(c)
}

/// One Tab press on the text console.
fn con_complete(shell: &shell::Shell, input: &mut [u8], ilen: &mut usize, icre: &mut usize) {
    let c = match complete_word(shell, &input[..*ilen], *icre) {
        Some(c) => c,
        None => return,
    };

    /* Park the caret on the first byte of the word, then rewrite the row from
     * there, which is what every other edit does. */
    let back = con_chars(&input[c.ws..*icre]);
    if back > 0 {
        con_csi(back, b'D');
    }
    if insert_bytes(input, ilen, icre, &c.tail[..c.n]) {
        con_redraw_tail(&input[..], *ilen, c.ws, *icre);
    }
}

/// One history step on the text console, redrawn through `con_recall()`.
/// Shared by Up/Down (ESC[A/ESC[B) and ^P/^N so the two paths cannot drift.
fn con_hist_step(
    shell: &shell::Shell,
    hist_idx: &mut usize,
    up: bool,
    input: &mut [u8; INPUT_MAX],
    ilen: &mut usize,
    icre: &mut usize,
    pcols: usize,
) {
    let hlen = shell.history_len();
    if up {
        if hlen > 0 {
            if *hist_idx > 0 {
                *hist_idx -= 1;
            }
            if let Some(h) = shell.history(*hist_idx) {
                con_recall(input, ilen, icre, h, pcols);
            }
        }
    } else {
        if *hist_idx < hlen {
            *hist_idx += 1;
        }
        if *hist_idx >= hlen {
            /* Past the newest entry: back to a blank line, as an editor
             * leaves the draft. */
            con_recall(input, ilen, icre, b"", pcols);
        } else if let Some(h) = shell.history(*hist_idx) {
            con_recall(input, ilen, icre, h, pcols);
        }
    }
}

/// One history step in the graphical terminal. Same walk as the text console;
/// the whole row is repainted from `input`, so only the buffer and the caret
/// move here. Shared by Up/Down and ^P/^N.
fn hist_step(
    shell: &shell::Shell,
    hist_idx: &mut usize,
    up: bool,
    input: &mut [u8; INPUT_MAX],
    ilen: &mut usize,
    cursor: &mut usize,
) {
    let len = shell.history_len();
    if up {
        if len > 0 {
            if *hist_idx > 0 {
                *hist_idx -= 1;
            }
            if let Some(h) = shell.history(*hist_idx) {
                let l = truncate_utf8(&h, INPUT_MAX);
                input[..l].copy_from_slice(&h[..l]);
                *ilen = l;
                *cursor = l;
            }
        }
    } else {
        if *hist_idx < len {
            *hist_idx += 1;
        }
        if *hist_idx >= len {
            *ilen = 0;
            *cursor = 0;
        } else if let Some(h) = shell.history(*hist_idx) {
            let l = truncate_utf8(&h, INPUT_MAX);
            input[..l].copy_from_slice(&h[..l]);
            *ilen = l;
            *cursor = l;
        }
    }
}

/// Drop the codepoint at the caret, leaving the caret in place. Delete and ^D
/// are the same edit, so both go through here.
fn del_char_at(input: &mut [u8; INPUT_MAX], ilen: &mut usize, cursor: &mut usize) {
    if *cursor < *ilen {
        let end = next_char(&input[..*ilen], *cursor);
        let cut = end - *cursor;
        let mut i = *cursor;
        while i + cut < *ilen {
            input[i] = input[i + cut];
            i += 1;
        }
        *ilen -= cut;
    }
}

/// Drop the word before the caret plus the blanks between it and the caret
/// (readline's unix-word-rubout), keeping everything from the caret on.
fn kill_word_before(input: &mut [u8; INPUT_MAX], ilen: &mut usize, cursor: &mut usize) {
    let mut from = *cursor;
    while from > 0 {
        let p = prev_char(&input[..*ilen], from);
        if input[p] == b' ' || input[p] == b'\t' {
            from = p;
        } else {
            break;
        }
    }
    let mut start = from;
    while start > 0 {
        let p = prev_char(&input[..*ilen], start);
        if input[p] == b' ' || input[p] == b'\t' {
            break;
        }
        start = p;
    }
    if start < *cursor {
        let cut = *cursor - start;
        let mut i = start;
        while i + cut < *ilen {
            input[i] = input[i + cut];
            i += 1;
        }
        *ilen -= cut;
        *cursor = start;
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

    /* Hand the display over to the shell: clears the kernel boot log off
     * the screen and routes later log lines to the serial line only. */
    sys::call(27u64, 2u64, 0u64, 0u64, 0u64);
    /* Text console login gate: live medium goes straight to the root
     * shell, an installed system asks for the account. Runs before the
     * banner so the login prompt is the first thing on the screen. */
    console_login(&mut shell);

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

    /* Heredoc collection state: when an Enter ends a line carrying an
     * unquoted `<<DELIM`, the reader switches to body mode -- every following
     * line is appended to the shell's heredoc buffer until a line equals the
     * delimiter, and only then does the command run with the body as stdin.
     * Collecting here (not inside the executor) is what makes a pasted
     * heredoc work: the bytes after the first Enter are in the same console
     * chunk this loop is already walking. */
    let mut hd_mode = false;
    let mut hd_cmd = [0u8; 512];
    let mut hd_cmd_len = 0usize;
    let mut hd_delim = [0u8; 32];
    let mut hd_delim_n = 0usize;
    let mut hd_last_cr = false;
    let mut hd_ran = false;

    loop {
        let mut vis_prompt = [0u8; 128];
        let (plen, vlen) = build_console_prompt(&shell, &mut prompt, &mut vis_prompt);
        /* The kernel counts ESC[G columns in characters; ANSI colour
         * escapes in `prompt` are not visible cells, so use `vis_prompt`. */
        let pcols = con_chars(&vis_prompt[..vlen]);
        sys::console_write(&prompt[..plen]);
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
                if hd_mode && hd_last_cr {
                    /* The Enter that fired on the CR of a CRLF pair already
                     * closed this body line; swallow the partner LF. */
                    hd_last_cr = b == b'\r';
                    if b == b'\n' {
                        continue;
                    }
                    if b == b'\r' {
                        continue;
                    }
                }
                hd_last_cr = b == b'\r';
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
                            con_hist_step(
                                &shell,
                                &mut hist_idx,
                                b == b'A',
                                &mut input,
                                &mut ilen,
                                &mut icre,
                                pcols,
                            );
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
                    0x1b => {
                        if hd_mode {
                            sys::console_write(b"nsh: heredoc aborted\r\n");
                            hd_mode = false;
                            ilen = 0;
                            icre = 0;
                            hist_idx = shell.history_len();
                            break 'line;
                        }
                        esc = 1;
                    }
                    0x0d | 0x0a => {
                        if icre < ilen {
                            let ahead = con_chars(&input[icre..ilen]);
                            con_csi(ahead, b'C');
                        }
                        sys::console_write(b"\r\n");
                        if hd_mode {
                            /* Body line: delimiter match runs the command,
                             * anything else is appended to the body. */
                            if ilen == hd_delim_n
                                && input[..ilen] == hd_delim[..hd_delim_n]
                            {
                                hd_mode = false;
                                let mut sink =
                                    SerialSink { line: [0u8; 1024], n: 0 };
                                shell.run_line(&hd_cmd[..hd_cmd_len], &mut sink);
                                if let Some(c) = shell.exit_code {
                                    sys::exit(c.max(0) as u64);
                                }
                                ilen = 0;
                                icre = 0;
                                hist_idx = shell.history_len();
                                hd_ran = true;
                                continue; /* chunk tail: next pasted line */
                            }
                            if !shell.heredoc_push_line(&input[..ilen]) {
                                sys::console_write(
                                    b"nsh: heredoc: body too long (max 4096)\r\n",
                                );
                                hd_mode = false;
                                ilen = 0;
                                icre = 0;
                                break 'line;
                            }
                            ilen = 0;
                            icre = 0;
                            continue; /* keep consuming the chunk */
                        }
                        /* A line carrying an unquoted `<<DELIM` switches the
                         * reader into body collection for the rest of this
                         * chunk (paste-friendly). */
                        if let Some((d, dn)) = shell::Shell::scan_heredoc(&input[..ilen]) {
                            hd_mode = true;
                            hd_delim = d;
                            hd_delim_n = dn;
                            hd_cmd_len = ilen.min(hd_cmd.len());
                            hd_cmd[..hd_cmd_len].copy_from_slice(&input[..ilen]);
                            shell.heredoc_reset();
                            ilen = 0;
                            icre = 0;
                            continue;
                        }
                        {
                            let mut sink = SerialSink { line: [0u8; 1024], n: 0 };
                            shell.run_line(&input[..ilen], &mut sink);
                        }
                        if let Some(c) = shell.exit_code {
                            sys::exit(c.max(0) as u64);
                        }
                        if ilen > 0 {
                            shell.push_history(&input[..ilen]);
                        }
                        ilen = 0;
                        icre = 0;
                        hist_idx = shell.history_len();
                        /* Bytes behind this Enter in the same poll chunk are
                         * the start of the next line (pasted heredocs!) --
                         * keep walking the chunk instead of dropping them. */
                        if k + 1 >= n {
                            break 'line;
                        }
                        continue;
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
                    0x09 => {
                        /* Tab: finish the word at the caret. */
                        con_complete(&shell, &mut input, &mut ilen, &mut icre);
                    }
                    0x15 => {
                        /* ^U: kill from the start of the line to the caret,
                         * leaving the tail in place. It used to wipe the whole
                         * row, text to the right of the caret included, so
                         * fixing a typo at the end of a command with ^U threw
                         * the command away as well. */
                        if icre > 0 {
                            con_remove_range(&mut input, &mut ilen, 0, icre);
                            icre = 0;
                            con_csi(pcols + 1, b'G');
                            con_redraw_tail(&input, ilen, 0, 0);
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
                    /* The control bytes below reached the shell and were dropped
                     * here: only ^A/^C/^E/^K/^U/^W/Tab were wired up, so a
                     * keyboard that has ^L for "clear", ^D for "delete the
                     * character under the caret", ^N/^P for history or ^B/^F
                     * for caret motion did nothing at all on a machine without
                     * a desktop. The graphical terminal already had ^L; these
                     * bring the two back to the same set. */
                    0x0c => {
                        /* ^L: wipe the screen, then repaint the prompt and the
                         * line being edited. ESC[2J leaves the caret at the
                         * top-left of the cleared screen, so the repaint is the
                         * same sequence the shell writes at startup. */
                        sys::console_write(b"\x1b[2J\x1b[H");
                        sys::console_write(b"\x1b[36m");
                        sys::console_write(&prompt[..plen]);
                        sys::console_write(b"\x1b[0m");
                        sys::console_write(&input[..ilen]);
                        let back = con_chars(&input[icre..ilen]);
                        if back > 0 {
                            con_csi(back, b'D');
                        }
                    }
                    0x04 => {
                        /* ^D: delete the character at the caret. */
                        if icre < ilen {
                            let to = con_next_char(&input[..ilen], icre);
                            con_remove_range(&mut input, &mut ilen, icre, to);
                            con_redraw_tail(&input, ilen, icre, icre);
                        }
                    }
                    0x02 | 0x06 => {
                        /* ^B/^F: move the caret one character, which on this
                         * console is an ESC[D / ESC[C away from the kernel. */
                        let to = if b == 0x02 {
                            con_prev_char(&input[..ilen], icre)
                        } else {
                            con_next_char(&input[..ilen], icre)
                        };
                        if to != icre {
                            con_csi(1, if b == 0x02 { b'D' } else { b'C' });
                            icre = to;
                        }
                    }
                    0x0e | 0x10 => {
                        /* ^N/^P: the same history walk as Down/Up. */
                        con_hist_step(
                            &shell,
                            &mut hist_idx,
                            b == 0x10,
                            &mut input,
                            &mut ilen,
                            &mut icre,
                            pcols,
                        );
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
            if hd_ran {
                hd_ran = false;
                if let Some(c) = shell.exit_code {
                    sys::exit(c.max(0) as u64);
                }
                /* 用户已开始输入下一条命令：不打断（不丢半行），下次
                 * Enter 的正常路径会带提示符退出。 */
                if ilen == 0 {
                    icre = 0;
                    hist_idx = shell.history_len();
                    break 'line;
                }
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    #[cfg(feature = "fileio-selftest")]
    if !shell::cmds::run_hwinfo_selftest() {
        sys::exit(1);
    }
    #[cfg(feature = "fileio-selftest")]
    if !shell::cmds::run_iotest() {
        sys::exit(1);
    }
    /* No window manager means no graphics: fall back to the text console,
     * drawn straight to the framebuffer. This is how the "no desktop" boot
     * option reaches a pure-text prompt without loading the UI. */
    if ipc::lookup(wm::PORT_NAME).is_none() {
        console_mode();
    }
    window_mode()
}

fn menu_command(shell: &mut shell::Shell, scroll: &mut Scroll, cmd: &str) {
    if cmd == "help" {
        shell::cmds::help_list_builtins(&mut TermSink { scroll });
        scroll.flush_pending();
        return;
    }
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
    if let Some(c) = shell.exit_code {
        sys::exit(c.max(0) as u64);
    }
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
    let welcome = b"Novus OS nsh - press F1 or type 'help'.\n";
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
    /* Rows scrolled back from the bottom of the scrollback. The terminal used
     * to paint only the tail that fit and had no way to see anything older:
     * `ls -R /` printed a hundred rows and the first ones were gone. */
    let mut view = 0usize;

    loop {
        if dirty {
            render(&mut win, &shell, &scroll, &input, ilen, cursor, view);
            menu.draw(&mut win);
            win.invalidate();
        }

        let ev = win.wait_event();
        dirty = ev.is_some();
        /* Any key that touches the edit line means the user is typing again,
         * so the view jumps back to the bottom; only the scroll keys keep it. */
        if matches!(&ev, Some(wm::Ev::Key(k, _)) if *k != KEY_PGUP && *k != KEY_PGDN) {
            view = 0;
        }

        match ev {
            Some(wm::Ev::Key(key, mods)) => match key {
                k if k == wm::KEY_ESC && menu.is_open() => menu.close(),
                wm::KEY_F1 => {
                    menu.close();
                    menu_command(&mut shell, &mut scroll, "help");
                }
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
                    /* `exit` closes the terminal app, the way a process exit
                     * closes its terminal; the rest of the screen stays until
                     * the window goes away. */
                    if let Some(c) = shell.exit_code {
                        sys::exit(c.max(0) as u64);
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
                KEY_DELETE => del_char_at(&mut input, &mut ilen, &mut cursor),
                KEY_LEFT => {
                    cursor = prev_char(&input[..ilen], cursor);
                }
                KEY_RIGHT => {
                    cursor = next_char(&input[..ilen], cursor);
                }
                KEY_HOME => cursor = 0,
                KEY_END => cursor = ilen,
                KEY_UP => hist_step(&shell, &mut hist_idx, true, &mut input, &mut ilen, &mut cursor),
                KEY_DOWN => {
                    hist_step(&shell, &mut hist_idx, false, &mut input, &mut ilen, &mut cursor)
                }
                /* A page is one box of rows minus the row the caret keeps, so
                 * the last line of the previous screen stays in view. */
                KEY_PGUP => {
                    let step = (rows() as usize).saturating_sub(1).max(1);
                    view = (view + step).min(max_view(&scroll));
                }
                KEY_PGDN => {
                    let step = (rows() as usize).saturating_sub(1).max(1);
                    view = view.saturating_sub(step);
                }
                KEY_TAB => {
                    /* Same completion table and the same word rules as the
                     * text console: only the caret moves through a different
                     * path, because this terminal redraws the whole line from
                     * `input` instead of rewriting it through ANSI escapes. */
                    if let Some(c) = complete_word(&shell, &input[..ilen], cursor) {
                        insert_bytes(&mut input, &mut ilen, &mut cursor, &c.tail[..c.n]);
                    }
                }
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
                        /* Only ^C and ^L were wired up here, so every other
                         * readline binding the text console has did nothing in
                         * the graphical terminal: ^A/^E/^K/^W/^U were dropped
                         * and ^D inserted nothing either. Same set, same
                         * semantics as console_mode(); the only difference is
                         * that this terminal repaints the whole row from
                         * `input` on the next frame instead of rewriting it
                         * through ANSI escapes. */
                        match key {
                            k if k == b'c' as u32 => {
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
                            }
                            k if k == b'l' as u32 => {
                                view = 0;
                                scroll.clear()
                            },
                            k if k == b'a' as u32 => cursor = 0,
                            k if k == b'e' as u32 => cursor = ilen,
                            k if k == b'k' as u32 => ilen = cursor,
                            k if k == b'u' as u32 => {
                                /* Kill to the caret, keeping the tail. */
                                let cut = cursor;
                                let mut i = 0usize;
                                while i + cut < ilen {
                                    input[i] = input[i + cut];
                                    i += 1;
                                }
                                ilen -= cut;
                                cursor = 0;
                            }
                            k if k == b'w' as u32 => {
                                kill_word_before(&mut input, &mut ilen, &mut cursor)
                            }
                            k if k == b'd' as u32 => del_char_at(&mut input, &mut ilen, &mut cursor),
                            k if k == b'p' as u32 => {
                                hist_step(&shell, &mut hist_idx, true, &mut input, &mut ilen, &mut cursor)
                            }
                            k if k == b'n' as u32 => {
                                hist_step(&shell, &mut hist_idx, false, &mut input, &mut ilen, &mut cursor)
                            }
                            _ => {}
                        }
                    }
                }
            },
            Some(wm::Ev::Close) => sys::exit(0),
            Some(wm::Ev::Focus(_)) => {}
            Some(wm::Ev::Mouse(m)) => {
                if m.kind == wm::MOUSE_WHEEL {
                    /* Three rows per notch, the same step the file manager
                     * and the browser use; positive is away from the user. */
                    let step = 3usize;
                    if m.wheel > 0 {
                        view = (view + step).min(max_view(&scroll));
                    } else if m.wheel < 0 {
                        view = view.saturating_sub(step);
                    }
                    continue;
                }
                /* A click in the terminal puts the view back at the prompt
                 * before it acts, so a menu command's output lands on screen
                 * instead of being appended below a scrolled-back view. */
                if m.kind == wm::MOUSE_DOWN {
                    view = 0;
                }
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
                            1 => {
                                view = 0;
                                scroll.clear()
                            },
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
                            1 => {
                                view = 0;
                                scroll.clear()
                            },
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
            /* A maximized terminal has more rows and columns: the layout has
               to follow or the last lines of the viewport are blank. */
            Some(wm::Ev::Resize(w, h)) => {
                ui::adopt_client_size(w as i16, h as i16);
                view = 0;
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
