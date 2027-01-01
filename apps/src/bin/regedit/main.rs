//! Novus OS - 注册表编辑器。
//!
//! 注册表存储在 `/Users/alice/.registry`（INI 风格：`[分区]` 行 +
//! `键=值` 行），文件不存在时以示例内容初始化。双栏：左分区、右键；
//! 底部编辑条聚焦后键入值回车提交。全部静态缓冲，无 alloc。

#![no_std]
#![no_main]

use novus_apps::{fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 640;
const CH: i16 = 430;

const REG_PATH: &[u8] = b"/Users/alice/.registry";

const REG_MAX: usize = 8 * 1024;
const NAMES_MAX: usize = 24; /* 分区/键条目上限 */
const NAME_MAX: usize = 24;

const LCOL_W: i16 = 190;

const LIST_Y: i16 = 64;
const LIST_H: i16 = 260;

const EDIT_Y: i16 = LIST_Y + LIST_H + 8;

struct State {
    buf: [u8; REG_MAX],
    len: usize,
    /* 分区条目：名字区间 + 该分区第一键行起点。 */
    sec_start: [usize; NAMES_MAX],
    sec_end: [usize; NAMES_MAX],
    sec_n: usize,
    /* 当前分区的键行区间（每键一行）。 */
    key_start: [usize; NAMES_MAX],
    key_end: [usize; NAMES_MAX],
    key_n: usize,
    cur_sec: usize,
    cur_key: usize,
    edit_focus: bool,
    edit: [u8; 96],
    edit_n: usize,
    status: &'static str,
}

/* 读区间转 &str（定长字段）。 */
fn field(buf: &[u8]) -> &str {
    let n = buf.iter().position(|b| *b == 0).unwrap_or(buf.len());
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

impl State {
    fn new() -> State {
        State {
            buf: [0; REG_MAX], len: 0,
            sec_start: [0; NAMES_MAX], sec_end: [0; NAMES_MAX], sec_n: 0,
            key_start: [0; NAMES_MAX], key_end: [0; NAMES_MAX], key_n: 0,
            cur_sec: 0, cur_key: usize::MAX,
            edit_focus: false, edit: [0; 96], edit_n: 0,
            status: "",
        }
    }

    fn sec_name(&self, i: usize) -> &str {
        let s = self.sec_start[i];
        let e = self.sec_end[i];
        core::str::from_utf8(&self.buf[s..e]).unwrap_or("")
    }

    /* 键行的 k= 与 v= 区间（相对 buf）。 */
    fn key_parts(&self, i: usize) -> (&str, &str) {
        let s = self.key_start[i];
        let e = self.key_end[i];
        let line = &self.buf[s..e];
        let mut eq = None;
        let mut k = 0;
        while k < line.len() {
            if line[k] == b'=' {
                eq = Some(k);
                break;
            }
            k += 1;
        }
        match eq {
            Some(q) => (
                core::str::from_utf8(&line[..q]).unwrap_or(""),
                core::str::from_utf8(&line[q + 1..]).unwrap_or(""),
            ),
            None => ("", ""),
        }
    }

    fn parse(&mut self) {
        self.sec_n = 0;
        let mut i = 0;
        let mut cur = usize::MAX;
        /* 先清键表（对每个分区扫描时重填）。 */
        self.key_n = 0;
        while i < self.len {
            let mut e = i;
            while e < self.len && self.buf[e] != b'\n' {
                e += 1;
            }
            let line = &self.buf[i..e];
            if line.len() >= 2 && line[0] == b'[' && line[line.len() - 1] == b']' {
                if self.sec_n < NAMES_MAX {
                    self.sec_start[self.sec_n] = i + 1;
                    self.sec_end[self.sec_n] = e - 1;
                    self.sec_n += 1;
                }
                cur = self.sec_n.saturating_sub(1);
            } else if cur != usize::MAX && cur == self.cur_sec {
                /* 属于当前分区且非空行。 */
                if self.key_n < NAMES_MAX && !line.is_empty() {
                    self.key_start[self.key_n] = i;
                    self.key_end[self.key_n] = e;
                    self.key_n += 1;
                }
            }
            i = e + 1;
        }
    }

    fn load(&mut self) {
        self.len = 0;
        if let Some(fd) = fs::open(core::str::from_utf8(REG_PATH).unwrap_or(""), false) {
            let n = fs::read(fd, &mut self.buf);
            fs::close(fd);
            if n > 0 {
                self.len = (n as usize).min(REG_MAX);
            }
        }
        if self.len == 0 {
            /* 首次运行：写一份示例注册表。 */
            let sample = b"[desktop]\nwallpaper=default\naccent=0x0078D7\ndark=1\n\
                           [boot]\nmenu_timeout=3\nquiet=0\n\
                           [network]\nhostname=novus\n";
            let n = sample.len().min(REG_MAX);
            self.buf[..n].copy_from_slice(&sample[..n]);
            self.len = n;
            self.save();
        }
        self.parse();
    }

    fn save(&self) -> bool {
        let Some(fd) = fs::open(core::str::from_utf8(REG_PATH).unwrap_or(""), true) else {
            return false;
        };
        let ok = fs::write_all(fd, &self.buf[..self.len]);
        fs::close(fd);
        ok
    }

    /* 用 replacement 行替换第 key 行（键=值），并持久化。 */
    fn replace_line(&mut self, line_no: usize, newline: &[u8]) -> bool {
        let s = self.key_start[line_no];
        let e = self.key_end[line_no];
        let mut nbuf = [0u8; REG_MAX];
        let mut n = 0;
        nbuf[..s].copy_from_slice(&self.buf[..s]);
        n = s;
        nbuf[n..n + newline.len()].copy_from_slice(newline);
        n += newline.len();
        let rest_from = if e < self.len && self.buf[e] == b'\n' { e } else { e };
        let tail = &self.buf[rest_from..];
        if n + tail.len() < REG_MAX {
            nbuf[n..n + tail.len()].copy_from_slice(tail);
            n += tail.len();
            self.buf = nbuf;
            self.len = n;
            self.save()
        } else {
            false
        }
    }

    fn delete_line(&mut self, line_no: usize) -> bool {
        let s = self.key_start[line_no];
        let e = self.key_end[line_no];
        let mut del_end = e;
        if del_end < self.len && self.buf[del_end] == b'\n' {
            del_end += 1;
        }
        let mut nbuf = [0u8; REG_MAX];
        let mut n = s;
        nbuf[..s].copy_from_slice(&self.buf[..s]);
        let tail = &self.buf[del_end..];
        if n + tail.len() < REG_MAX {
            nbuf[n..n + tail.len()].copy_from_slice(tail);
            n += tail.len();
            self.buf = nbuf;
            self.len = n;
            self.save()
        } else {
            false
        }
    }

    /* 在当前分区尾部（下一个分区行之前或文件尾）追加 键=值。 */
    fn append_key(&mut self, name: &[u8], value: &[u8]) -> bool {
        /* 找当前分区的结束：下一个 [ 开头的行首，或文件尾。 */
        let mut insert_at = self.len;
        let mut i = self.sec_start[self.cur_sec.min(self.sec_n.saturating_sub(1))];
        while i < self.len {
            let mut e = i;
            while e < self.len && self.buf[e] != b'\n' {
                e += 1;
            }
            if e > i && self.buf[i] == b'[' {
                /* 回到这一行的上一行末尾（含换行）。 */
                insert_at = i;
                break;
            }
            i = e + 1;
            insert_at = i.min(self.len);
        }
        let mut line = [0u8; NAME_MAX * 2 + 2];
        let mut n = 0;
        for &c in name {
            if n < line.len() - 2 { line[n] = c; n += 1; }
        }
        line[n] = b'='; n += 1;
        for &c in value {
            if n < line.len() - 1 { line[n] = c; n += 1; }
        }
        let mut nbuf = [0u8; REG_MAX];
        let mut m = insert_at;
        nbuf[..insert_at].copy_from_slice(&self.buf[..insert_at]);
        if m + line.len() + 1 < REG_MAX {
            nbuf[m..m + line.len()].copy_from_slice(&line[..n]);
            m += n;
            nbuf[m] = b'\n';
            m += 1;
            let tail = &self.buf[insert_at..];
            if m + tail.len() < REG_MAX {
                nbuf[m..m + tail.len()].copy_from_slice(tail);
                m += tail.len();
                self.buf = nbuf;
                self.len = m;
                return self.save();
            }
        }
        false
    }
}

fn lcol_rect() -> (i16, i16, i16, i16) { (10, LIST_Y, LCOL_W, LIST_H) }
fn rcol_rect() -> (i16, i16, i16, i16) { (10 + LCOL_W + 8, LIST_Y, CW - LCOL_W - 36, LIST_H) }
fn edit_rect() -> (i16, i16, i16, i16) { (10, EDIT_Y, CW - 20, 26) }
fn save_rect() -> (i16, i16, i16, i16) { (10, CH - 30, 90, 26) }
fn add_rect() -> (i16, i16, i16, i16) { (106, CH - 30, 90, 26) }
fn del_rect() -> (i16, i16, i16, i16) { (202, CH - 30, 90, 26) }

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(), ui::l("注册表编辑器", "Registry Editor"),
             ui::l("/Users/alice/.registry", "/Users/alice/.registry"));

    /* 左：分区。 */
    win.fill(10, LIST_Y, LCOL_W, LIST_H, ui::canvas());
    win.frame(10, LIST_Y, LCOL_W, LIST_H, ui::line());
    let mut y = LIST_Y + 6;
    for i in 0..st.sec_n {
        let sel = i == st.cur_sec;
        if sel {
            win.fill(12, y - 2, LCOL_W - 4, 20, ui::row_sel());
        }
        win.text(20, y, if sel { accent } else { ui::text() },
                 ui::fit(st.sec_name(i), LCOL_W - 24));
        y += 20;
        if y > LIST_Y + LIST_H - 18 {
            break;
        }
    }

    /* 右：键=值。 */
    let (rx, ry, rw, rh) = rcol_rect();
    win.fill(rx, ry, rw, rh, ui::canvas());
    win.frame(rx, ry, rw, rh, ui::line());
    let mut y2 = ry + 6;
    for k in 0..st.key_n {
        let sel = k == st.cur_key;
        if sel {
            win.fill(rx + 2, y2 - 2, rw - 4, 20, ui::row_sel());
        }
        let (kn, kv) = st.key_parts(k);
        win.text(rx + 10, y2, if sel { accent } else { ui::text() },
                 ui::fit(kn, 140));
        win.text(rx + 160, y2, if sel { ui::text() } else { ui::dim() },
                 ui::fit(kv, rw - 180));
        y2 += 20;
        if y2 > ry + rh - 18 {
            break;
        }
    }
    if st.key_n == 0 {
        win.text(rx + 10, ry + 6, ui::dim(), ui::l("（无键）", "(no keys)"));
    }

    /* 编辑条。 */
    let (ex, ey, ew, eh) = edit_rect();
    win.fill(ex, ey, ew, eh, ui::card_bg());
    win.frame(ex, ey, ew, eh, if st.edit_focus { accent } else { ui::line() });
    let mut eb = [0u8; 100];
    let mut en = 0;
    for &c in &st.edit[..st.edit_n] {
        if en + 1 < eb.len() { eb[en] = c; en += 1; }
    }
    if st.edit_focus && en + 1 < eb.len() {
        eb[en] = b'_';
        en += 1;
    }
    win.text(ex + 8, ey + 6, if st.edit_focus { ui::text() } else { ui::dim() },
             core::str::from_utf8(&eb[..en]).unwrap_or(""));

    /* 按钮。 */
    ui::ghost(win, 10, CH - 30, 90, 26, ui::l("保存", "Save"));
    ui::ghost(win, 106, CH - 30, 90, 26, ui::l("新建键", "New"));
    ui::ghost(win, 202, CH - 30, 90, 26, ui::l("删除键", "Delete"));
    win.text(CW - 10 - ui::width(st.status), CH - 24, ui::dim(),
             ui::fit(st.status, 200));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] regedit up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("注册表编辑器", "Registry Editor"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new();
    st.load();
    draw(&mut win, &st, accent);

    loop {
        let mut redraw = false;
        let mut quit = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let (mx, my) = (m.x, m.y);
                    if ui::inside(lcol_rect(), mx, my) {
                        st.edit_focus = false;
                        let row = (((my - LIST_Y as i32) / 20).max(0)) as usize;
                        if row < st.sec_n {
                            st.cur_sec = row;
                            st.cur_key = usize::MAX;
                            st.parse();
                        }
                        redraw = true;
                    } else if ui::inside(rcol_rect(), mx, my) {
                        st.edit_focus = false;
                        let row = (((my - LIST_Y as i32) / 20).max(0)) as usize;
                        if row < st.key_n {
                            st.cur_key = row;
                            /* 预填值进编辑条。 */
                            let mut prefill = [0u8; 96];
                            let mut pn = 0;
                            {
                                let (kn, kv) = st.key_parts(row);
                                for &c in kn.as_bytes() {
                                    if pn + 1 < prefill.len() { prefill[pn] = c; pn += 1; }
                                }
                                if pn + 1 < prefill.len() { prefill[pn] = b'='; pn += 1; }
                                for &c in kv.as_bytes() {
                                    if pn + 1 < prefill.len() { prefill[pn] = c; pn += 1; }
                                }
                            }
                            st.edit[..pn].copy_from_slice(&prefill[..pn]);
                            st.edit_n = pn;
                        }
                        redraw = true;
                    } else if ui::inside(edit_rect(), mx, my) {
                        st.edit_focus = true;
                        redraw = true;
                    } else if ui::inside(save_rect(), mx, my) {
                        st.status = if st.save() { ui::l("已保存", "Saved") }
                                    else { ui::l("保存失败", "Save failed") };
                        redraw = true;
                    } else if ui::inside(add_rect(), mx, my) {
                        st.edit_focus = true;
                        st.cur_key = usize::MAX;
                        st.edit_n = 0;
                        st.status = ui::l("输入 名称=值 后回车", "Type name=value, Enter");
                        redraw = true;
                    } else if ui::inside(del_rect(), mx, my) {
                        if st.cur_key < st.key_n {
                            let line_no = st.cur_key;
                            if st.delete_line(line_no) {
                                st.status = ui::l("已删除", "Deleted");
                            } else {
                                st.status = ui::l("删除失败", "Delete failed");
                            }
                            st.cur_key = usize::MAX;
                            st.parse();
                        }
                        redraw = true;
                    }
                }
                wm::Ev::Key(k, mods) => {
                    if k == wm::KEY_ESC {
                        if st.edit_focus {
                            st.edit_focus = false;
                            redraw = true;
                        } else {
                            quit = true;
                            break;
                        }
                    } else if st.edit_focus {
                        match k {
                            wm::KEY_ENTER => {
                                st.edit_focus = false;
                                let line = core::str::from_utf8(&st.edit[..st.edit_n])
                                    .unwrap_or("");
                                let mut eq = None;
                                let mut q = 0;
                                for &c in &st.edit[..st.edit_n] {
                                    if c == b'=' { eq = Some(q); break; }
                                    q += 1;
                                }
                                if let Some(q) = eq {
                                    let mut line_copy = [0u8; 96];
                                    let lc_n = st.edit_n.min(line_copy.len());
                                    line_copy[..lc_n].copy_from_slice(&st.edit[..lc_n]);
                                    if st.cur_key < st.key_n {
                                        let line_no = st.cur_key;
                                        st.status = if st.replace_line(line_no, &line_copy[..lc_n]) {
                                            ui::l("已修改", "Modified")
                                        } else {
                                            ui::l("修改失败", "Modify failed")
                                        };
                                    } else {
                                        st.status = if st.append_key(&line_copy[..q], &line_copy[q + 1..lc_n]) {
                                            ui::l("已添加", "Added")
                                        } else {
                                            ui::l("添加失败", "Add failed")
                                        };
                                    }
                                    st.cur_key = usize::MAX;
                                    st.edit_n = 0;
                                    st.parse();
                                } else {
                                    st.status = ui::l("格式：名称=值", "Format: name=value");
                                }
                                redraw = true;
                            }
                            wm::KEY_BACK => {
                                if st.edit_n > 0 {
                                    let mut i = st.edit_n - 1;
                                    while i > 0 && st.edit[i] & 0xC0 == 0x80 {
                                        i -= 1;
                                    }
                                    st.edit_n = i;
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
                                    if st.edit_n + bytes.len() < st.edit.len() {
                                        st.edit[st.edit_n..st.edit_n + bytes.len()]
                                            .copy_from_slice(bytes);
                                        st.edit_n += bytes.len();
                                    }
                                }
                                redraw = true;
                            }
                            _ => {}
                        }
                    }
                }
                _ => {}
            }
        }
        if quit {
            win.destroy();
            sys::exit(0);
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
