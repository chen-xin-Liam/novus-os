//! Novus OS - 记事本。
//!
//! 16 KiB 静态文本缓冲，无堆分配。打开/保存走文件系统；路径条获得
//! 焦点后键入的是路径，回车确认，Esc 退回正文。正文和路径条都接受
//! Unicode 键入（输入法提交的汉字按 UTF-8 存入，退格/左右键按字符
//! 边界移动，渲染沿用原有的 UTF-8 行切分）。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const MOD_CTRL: u8 = 0x02;

const CW: i16 = 560;
const CH: i16 = 400;

const FILE_MAX: usize = 16 * 1024;
const PATH_MAX: usize = 120;

/* 正文区域。 */
const TB_X: i16 = 10;
const TB_Y: i16 = 58;
const TB_W: i16 = CW - 20;
const TB_H: i16 = CH - TB_Y - 40;

const BTN_Y: i16 = CH - 32;
const BTN_W: i16 = 88;
const BTN_H: i16 = 26;

const LINE_H: i16 = 16;
const VIS_LINES: usize = ((TB_H - 12) / LINE_H) as usize;

struct State {
    buf: [u8; FILE_MAX],
    len: usize,
    cur: usize,          /* 光标 = buf 里的字节下标 */
    path: [u8; PATH_MAX],
    path_n: usize,
    path_focus: bool,
    modified: bool,
    scroll: usize,       /* 顶部可见行号 */
    status: [u8; 64],
    status_n: usize,
    /* 查找 / 替换（Ctrl+F / Ctrl+H；复用路径行作为输入框）。 */
    find: [u8; 64],
    find_n: usize,
    find_focus: bool,
    repl: [u8; 64],
    repl_n: usize,
    repl_focus: bool,
    /* 应用内剪贴板：右键菜单可以复制全文/粘贴/清空正文。 */
    clip: [u8; 1024],
    clip_n: usize,
}

impl State {
    fn new() -> State {
        State {
            buf: [0; FILE_MAX],
            len: 0,
            cur: 0,
            path: [0; PATH_MAX],
            path_n: 0,
            path_focus: false,
            modified: false,
            scroll: 0,
            status: [0; 64],
            status_n: 0,
            find: [0; 64],
            find_n: 0,
            find_focus: false,
            repl: [0; 64],
            repl_n: 0,
            repl_focus: false,
            clip: [0; 1024],
            clip_n: 0,
        }
    }

    fn path_str(&self) -> &str {
        core::str::from_utf8(&self.path[..self.path_n]).unwrap_or("")
    }

    fn say(&mut self, msg: &str) {
        self.status_n = msg.as_bytes().len().min(self.status.len());
        self.status[..self.status_n].copy_from_slice(&msg.as_bytes()[..self.status_n]);
    }

    /* 光标所在行号与列（按 Unicode 字符计，不按 UTF-8 字节）。 */
    fn cursor_pos(&self) -> (usize, usize) {
        let mut line = 0;
        let mut col = 0;
        let mut i = 0;
        while i < self.cur && i < self.len {
            if self.buf[i] == b'\n' {
                line += 1;
                col = 0;
            } else if self.buf[i] & 0xC0 != 0x80 {
                col += 1;
            }
            i += 1;
        }
        (line, col)
    }

    /* 返回 self.cur 前一个 UTF-8 字符的起始字节下标。 */
    fn prev_boundary(&self, at: usize) -> usize {
        if at == 0 {
            return 0;
        }
        let mut i = at - 1;
        while i > 0 && self.buf[i] & 0xC0 == 0x80 {
            i -= 1;
        }
        i
    }

    /* 返回 self.cur 后一个 UTF-8 字符的结束字节下标。 */
    fn next_boundary(&self, at: usize) -> usize {
        if at >= self.len {
            return self.len;
        }
        let mut i = at + 1;
        while i < self.len && self.buf[i] & 0xC0 == 0x80 {
            i += 1;
        }
        i
    }

    fn line_start(&self, line: usize) -> usize {
        let mut l = 0;
        let mut i = 0;
        while i < self.len && l < line {
            if self.buf[i] == b'\n' {
                l += 1;
            }
            i += 1;
        }
        i
    }

    fn count_lines(&self) -> usize {
        let mut n = 1;
        for &c in &self.buf[..self.len] {
            if c == b'\n' {
                n += 1;
            }
        }
        n
    }

    fn insert_bytes(&mut self, bytes: &[u8]) {
        let n = bytes.len();
        if n == 0 || self.len + n > FILE_MAX || self.cur > self.len {
            if n != 0 && self.len + n > FILE_MAX {
                self.say(ui::l("缓冲区已满", "Buffer full"));
            }
            return;
        }
        for i in (self.cur..self.len).rev() {
            self.buf[i + n] = self.buf[i];
        }
        self.buf[self.cur..self.cur + n].copy_from_slice(bytes);
        self.cur += n;
        self.len += n;
        self.modified = true;
        self.status_n = 0;
    }

    /* 输入法提交的是 Unicode 码点，按 UTF-8 编码后插入。 */
    fn insert_cp(&mut self, key: u32) {
        if key < 0x20 || key > 0x10FFFF {
            return;
        }
        let Some(ch) = core::char::from_u32(key) else { return };
        let mut enc = [0u8; 4];
        let s = ch.encode_utf8(&mut enc);
        self.insert_bytes(s.as_bytes());
    }

    fn backspace(&mut self) {
        if self.cur == 0 {
            return;
        }
        let start = self.prev_boundary(self.cur);
        let n = self.cur - start;
        for i in self.cur..self.len {
            self.buf[i - n] = self.buf[i];
        }
        self.cur = start;
        self.len -= n;
        self.modified = true;
    }

    /* 从光标之后向后找（到文件尾则回绕到开头），命中即移动光标。 */
    fn find_next(&mut self) {
        if self.find_n == 0 {
            self.say(ui::l("查找文本为空", "Empty search text"));
            return;
        }
        let pat = &self.find[..self.find_n];
        let mut i = self.cur + 1;
        let mut pass = 0;
        while pass < 2 {
            while i + pat.len() <= self.len {
                if &self.buf[i..i + pat.len()] == pat {
                    self.cur = i;
                    self.say(ui::l("已找到", "Found"));
                    return;
                }
                i += 1;
            }
            pass += 1;
            if pass == 1 {
                i = 0;
            }
        }
        self.say(ui::l("未找到", "Not found"));
    }

    /* 全文替换：find -> repl，返回替换处数（写进状态栏）。 */
    fn replace_all(&mut self) {
        if self.find_n == 0 {
            self.say(ui::l("查找文本为空", "Empty search text"));
            return;
        }
        let pat = &self.find[..self.find_n];
        let rep = &self.repl[..self.repl_n];
        let mut out = [0u8; FILE_MAX];
        let mut out_n = 0usize;
        let mut count = 0usize;
        let mut i = 0usize;
        while i < self.len {
            if i + pat.len() <= self.len && &self.buf[i..i + pat.len()] == pat {
                if out_n + rep.len() > out.len() {
                    self.say(ui::l("缓冲不足，已截断", "Buffer full, truncated"));
                    break;
                }
                out[out_n..out_n + rep.len()].copy_from_slice(rep);
                out_n += rep.len();
                i += pat.len();
                count += 1;
            } else {
                if out_n + 1 > out.len() {
                    self.say(ui::l("缓冲不足，已截断", "Buffer full, truncated"));
                    break;
                }
                out[out_n] = self.buf[i];
                out_n += 1;
                i += 1;
            }
        }
        self.buf[..out_n].copy_from_slice(&out[..out_n]);
        for j in out_n..FILE_MAX {
            self.buf[j] = 0;
        }
        self.len = out_n;
        self.cur = self.cur.min(self.len);
        self.modified = true;
        let mut b = ui::Buf::new();
        b.s(ui::l("已替换 ", "Replaced ")).num(count as u32)
         .s(ui::l(" 处", " occurrence(s)"));
        self.say(b.str());
    }

    fn copy_all(&mut self) {
        self.clip_n = self.len.min(self.clip.len());
        self.clip[..self.clip_n].copy_from_slice(&self.buf[..self.clip_n]);
        let mut b = ui::Buf::new();
        b.s(ui::l("已复制全文 ", "Copied ")).num(self.clip_n as u32)
         .s(ui::l(" 字节", " bytes"));
        self.say(b.str());
    }

    fn paste_clip(&mut self) {
        if self.clip_n == 0 {
            self.say(ui::l("剪贴板为空（先右键复制全文）",
                           "Clipboard empty (use Copy all first)"));
            return;
        }
        let mut tmp = [0u8; 1024];
        let n = self.clip_n.min(tmp.len());
        tmp[..n].copy_from_slice(&self.clip[..n]);
        self.insert_bytes(&tmp[..n]);
        self.say(ui::l("已粘贴", "Pasted"));
    }

    fn clear_doc(&mut self) {
        self.buf[0] = 0;
        self.len = 0;
        self.cur = 0;
        self.scroll = 0;
        self.modified = true;
        self.say(ui::l("正文已清空", "Document cleared"));
    }

    fn open(&mut self) -> bool {
        if self.path_n == 0 {
            self.say(ui::l("先在路径条里输入文件名", "Type a path first"));
            return false;
        }
        let Some(fd) = fs::open(self.path_str(), false) else {
            self.say(ui::l("打不开这个文件", "Cannot open file"));
            return false;
        };
        let mut n = fs::read(fd, &mut self.buf);
        if n < 0 {
            n = 0;
        }
        fs::close(fd);
        self.len = (n as usize).min(FILE_MAX);
        self.cur = 0;
        self.scroll = 0;
        self.modified = false;
        self.say(ui::l("已打开", "Opened"));
        true
    }

    fn save(&mut self) -> bool {
        if self.path_n == 0 {
            self.path_focus = true;
            self.say(ui::l("输入保存路径", "Enter save path"));
            return false;
        }
        let Some(fd) = fs::open(self.path_str(), true) else {
            self.say(ui::l("保存失败", "Save failed"));
            return false;
        };
        let ok = fs::write_all(fd, &self.buf[..self.len]);
        fs::close(fd);
        if ok {
            self.modified = false;
            self.say(ui::l("已保存", "Saved"));
        } else {
            self.say(ui::l("写入失败", "Write failed"));
        }
        ok
    }
}

/* 把一行字节转成可安全渲染的 &str：无效 UTF-8 字节换成 '?'。 */
fn sanitize<'a>(line: &[u8], out: &'a mut [u8]) -> &'a str {
    let mut n = 0;
    let mut i = 0;
    while i < line.len() && n + 1 < out.len() {
        let c = line[i];
        if c < 0x80 {
            out[n] = c;
            n += 1;
            i += 1;
        } else {
            /* 多字节序列：找合法 UTF-8 前缀长度，否则替换。 */
            let cont = if c >= 0xF0 { 3 } else if c >= 0xE0 { 2 } else { 1 };
            let mut ok = i + cont < line.len();
            let mut j = 1;
            while j <= cont && ok {
                if line[i + j] & 0xC0 != 0x80 {
                    ok = false;
                }
                j += 1;
            }
            if ok {
                let mut k = 0;
                while k <= cont && n + 1 < out.len() {
                    out[n] = line[i + k];
                    n += 1;
                    k += 1;
                }
                i += cont + 1;
            } else {
                out[n] = b'?';
                n += 1;
                i += 1;
            }
        }
    }
    core::str::from_utf8(&out[..n]).unwrap_or("")
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("记事本", "Notepad"), "");

    /* 路径条。 */
    let pw = ui::cw() - 2 * TB_X;
    win.fill(TB_X, 40, pw, 22, ui::card_bg());
    let frow = st.find_focus || st.repl_focus;
    win.frame(TB_X, 40, pw, 22, if st.path_focus || frow { accent } else { ui::line() });
    let p = st.path_str();
    let mut pb = [0u8; PATH_MAX + 1];
    let shown = if st.find_focus || st.repl_focus {
        /* 查找/替换编辑行复用路径行：前缀标签 + 字段内容 + 光标。 */
        let mut n = 0;
        let tag = if st.find_focus { "查找: " } else { "替换: " };
        for &c in tag.as_bytes() {
            if n + 1 < pb.len() {
                pb[n] = c;
                n += 1;
            }
        }
        let field: &[u8] = if st.find_focus { &st.find[..st.find_n] }
                           else { &st.repl[..st.repl_n] };
        for &c in field {
            if n + 1 < pb.len() {
                pb[n] = c;
                n += 1;
            }
        }
        if n < pb.len() {
            pb[n] = b'_';
            n += 1;
        }
        core::str::from_utf8(&pb[..n]).unwrap_or("")
    } else if st.path_focus {
        let mut n = 0;
        for &c in p.as_bytes() {
            if n + 1 < pb.len() {
                pb[n] = c;
                n += 1;
            }
        }
        if n < pb.len() {
            pb[n] = b'_';
            n += 1;
        }
        core::str::from_utf8(&pb[..n]).unwrap_or("")
    } else {
        ui::fit(p, pw - 16)
    };
    win.text(TB_X + 8, 45, if st.path_focus || frow { ui::text() } else { ui::dim() }, shown);
    let tag = if st.modified { "*" } else { "" };
    win.text(ui::cw() - 24, 45, ui::warn(), tag);

    /* 正文卡片。 */
    win.fill(TB_X, TB_Y, TB_W, TB_H, ui::canvas());
    win.frame(TB_X, TB_Y, TB_W, TB_H, ui::line());

    let (cline, _) = st.cursor_pos();
    let lines = st.count_lines();
    let mut y = TB_Y + 8;
    let mut li = st.scroll;
    while li < lines && y + LINE_H <= TB_Y + TB_H - 6 {
        let start = st.line_start(li);
        let mut end = start;
        while end < st.len && st.buf[end] != b'\n' {
            end += 1;
        }
        let mut lb = [0u8; 96];
        let s = sanitize(&st.buf[start..end], &mut lb);
        if li == cline && st.path_focus == false {
            /* 当前行的行号标亮。 */
            let mut nb = [0u8; 8];
            let ln = ui::fmt_u32((li + 1) as u32, &mut nb);
            win.text(TB_X + 4, y, accent, ln);
        }
        win.text(TB_X + 40, y, if li == cline { ui::text() } else { ui::dim() },
                 ui::fit(s, TB_W - 56));
        if li == cline && !st.path_focus {
            /* 光标：当前行正文里实际插入点处的色块（按字符边界计算）。 */
            let mut cb = [0u8; 96];
            let cur_start = st.line_start(cline);
            let cur_end = st.cur.clamp(cur_start, end);
            let cs = sanitize(&st.buf[cur_start..cur_end], &mut cb);
            let wpx = ui::width(ui::fit(cs, TB_W - 56));
            win.fill(TB_X + 40 + wpx + 1, y, 2, LINE_H - 4, accent);
        }
        y += LINE_H;
        li += 1;
    }

    /* 底栏：按钮 + 状态。 */
    let (bx, by, bw, bh) = (TB_X, BTN_Y, BTN_W, BTN_H);
    ui::ghost(win, bx, by, bw, bh, ui::l("打开", "Open"));
    ui::ghost(win, bx + bw + 8, by, bw, bh, ui::l("保存", "Save"));
    ui::ghost(win, bx + 2 * (bw + 8), by, bw, bh, ui::l("新建", "New"));
    let st_str = core::str::from_utf8(&st.status[..st.status_n]).unwrap_or("");
    win.text(ui::cw() - 10 - ui::width(ui::fit(st_str, 220)), BTN_Y + 7, ui::dim(),
             ui::fit(st_str, 220));

    win.invalidate();
}

fn open_rect() -> (i16, i16, i16, i16) { (TB_X, BTN_Y, BTN_W, BTN_H) }
fn save_rect() -> (i16, i16, i16, i16) { (TB_X + BTN_W + 8, BTN_Y, BTN_W, BTN_H) }
fn new_rect() -> (i16, i16, i16, i16) { (TB_X + 2 * (BTN_W + 8), BTN_Y, BTN_W, BTN_H) }
fn path_rect() -> (i16, i16, i16, i16) { (TB_X, 40, CW - 2 * TB_X, 22) }
fn body_rect() -> (i16, i16, i16, i16) { (TB_X, TB_Y, TB_W, TB_H) }

fn on_key(st: &mut State, k: u32, mods: u8) -> bool {
    if st.find_focus || st.repl_focus {
        match k {
            wm::KEY_ENTER => {
                if st.find_focus {
                    st.find_focus = false;
                    st.find_next();
                } else {
                    st.repl_focus = false;
                    st.replace_all();
                }
                return true;
            }
            wm::KEY_ESC => {
                st.find_focus = false;
                st.repl_focus = false;
                return true;
            }
            wm::KEY_BACK => {
                let (field, n) = if st.find_focus {
                    (&mut st.find, &mut st.find_n)
                } else {
                    (&mut st.repl, &mut st.repl_n)
                };
                if *n > 0 {
                    let mut i = *n - 1;
                    while i > 0 && field[i] & 0xC0 == 0x80 {
                        i -= 1;
                    }
                    *n = i;
                }
                return true;
            }
            c if (mods & MOD_CTRL) == 0 && (0x20..=0x10FFFF).contains(&c) && c != 0x7F => {
                if let Some(ch) = core::char::from_u32(c) {
                    let mut enc = [0u8; 4];
                    let bytes = ch.encode_utf8(&mut enc).as_bytes();
                    let (field, n) = if st.find_focus {
                        (&mut st.find, &mut st.find_n)
                    } else {
                        (&mut st.repl, &mut st.repl_n)
                    };
                    if *n + bytes.len() < field.len() {
                        field[*n..*n + bytes.len()].copy_from_slice(bytes);
                        *n += bytes.len();
                    }
                }
                return true;
            }
            _ => return true,
        }
    }
    if st.path_focus {
        match k {
            wm::KEY_ENTER => {
                st.path_focus = false;
                if st.status_n == 0 {
                    st.say(ui::l("路径已就绪", "Path ready"));
                }
                return true;
            }
            wm::KEY_ESC => {
                st.path_focus = false;
                return true;
            }
            wm::KEY_BACK => {
                if st.path_n > 0 {
                    let mut i = st.path_n - 1;
                    while i > 0 && st.path[i] & 0xC0 == 0x80 {
                        i -= 1;
                    }
                    st.path_n = i;
                }
                return true;
            }
            c if (mods & MOD_CTRL) == 0 && (0x20..=0x10FFFF).contains(&c) && c != 0x7F => {
                if let Some(ch) = core::char::from_u32(c) {
                    let mut enc = [0u8; 4];
                    let bytes = ch.encode_utf8(&mut enc).as_bytes();
                    if st.path_n + bytes.len() < st.path.len() {
                        st.path[st.path_n..st.path_n + bytes.len()].copy_from_slice(bytes);
                        st.path_n += bytes.len();
                    }
                }
                return true;
            }
            _ => return false,
        }
    }
    if (mods & MOD_CTRL) != 0 {
        match k {
            0x6F | 0x4F => {
                st.path_focus = true;
                return true;
            }
            0x73 | 0x53 => {
                st.save();
                return true;
            }
            0x6E | 0x4E => {
                *st = State::new();
                return true;
            }
            0x66 | 0x46 => {
                st.find_focus = true;
                st.repl_focus = false;
                return true;
            }
            0x68 | 0x48 => {
                st.repl_focus = true;
                st.find_focus = false;
                return true;
            }
            _ => return false,
        }
    }
    match k {
        wm::KEY_ENTER => {
            st.insert_bytes(b"\n");
            true
        }
        wm::KEY_BACK => {
            st.backspace();
            true
        }
        wm::KEY_LEFT => {
            if st.cur > 0 {
                st.cur = st.prev_boundary(st.cur);
            }
            true
        }
        wm::KEY_RIGHT => {
            if st.cur < st.len {
                st.cur = st.next_boundary(st.cur);
            }
            true
        }
        wm::KEY_HOME => {
            let (l, _) = st.cursor_pos();
            st.cur = st.line_start(l);
            true
        }
        wm::KEY_END => {
            let start = st.line_start(st.cursor_pos().0);
            let mut end = start;
            while end < st.len && st.buf[end] != b'\n' {
                end += 1;
            }
            st.cur = end;
            true
        }
        wm::KEY_UP | wm::KEY_DOWN => {
            let (l, c) = st.cursor_pos();
            let target = if k == wm::KEY_UP {
                l.saturating_sub(1)
            } else {
                (l + 1).min(st.count_lines().saturating_sub(1))
            };
            let mut i = st.line_start(target);
            let mut col = 0;
            while i < st.len && st.buf[i] != b'\n' && col < c {
                i = st.next_boundary(i);
                col += 1;
            }
            st.cur = i;
            true
        }
        wm::KEY_ESC => false,
        c if (0x20..=0x10FFFF).contains(&c) && c != 0x7F => {
            st.insert_cp(c);
            true
        }
        _ => false,
    }
}

fn notepad_menu(menu: &mut ui::Menu, x: i32, y: i32, clip_empty: bool) {
    let paste_flags = if clip_empty { ui::MENU_DISABLED } else { 0 };
    menu.set(&[
        ui::MenuItem::with_hint(ui::l("打开", "Open"), "Ctrl+O", 1, 0),
        ui::MenuItem::with_hint(ui::l("保存", "Save"), "Ctrl+S", 2, 0),
        ui::MenuItem::with_hint(ui::l("新建", "New"), "Ctrl+N", 3, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::with_hint(ui::l("查找", "Find"), "Ctrl+F", 4, 0),
        ui::MenuItem::with_hint(ui::l("替换", "Replace"), "Ctrl+H", 5, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::new(ui::l("复制全文", "Copy all"), 6, 0),
        ui::MenuItem::new(ui::l("粘贴", "Paste"), 7, paste_flags),
        ui::MenuItem::new(ui::l("清空正文", "Clear document"), 8, ui::MENU_DANGER),
    ]);
    menu.open(x, y, ui::cw(), ui::ch());
}

fn notepad_menu_action(st: &mut State, action: u16) {
    match action {
        1 => {
            st.path_focus = false;
            st.open();
        }
        2 => {
            st.path_focus = false;
            st.save();
        }
        3 => {
            st.path_focus = false;
            let keep_path = st.path;
            let keep_n = st.path_n;
            *st = State::new();
            st.path = keep_path;
            st.path_n = keep_n;
        }
        4 => {
            st.path_focus = false;
            st.find_focus = true;
            st.repl_focus = false;
        }
        5 => {
            st.path_focus = false;
            st.repl_focus = true;
            st.find_focus = false;
        }
        6 => st.copy_all(),
        7 => st.paste_clip(),
        8 => st.clear_doc(),
        _ => {}
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] notepad up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("记事本", "Notepad"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut st = State::new();
    let mut menu = ui::Menu::new();
    st.say(ui::l("Ctrl+O 打开 · Ctrl+S 保存 · Esc 关窗 · 右键菜单",
                 "Ctrl+O open, Ctrl+S save, right-click menu"));
    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m) if menu.is_open() && m.kind == wm::MOUSE_MOVE => {
                    menu.motion(m.x, m.y);
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    notepad_menu(&mut menu, m.x, m.y, st.clip_n == 0);
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(a) = menu.click(m.x, m.y) {
                        notepad_menu_action(&mut st, a);
                    }
                    menu.close();
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    notepad_menu(&mut menu, m.x, m.y, st.clip_n == 0);
                    redraw = true;
                }
                wm::Ev::Key(k, mods) if k == wm::KEY_ESC && menu.is_open() => {
                    menu.close();
                    redraw = true;
                    let _ = mods;
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    if ui::inside(path_rect(), mx, my) {
                        st.path_focus = true;
                        redraw = true;
                    } else if ui::inside(open_rect(), mx, my) {
                        st.path_focus = false;
                        st.open();
                        redraw = true;
                    } else if ui::inside(save_rect(), mx, my) {
                        st.path_focus = false;
                        st.save();
                        redraw = true;
                    } else if ui::inside(new_rect(), mx, my) {
                        st.path_focus = false;
                        let keep_path = st.path;
                        let keep_n = st.path_n;
                        st = State::new();
                        st.path = keep_path;
                        st.path_n = keep_n;
                        redraw = true;
                    } else if ui::inside(body_rect(), mx, my) {
                        st.path_focus = false;
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_WHEEL =>
                {
                    let step = m.wheel as i32;
                    if step < 0 && st.scroll > 0 {
                        st.scroll -= 1;
                    } else if step > 0 && st.scroll + 1 < st.count_lines() {
                        st.scroll += 1;
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, mods) => {
                    if k == wm::KEY_ESC && !st.path_focus {
                        win.destroy();
                        sys::exit(0);
                    }
                    if on_key(&mut st, k, mods) {
                        /* 光标始终跟在视口里。 */
                        let (cl, _) = st.cursor_pos();
                        let vis = VIS_LINES;
                        if cl < st.scroll {
                            st.scroll = cl;
                        } else if cl >= st.scroll + vis {
                            st.scroll = cl + 1 - vis;
                        }
                        redraw = true;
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
            menu.draw(&mut win);
        }
        sys::sleep_ticks(1);
    }
}
