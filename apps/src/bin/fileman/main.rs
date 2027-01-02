//! Novus OS - File Explorer (Windows 11 layout).
//!
//! The window follows Windows Explorer: history buttons and a clickable
//! breadcrumb address bar on the first row, a command bar with a primary
//! New action, clipboard operations, sort and view switch, a collapsible
//! navigation tree (Home, Quick access, This PC, system locations), a
//! details list with sortable columns or a large-icon grid, a search field,
//! a rich status bar and a context menu. Every operation is real: new
//! folder/file, rename, copy, cut, paste, recursive delete, properties,
//! sorting, filtering and opening files with registered apps.
//!
//! The built-in tree (/apps, /dev, /proc, /exe) comes from the sysinfo
//! service; the disk views browse NovusFS through fs.rs. Shared navigation
//! and grid math lives in `explorer.rs`, breadcrumb parsing in `pathbar.rs`.

#![no_std]
#![no_main]

use novus_apps::{clip, explorer, fs, fsmsg, ipc, launch, listview, openwith, pathbar, sinfo, sys, ui, wm};

/* ---- geometry over the live layout --------------------------------------
 * The rail is a fraction of the window, the list column is what is left,
 * and the columns inside it are placed from that. Nothing here is a fixed
 * pixel: the same code lays the file manager out on a 1024x768 panel and on
 * a 4K one.
 */
fn nav_w() -> i16 { ui::nav_w() }
fn list_x() -> i16 { nav_w() + 8 }
fn content_y() -> i16 { ui::px(TOOL_H) + ui::px(CMD_H) + ui::px(4) }
fn list_y() -> i16 { ui::px(TOOL_H) + ui::px(CMD_H) + ui::px(COL_H) }
fn grid_y() -> i16 { content_y() + ui::px(4) }
fn list_w() -> i16 { ui::cw() - list_x() - 8 }
fn grid_cell_w() -> i16 { (list_w() / explorer::GRID_COLS as i16).max(56) }
fn grid_cell_h() -> i16 { ui::px(84) }
fn name_x() -> i16 { list_x() + ui::px(30) }
fn type_x() -> i16 { list_x() + ui::px(300) }
fn size_r() -> i16 { ui::cw() - 14 }
fn addr_x() -> i16 { ui::px(200) }
fn addr_w() -> i16 { ui::cw() - addr_x() - ui::px(108) }
fn open_x() -> i16 { ui::cw() - ui::px(98) }
fn open_w() -> i16 { ui::px(90) }
fn search_x() -> i16 { ui::cw() - ui::px(204) }
fn search_w() -> i16 { ui::px(196) }

fn fit_utf8(b: &[u8], max: usize) -> usize {
    let mut n = b.len().min(max);
    while n > 0 && n < b.len() && (b[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    n
}

const ROW_CAP: usize = 128;
const ROW_H: i16 = 26;
const ROW_BODY: i16 = 24;
const TOOL_H: i16 = 40;
const CMD_H: i16 = 34;
const COL_H: i16 = 24;
const STATUS_H: i16 = 26;
const PATH_CAP: usize = 128;
const NAV_TOP: i16 = 82;
const NAV_ROW_H: i16 = 21;
const NAV_PITCH: i16 = 24;
const BTN_W: i16 = 44;
const BTN_H: i16 = 24;
const HIST: usize = 8;
const DIALOG_CAP: usize = 64;
const CMD_W: [i16; 9] = [58, 50, 50, 50, 62, 50, 50, 58, 58];
const CMD_LABELS: [&str; 9] = ["新建", "剪切", "复制", "粘贴", "重命名",
                               "删除", "属性", "排序", "查看"];
const COPY_BUF: usize = 2048;
const COPY_MAX: u64 = 8 * 1024 * 1024;
const COPY_DEPTH: u8 = 8;

const MODAL_NONE: u8 = 0;
const MODAL_RENAME: u8 = 1;
const MODAL_NEWFILE: u8 = 2;
const MODAL_NEWFOLDER: u8 = 3;
const MODAL_DELETE: u8 = 4;
const MODAL_PROPS: u8 = 5;

const SORT_NAME: u8 = 0;
const SORT_SIZE: u8 = 1;
const SORT_TYPE: u8 = 2;

const VIEW_DETAILS: u8 = 0;
const VIEW_ICONS: u8 = 1;

const KEY_UP: u32 = wm::KEY_UP;
const KEY_DOWN: u32 = wm::KEY_DOWN;
const KEY_LEFT: u32 = wm::KEY_LEFT;
const KEY_RIGHT: u32 = wm::KEY_RIGHT;
const KEY_HOME: u32 = wm::KEY_HOME;
const KEY_END: u32 = wm::KEY_END;
const KEY_PGUP: u32 = wm::KEY_PGUP;
const KEY_PGDN: u32 = wm::KEY_PGDN;
const KEY_ENTER: u32 = wm::KEY_ENTER;
const KEY_BACK: u32 = wm::KEY_BACK;
const KEY_ESC: u32 = wm::KEY_ESC;
const KEY_DELETE: u32 = wm::KEY_DELETE;
/// 修饰位与内核一致（kernel/bsod.h）：Shift 0x01、Ctrl 0x02、Alt 0x04。
const MOD_SHIFT: u8 = 0x01;
const MOD_CTRL: u8 = 0x02;
const MOD_ALT: u8 = 0x04;

#[derive(Clone, Copy)]
struct Row {
    name: [u8; 57],
    size: u32,
    kind: u8,
    /// The directory entry itself is a symbolic link (S_IFLNK), not the type
    /// of whatever it points at. `kind` stays DIR/FILE so the existing icon
    /// and sorting paths keep meaning, and link rows take their own branch.
    link: bool,
    /// Leading bytes of the stored link target (up to 63 UTF-8 bytes) plus the
    /// byte length; the full target is re-read when the link is opened/copied.
    target: [u8; 64],
    tlen: u8,
    /// Following the link failed: target missing (dangling) or a loop.
    dangling: bool,
}

impl Row {
    fn name(&self) -> &str {
        let mut n = 0;

        while n < self.name.len() && self.name[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.name[..n]).unwrap_or("")
    }

    fn target(&self) -> &str {
        core::str::from_utf8(&self.target[..self.tlen as usize]).unwrap_or("")
    }
}

#[derive(Clone, Copy)]
struct View {
    disk: bool,
    dir: u8,
    path: [u8; PATH_CAP],
    path_len: usize,
}

impl View {
    fn disk_path(path: [u8; PATH_CAP], path_len: usize) -> View {
        View { disk: true, dir: 0, path, path_len }
    }

    fn virt(dir: u8) -> View {
        View { disk: false, dir, path: [0u8; PATH_CAP], path_len: 0 }
    }
}

struct State {
    disk: bool,
    dir: u8,
    path: [u8; PATH_CAP],
    path_len: usize,
    rows: [Row; ROW_CAP],
    n: usize,
    disp: [u16; ROW_CAP],
    dn: usize,
    total: u16,
    sel: usize,
    offset: usize,
    /* The mouse wheel scrolls the view without dragging the selection along,
     * the way Explorer does. While this is set, `draw` must not pull the view
     * back to the selected row; the next key press or row click re-anchors
     * the selection to what is actually on screen. */
    free_scroll: bool,
    sort: u8,
    sort_asc: bool,
    view_mode: u8,
    nav_open: [bool; explorer::NAV_GROUP_COUNT],
    nav_scroll: usize,
    filter: [u8; DIALOG_CAP],
    filter_len: usize,
    filter_focus: bool,
    status: &'static str,
    hover_btn: i8,
    hover_nav: i16,
    hover_row: i16,
    hover_cmd: i8,
    views: [View; HIST],
    pos: usize,
    count: usize,
    menu: ui::Menu,
    clip: [u8; PATH_CAP],
    clip_len: usize,
    clip_valid: bool,
    clip_cut: bool,
    modal: u8,
    modal_buf: [u8; DIALOG_CAP],
    modal_len: usize,
    modal_fresh: bool,
    modal_path: [u8; PATH_CAP],
    modal_path_len: usize,
    modal_name: [u8; 57],
    modal_name_len: usize,
    /* Ticks until another attempt at a disk that was not ready yet. The
     * live root and the session come up around the desktop start; a file
     * manager opened in that window must not stay stuck on an error. */
    retry_ticks: u16,
    /* The address bar is an input field, not a label: clicking it starts an
     * edit seeded with the current path and select-all (typing replaces it),
     * Backspace deletes a character instead of going Up, Enter navigates to
     * whatever was typed. The rules live in `pathbar` so the host tests can
     * compile them. */
    pbar: pathbar::Bar,
    pbar_focus: bool,
}

impl State {
    fn path(&self) -> &str {
        core::str::from_utf8(&self.path[..self.path_len]).unwrap_or("")
    }

    fn filter_str(&self) -> &str {
        core::str::from_utf8(&self.filter[..self.filter_len]).unwrap_or("")
    }

    /// Navigation-tree item highlighted for the current view.
    fn nav(&self) -> Option<u8> {
        explorer::item_for_view(self.disk, self.path(), self.dir)
    }

    fn display_before(&self, a: u16, b: u16) -> bool {
        let ra = &self.rows[a as usize];
        let rb = &self.rows[b as usize];
        let da = ra.kind == fs::MODE_DIR as u8;
        let db = rb.kind == fs::MODE_DIR as u8;

        if da != db {
            return da;
        }
        let ord = match self.sort {
            SORT_SIZE => ra.size.cmp(&rb.size),
            SORT_TYPE => kind_label(self, ra).cmp(kind_label(self, rb)),
            _ => cmp_name(ra.name(), rb.name()),
        };
        let ord = if self.sort_asc { ord } else { ord.reverse() };
        ord == core::cmp::Ordering::Less
    }

    fn rebuild_display(&mut self) {
        self.dn = 0;
        let mut needle_buf = [0u8; DIALOG_CAP];
        let nl = self.filter_len;
        needle_buf[..nl].copy_from_slice(&self.filter[..nl]);
        let needle = &needle_buf[..nl];
        for i in 0..self.n {
            if needle.is_empty() || contains_ci(self.rows[i].name(), needle) {
                self.disp[self.dn] = i as u16;
                self.dn += 1;
            }
        }
        /* Insertion sort on the display indices: a directory listing is
         * small, and this keeps the comparison in one place. */
        let mut i = 1;
        while i < self.dn {
            let v = self.disp[i];
            let mut j = i;
            while j > 0 && self.display_before(v, self.disp[j - 1]) {
                self.disp[j] = self.disp[j - 1];
                j -= 1;
            }
            self.disp[j] = v;
            i += 1;
        }
        self.clamp_selection();
    }

    fn clamp_selection(&mut self) {
        self.free_scroll = false;
        if self.dn == 0 {
            self.sel = 0;
            self.offset = 0;
            return;
        }
        if self.sel >= self.dn {
            self.sel = self.dn - 1;
        }
        if self.offset >= self.dn {
            self.offset = 0;
        }
    }

    /// Bring the selected row back into view. `clamp_selection()` only keeps
    /// the *index* legal; it leaves the scroll offset where the previous list
    /// happened to be, so a filter typed while scrolled down showed matches
    /// starting from the middle and a re-sort left the selected file off the
    /// screen entirely while the view stayed on some unrelated rows.
    fn show_selected(&mut self) {
        if self.view_mode == VIEW_ICONS {
            let rows = visible_grid_rows();
            let (sel, off) = explorer::grid_show_selected(
                self.sel, self.offset, explorer::GRID_COLS, rows, self.dn);
            self.sel = sel;
            self.offset = off;
            self.free_scroll = false;
            return;
        }
        let shown = visible_rows(self).max(1);

        self.free_scroll = false;
        if self.dn == 0 {
            self.sel = 0;
            self.offset = 0;
            return;
        }
        if self.sel >= self.dn {
            self.sel = self.dn - 1;
        }
        if self.sel < self.offset {
            self.offset = self.sel;
        }
        if self.sel >= self.offset + shown {
            self.offset = self.sel + 1 - shown;
        }
        if self.offset + shown > self.dn {
            self.offset = self.dn.saturating_sub(shown);
        }
    }

    /// Index in the new display order of the row that carries `name`, if the
    /// filter still shows it. Used to keep the selected file selected across
    /// a sort: the index it had before is meaningless once the order changed.
    fn find_row(&self, name: &str) -> Option<usize> {
        for i in 0..self.dn {
            if self.rows[self.disp[i] as usize].name() == name {
                return Some(i);
            }
        }
        None
    }

    /// After a wheel scroll the selected row may be off screen. Pull the
    /// selection back onto what is visible first, so an arrow key moves on
    /// from the rows the user is looking at instead of scrolling the view
    /// back to a row the wheel passed.
    fn anchor_selection(&mut self) {
        if !self.free_scroll {
            return;
        }
        if self.view_mode == VIEW_ICONS {
            self.sel = explorer::grid_anchor(
                self.sel, self.offset, explorer::GRID_COLS,
                visible_grid_rows(), self.dn);
            self.free_scroll = false;
            return;
        }
        let shown = visible_rows(self).max(1);

        self.sel = listview::anchored(self.sel, self.offset, shown, self.dn);
        self.free_scroll = false;
    }

    fn row_at(&self, pos: usize) -> Option<Row> {
        if pos >= self.dn {
            return None;
        }
        Some(self.rows[self.disp[pos] as usize])
    }

    fn current(&self) -> Option<Row> {
        self.row_at(self.sel)
    }

    fn reload(&mut self, port: u64) -> bool {
        self.n = 0;
        self.total = 0;
        let mut index = 0u16;

        while self.n < ROW_CAP {
            let Some(page) = sinfo::files(port, self.dir, index) else {
                return false;
            };
            self.total = page.h.total;
            if page.h.n == 0 {
                break;
            }
            for i in 0..page.h.n as usize {
                if self.n < ROW_CAP {
                    let mut row = Row {
                        name: [0; 57],
                        size: page.rec[i].size,
                        kind: page.rec[i].kind,
                        link: false,
                        target: [0; 64],
                        tlen: 0,
                        dangling: false,
                    };
                    row.name[..24].copy_from_slice(&page.rec[i].name);
                    self.rows[self.n] = row;
                    self.n += 1;
                }
            }
            index = (index + page.h.n as u16).min(page.h.total);
            if index >= page.h.total {
                break;
            }
        }
        self.rebuild_display();
        true
    }

    fn reload_disk(&mut self) -> bool {
        self.n = 0;
        self.total = 0;
        let Some(fd) = fs::opendir(self.path()) else {
            return false;
        };
        loop {
            let entry = match fs::readdir(fd) {
                Some(Some(entry)) => entry,
                Some(None) => break,
                None => {
                    self.status = "读取目录失败";
                    break;
                }
            };
            let name = entry.name();
            if name == "." || name == ".." {
                continue;
            }
            self.total = self.total.saturating_add(1);
            if self.n < ROW_CAP {
                let mut row = Row {
                    name: [0; 57],
                    size: 0,
                    kind: if entry.mode == fs::MODE_DIR { 2 } else { 1 },
                    link: entry.mode == fs::MODE_LINK,
                    target: [0; 64],
                    tlen: 0,
                    dangling: false,
                };
                let len = fit_utf8(name.as_bytes(), row.name.len() - 1);

                row.name[..len].copy_from_slice(&name.as_bytes()[..len]);
                if row.kind != 2 || row.link {
                    self.fill_child_meta(&mut row, name);
                }
                /* Even when the backend's readdir mode is generic, lstat in
                 * fill_child_meta confirms whether this entry is a symlink. */
                self.rows[self.n] = row;
                self.n += 1;
            }
        }
        fs::close(fd);
        self.rebuild_display();
        true
    }

    /// Fill a disk row's size and symbolic-link metadata without ever
    /// recursing through a link: lstat identifies the entry itself, readlink
    /// captures the stored target, and stat is only used to mark it dangling.
    fn fill_child_meta(&self, row: &mut Row, name: &str) {
        let mut p = [0u8; PATH_CAP];
        let Some(len) = join(self.path(), name, &mut p) else { return };
        let Ok(full) = core::str::from_utf8(&p[..len]) else { return };
        let Some(ls) = fs::lstat(full) else { return };
        if ls.mode == fs::MODE_LINK {
            row.link = true;
            row.size = ls.size.min(u32::MAX as u64) as u32;
            let mut tbuf = [0u8; 256];
            let n = fs::readlink(full, &mut tbuf);
            if n > 0 {
                let n = n as usize;
                let m = fit_utf8(&tbuf[..n], row.target.len() - 1);
                row.target[..m].copy_from_slice(&tbuf[..m]);
                row.tlen = m as u8;
            }
            /* stat follows the link through the VFS resolver: None means the
             * target is missing or the chain loops. */
            row.dangling = fs::stat(full).is_none();
        } else if !row.link {
            row.size = ls.size.min(u32::MAX as u64) as u32;
        }
    }

    fn apply(&mut self, v: View, port: u64) {
        self.filter_len = 0;
        self.filter_focus = false;
        self.pbar_focus = false;
        self.pbar.clear();
        self.disk = v.disk;
        self.dir = v.dir;
        if v.disk {
            self.path = v.path;
            self.path_len = v.path_len;
        } else {
            self.path = [0u8; PATH_CAP];
            self.path[0] = b'/';
            self.path_len = 1;
        }
        self.sel = 0;
        self.offset = 0;
        if self.disk {
            if self.reload_disk() {
                self.retry_ticks = 0;
                self.status = "单击选择，再次单击或按 Enter 打开";
            } else {
                self.status = "文件系统尚未就绪，正在重试";
                self.retry_ticks = 30;
            }
        } else if self.reload(port) {
            self.status = "选中程序后按 Enter 运行";
        } else {
            self.status = "无法连接系统服务";
        }
    }

    fn go(&mut self, v: View, port: u64) {
        if self.count == HIST {
            let mut i = 1;

            while i < HIST {
                self.views[i - 1] = self.views[i];
                i += 1;
            }
            self.count -= 1;
            if self.pos > 0 {
                self.pos -= 1;
            }
        }
        self.views[self.count] = v;
        self.count += 1;
        self.pos = self.count - 1;
        self.apply(v, port);
    }

    fn back(&mut self, port: u64) {
        if self.pos == 0 {
            return;
        }
        self.pos -= 1;
        let v = self.views[self.pos];

        self.apply(v, port);
    }

    fn forward(&mut self, port: u64) {
        if self.pos + 1 >= self.count {
            return;
        }
        self.pos += 1;
        let v = self.views[self.pos];

        self.apply(v, port);
    }

    fn up(&mut self, port: u64) {
        if !self.disk || self.path_len <= 1 {
            self.status = "已在顶层";
            return;
        }
        let mut len = self.path_len;

        while len > 1 && self.path[len - 1] != b'/' {
            len -= 1;
        }
        if len > 1 {
            len -= 1;
        }
        let mut path = [0u8; PATH_CAP];

        path[..len].copy_from_slice(&self.path[..len]);
        self.go(View::disk_path(path, len), port);
    }

    fn refresh(&mut self, port: u64) {
        if self.disk {
            if self.reload_disk() {
                self.retry_ticks = 0;
            } else {
                self.status = "文件系统尚未就绪，正在重试";
                self.retry_ticks = 30;
            }
        } else if !self.reload(port) {
            self.status = "无法连接系统服务";
        }
    }

    fn nav_activate(&mut self, id: u8, port: u64) {
        if let Some(p) = explorer::item_path(id) {
            let mut path = [0u8; PATH_CAP];
            let n = p.len().min(PATH_CAP);
            path[..n].copy_from_slice(&p.as_bytes()[..n]);
            self.go(View::disk_path(path, n), port);
        } else if let Some(dir) = explorer::item_virt(id) {
            self.go(View::virt(dir), port);
        }
    }

    fn open_selected(&mut self, port: u64) {
        let Some(row) = self.current() else { return };

        if self.disk {
            let mut path = [0u8; PATH_CAP];
            let Some(len) = join(self.path(), row.name(), &mut path) else {
                self.status = "路径过长";
                return;
            };
            let text = core::str::from_utf8(&path[..len]).unwrap_or("");
            /* A symbolic link follows its target when opened: a link to a
             * directory navigates into it, a dangling link explains itself,
             * and a link to a file launches by the target's name/type while
             * passing the link path (the kernel resolves it on open). */
            let mut open_name = row.name();
            let mut target_buf = [0u8; 256];
            if row.link {
                let n = fs::readlink(text, &mut target_buf);
                if n > 0 {
                    if let Ok(t) = core::str::from_utf8(&target_buf[..n as usize]) {
                        open_name = t.rsplit('/').next().unwrap_or(t);
                    }
                }
                match fs::stat(text) {
                    None => {
                        self.status = "符号链接目标不存在";
                        return;
                    }
                    Some(st) if st.mode == fs::MODE_DIR => {
                        self.go(View::disk_path(path, len), port);
                        return;
                    }
                    Some(_) => {}
                }
            }
            if row.kind == fs::MODE_DIR as u8 {
                self.go(View::disk_path(path, len), port);
                return;
            }
            /* `.EXE` as well as `.exe`: a FAT stick from Windows lists
             * SETUP.EXE upper-case, and the bare ends_with(".exe") sent it to
             * "no program for this file". */
            if openwith::is_exe(open_name) {
                self.status = if fs::pe32_exec(text) {
                    "已交给 WOW32 执行"
                } else {
                    "无法运行该程序"
                };
                return;
            }
            /* A photo gets the viewer. The path rides in a launch slot because
             * spawn_name() carries only the app's name; if the viewer is
             * already up it drains the slot on its next idle poll and swaps the
             * picture, so the second double-click is not a no-op. */
            if let Some(app) = openwith::app_for(open_name) {
                if app == openwith::PDFVIEWER {
                    self.status = if !launch::put(app, text.as_bytes()) {
                        "无法把路径交给 PDF 查看器"
                    } else {
                        match sinfo::spawn_name(port, app) {
                            Some(0) => "已用 PDF 查看器打开",
                            Some(-100) => "PDF 查看器已在运行，正在换页",
                            _ => "无法启动 PDF 查看器",
                        }
                    };
                    return;
                }
                self.status = if !launch::put(app, text.as_bytes()) {
                    "无法把路径交给看图"
                } else {
                    match sinfo::spawn_name(port, app) {
                        Some(0) => "已用看图打开",
                        Some(-100) => "看图已在运行，正在换图",
                        _ => "无法启动看图",
                    }
                };
                return;
            }
            self.status = "文件：没有能打开这类文件的应用";
        } else {
            match row.kind {
                sinfo::KIND_APP | sinfo::KIND_EXE => {
                    self.status = match sinfo::spawn_name(port, row.name()) {
                        Some(0) => "已启动",
                        Some(-100) => "已在运行",
                        _ => "无法启动",
                    };
                }
                sinfo::KIND_DEV => self.status = "设备由内核驱动，不能单独运行",
                _ => self.status = "系统信息项，不能运行",
            }
        }
    }

    fn item_path(&self, pos: usize, out: &mut [u8; PATH_CAP]) -> Option<usize> {
        let row = self.row_at(pos)?;
        if !self.disk {
            return None;
        }
        join(self.path(), row.name(), out)
    }

    fn new_folder_begin(&mut self) {
        if !self.disk {
            self.status = "仅在磁盘视图可新建文件夹";
            return;
        }
        self.modal = MODAL_NEWFOLDER;
        self.modal_len = 0;
        self.modal_fresh = true;
        self.menu.close();
    }

    fn new_file_begin(&mut self) {
        if !self.disk {
            self.status = "仅在磁盘视图可新建文件";
            return;
        }
        self.modal = MODAL_NEWFILE;
        self.modal_len = 0;
        self.modal_fresh = true;
        self.menu.close();
    }

    fn rename_begin(&mut self) {
        let Some(row) = self.current() else { return };
        if !self.disk {
            self.status = "仅在磁盘视图可重命名";
            return;
        }
        let mut path = [0u8; PATH_CAP];
        let Some(len) = self.item_path(self.sel, &mut path) else {
            self.status = "路径过长";
            return;
        };
        self.modal = MODAL_RENAME;
        self.modal_path = [0u8; PATH_CAP];
        self.modal_path[..len].copy_from_slice(&path[..len]);
        self.modal_path_len = len;
        let name = row.name();
        self.modal_len = name.len().min(DIALOG_CAP);
        self.modal_buf = [0u8; DIALOG_CAP];
        self.modal_buf[..self.modal_len].copy_from_slice(&name.as_bytes()[..self.modal_len]);
        self.modal_fresh = true;
        self.menu.close();
    }

    fn delete_begin(&mut self) {
        let Some(row) = self.current() else { return };
        if !self.disk {
            self.status = "仅在磁盘视图可删除";
            return;
        }
        let mut path = [0u8; PATH_CAP];
        let Some(len) = self.item_path(self.sel, &mut path) else {
            self.status = "路径过长";
            return;
        };
        self.modal = MODAL_DELETE;
        self.modal_path = [0u8; PATH_CAP];
        self.modal_path[..len].copy_from_slice(&path[..len]);
        self.modal_path_len = len;
        self.modal_name = [0u8; 57];
        self.modal_name_len = row.name().len().min(56);
        self.modal_name[..self.modal_name_len]
            .copy_from_slice(&row.name().as_bytes()[..self.modal_name_len]);
        self.menu.close();
    }

    fn properties_begin(&mut self) {
        if self.disk && self.dn > 0 {
            let mut path = [0u8; PATH_CAP];
            let Some(len) = self.item_path(self.sel, &mut path) else { return };
            self.modal = MODAL_PROPS;
            self.modal_path = [0u8; PATH_CAP];
            self.modal_path[..len].copy_from_slice(&path[..len]);
            self.modal_path_len = len;
        } else {
            /* Background properties: describe the current directory. */
            self.modal = MODAL_PROPS;
            self.modal_path = self.path;
            self.modal_path_len = self.path_len;
        }
        self.menu.close();
    }

    fn copy_selected(&mut self, cut: bool) {
        let mut path = [0u8; PATH_CAP];
        let has_row = self.row_at(self.sel).is_some();
        let len = self.item_path(self.sel, &mut path);

        if let Err(why) = clip::copy_guard(self.disk, has_row, len.is_some()) {
            self.status = why;
            return;
        }
        let Some(len) = len else { return };
        self.clip = [0u8; PATH_CAP];
        self.clip[..len].copy_from_slice(&path[..len]);
        self.clip_len = len;
        self.clip_valid = true;
        self.clip_cut = cut;
        self.status = clip::copied_note(cut);
        self.menu.close();
    }

    fn clip_name(&self) -> &str {
        let bytes = &self.clip[..self.clip_len];
        let mut start = 0;

        for i in 0..bytes.len() {
            if bytes[i] == b'/' {
                start = i + 1;
            }
        }
        core::str::from_utf8(&bytes[start..]).unwrap_or("")
    }

    fn paste(&mut self, port: u64) {
        if let Err(why) = clip::paste_guard(self.clip_valid, self.disk) {
            self.status = why;
            self.menu.close();
            return;
        }
        let name = self.clip_name();
        let mut dst = [0u8; PATH_CAP];
        let Some(dst_len) = unique_dest(self.path(), name, &mut dst) else {
            self.status = "目标名称过长";
            return;
        };
        let src = core::str::from_utf8(&self.clip[..self.clip_len]).unwrap_or("");
        let out = core::str::from_utf8(&dst[..dst_len]).unwrap_or("");
        /* A folder cannot be put inside itself. Without this, pasting a copied
         * folder while standing inside it made copy_tree() create the new
         * folder in the source, then read the source again and find that new
         * folder as another item to copy: eight levels of nesting and eight
         * copies of every file, from one paste. A cut/move into its own subtree
         * is just as bad (the directory ends up with no path back). */
        if let Some(st) = fs::stat(src) {
            if st.mode == fs::MODE_DIR && pathbar::inside(src, out) {
                self.status = "不能把文件夹放进它自己里面";
                self.menu.close();
                return;
            }
        }
        let code = if self.clip_cut {
            fs::rename_code(src, out)
        } else {
            if copy_tree(src, out, 0) { 0 } else { -1 }
        };
        if code == 0 {
            self.status = if self.clip_cut { fsmsg::move_note(0) } else { "已复制" };
            if self.clip_cut {
                self.clip_valid = false;
            }
            self.refresh(port);
        } else {
            self.status = if self.clip_cut {
                /* 跨卷（EXDEV）和「后端不支持 rename」是两条不同的出路，
                 * 别再共用一句「目标已存在或文件系统不支持」。 */
                fsmsg::move_note(code)
            } else {
                "复制失败：目标已存在或空间不足"
            };
        }
        self.menu.close();
    }

    fn sort_keep(&mut self, field: u8) {
        let mut keep = [0u8; 57];
        let mut keep_len = 0usize;

        if let Some(r) = self.current() {
            keep_len = r.name().len().min(keep.len());
            keep[..keep_len].copy_from_slice(&r.name().as_bytes()[..keep_len]);
        }
        if self.sort == field {
            self.sort_asc = !self.sort_asc;
        } else {
            self.sort = field;
            self.sort_asc = true;
        }
        self.rebuild_display();
        if keep_len > 0 {
            if let Ok(name) = core::str::from_utf8(&keep[..keep_len]) {
                if let Some(i) = self.find_row(name) {
                    self.sel = i;
                }
            }
        }
        self.show_selected();
        self.status = sort_status(self.sort, self.sort_asc);
    }

    fn sort_next(&mut self) {
        let field = (self.sort + 1) % 3;
        self.sort_asc = true;
        self.sort_keep(field);
    }

    fn toggle_view(&mut self) {
        self.view_mode = if self.view_mode == VIEW_DETAILS { VIEW_ICONS } else { VIEW_DETAILS };
        self.offset = 0;
        self.free_scroll = false;
        self.show_selected();
        self.status = if self.view_mode == VIEW_ICONS {
            "大图标视图"
        } else {
            "详细信息视图"
        };
    }

    /// The address bar has focus. Backspace edits (it must NOT run `up()`:
    /// that is what made it feel like a label with a trap in it), Enter
    /// navigates, Esc puts the field back as it was.
    fn path_key(&mut self, key: u32, port: u64) {
        match key {
            KEY_ESC => {
                self.pbar.clear();
                self.pbar_focus = false;
                self.status = "已放弃输入路径";
            }
            KEY_ENTER => self.path_commit(port),
            KEY_LEFT => {
                if self.pbar.left() {
                    self.status = "输入路径后按 Enter";
                }
            }
            KEY_RIGHT => {
                if self.pbar.right() {
                    self.status = "输入路径后按 Enter";
                }
            }
            KEY_HOME => {
                if self.pbar.home() {
                    self.status = "输入路径后按 Enter";
                }
            }
            KEY_END => {
                if self.pbar.end() {
                    self.status = "输入路径后按 Enter";
                }
            }
            KEY_BACK => {
                if self.pbar.back() {
                    self.status = "输入路径后按 Enter";
                }
            }
            KEY_DELETE => {
                if self.pbar.del() {
                    self.status = "输入路径后按 Enter";
                }
            }
            _ => {
                let Some(c) = char::from_u32(key) else { return };
                if c.is_control() {
                    return;
                }
                let mut enc = [0u8; 4];
                let bytes = c.encode_utf8(&mut enc);

                if !self.pbar.insert(bytes) {
                    self.status = "路径太长，最多 127 字节";
                }
            }
        }
    }

    /// 把当前目录填进地址栏并接管键盘。用的是 `path` 的一份拷贝而不是
    /// `self.path()`：`pbar.start()` 要可变借用同一份状态。
    fn addr_begin(&mut self) {
        let mut cur = [0u8; PATH_CAP];
        let n = if self.disk { self.path_len.min(PATH_CAP - 1) } else { 0 };

        if n > 0 {
            cur[..n].copy_from_slice(&self.path[..n]);
        } else {
            cur[0] = b'/';
        }
        let cur = core::str::from_utf8(&cur[..n.max(1)]).unwrap_or("/");

        self.pbar.start(cur);
        self.pbar_focus = true;
        self.status = "输入路径后按 Enter";
    }

    /// Take what was typed into the address bar to the file system. The
    /// target has to exist and be a directory: a typo must say so instead of
    /// showing an empty list as if the directory existed.
    fn path_commit(&mut self, port: u64) {
        let cur = if self.disk { self.path() } else { "/" };
        let mut p = [0u8; PATH_CAP];
        let Some(n) = pathbar::resolve(cur, self.pbar.text(), &mut p) else {
            self.status = "路径为空或含非法字符";
            return;
        };
        let Ok(target) = core::str::from_utf8(&p[..n]) else {
            self.status = "路径不是有效的 UTF-8";
            return;
        };
        match fs::stat(target) {
            Some(st) if st.mode == fs::MODE_DIR => {
                self.pbar_focus = false;
                self.pbar.clear();
                self.go(View::disk_path(p, n), port);
            }
            Some(_) => {
                /* A file, not a folder: say which, the user may have opened
                 * by habit and only the last segment is wrong. */
                self.status = "这是一个文件，不是文件夹";
            }
            None => self.status = "没有这个目录",
        }
    }

    fn search_key(&mut self, key: u32) {
        match key {
            KEY_ESC => {
                self.filter_len = 0;
                self.filter_focus = false;
                self.rebuild_display();
                self.show_selected();
            }
            KEY_ENTER => self.filter_focus = false,
            KEY_BACK => {
                if self.filter_len > 0 {
                    /* 退格删一个字符，不是一个字节：键盘送来的是 Unicode
                     * 标量值，"中文"占三个字节，按字节删会在词尾留下半个
                     * 字符——`filter_str()` 于是读出空串（框看着是空的），
                     * 而 `filter_len>0` 还在拿那几个字节过滤，列表报「没有
                     * 匹配项」。规则和地址栏共用 pathbar::drop_last。 */
                    let d = pathbar::drop_last(&self.filter, self.filter_len);

                    self.filter_len -= d;
                    self.rebuild_display();
                    /* New needle, new first match: leaving the selection and
                     * the scroll offset alone showed matches from wherever
                     * the list happened to be scrolled to instead of the
                     * first one. */
                    self.sel = 0;
                    self.show_selected();
                }
            }
            _ => {
                let Some(c) = char::from_u32(key) else { return };
                if c.is_control() {
                    return;
                }
                let mut enc = [0u8; 4];
                let bytes = c.encode_utf8(&mut enc).as_bytes();
                if self.filter_len + bytes.len() <= DIALOG_CAP {
                    self.filter[self.filter_len..self.filter_len + bytes.len()]
                        .copy_from_slice(bytes);
                    self.filter_len += bytes.len();
                    self.rebuild_display();
                    self.sel = 0;
                    self.show_selected();
                } else {
                    /* 以前这里什么都不说：搜索框装到 64 字节以后继续打字
                     * 就静默丢掉，以为输入法坏了。 */
                    self.status = "搜索词太长，最多 64 字节";
                }
            }
        }
    }

    fn modal_key(&mut self, key: u32, port: u64) {
        match self.modal {
            MODAL_RENAME | MODAL_NEWFILE | MODAL_NEWFOLDER => match key {
                KEY_ESC => self.modal = MODAL_NONE,
                KEY_ENTER => self.modal_confirm(port),
                KEY_BACK => {
                    if self.modal_len > 0 {
                        /* 删一个字符，不是一个字节——和地址栏、搜索框同一条
                         * 规则。中文名字退一格只掉最后一个字节时，词尾留下
                         * 半个字符，确认时 `from_utf8` 读出空串，一个正常的
                         * 改名被报成「名称不能为空」。 */
                        let d = pathbar::drop_last(&self.modal_buf, self.modal_len);

                        self.modal_len -= d;
                        self.modal_fresh = false;
                    }
                }
                _ => {
                    let Some(c) = char::from_u32(key) else { return };
                    if c.is_control() || c == '/' {
                        return;
                    }
                    if self.modal_fresh {
                        self.modal_len = 0;
                        self.modal_fresh = false;
                    }
                    let mut enc = [0u8; 4];
                    let bytes = c.encode_utf8(&mut enc).as_bytes();
                    if self.modal_len + bytes.len() <= DIALOG_CAP {
                        self.modal_buf[self.modal_len..self.modal_len + bytes.len()]
                            .copy_from_slice(bytes);
                        self.modal_len += bytes.len();
                    } else {
                        /* 和搜索框一样：装不下时说一声，不要让用户以为
                         * 键盘输入丢了。 */
                        self.status = "名称太长，最多 64 字节";
                    }
                }
            },
            MODAL_DELETE => {
                if key == KEY_ENTER {
                    let path = core::str::from_utf8(&self.modal_path[..self.modal_path_len])
                        .unwrap_or("");
                    self.status = fsmsg::delete_note(delete_tree(path, 0));
                    self.modal = MODAL_NONE;
                    self.refresh(port);
                } else if key == KEY_ESC {
                    self.modal = MODAL_NONE;
                }
            }
            MODAL_PROPS => {
                if key == KEY_ENTER || key == KEY_ESC {
                    self.modal = MODAL_NONE;
                }
            }
            _ => {}
        }
    }

    fn modal_confirm(&mut self, port: u64) {
        if self.modal_len == 0 {
            self.status = "名称不能为空";
            return;
        }
        let name = core::str::from_utf8(&self.modal_buf[..self.modal_len]).unwrap_or("");
        let mut target = [0u8; PATH_CAP];
        let Some(len) = join(self.path(), name, &mut target) else {
            self.status = "路径过长";
            return;
        };
        let target_s = core::str::from_utf8(&target[..len]).unwrap_or("");
        let ok = match self.modal {
            MODAL_RENAME => {
                let from = core::str::from_utf8(&self.modal_path[..self.modal_path_len])
                    .unwrap_or("");
                /* rename(2) 是替换语义：目标名已经存在时内核会把它挪走，
                 * 在图形界面里这等于「打错一个名字就删掉另一个文件」，而
                 * 以前这里只说一句「已重命名」。名字被占用时退回模态框
                 * 让用户改名；唯一放行的替换是「只改大小写」——大小写不
                 * 敏感卷上 stat() 找到的就是同一个目录项，那是重命名本身
                 * 而不是覆盖。 */
                let leaf = from.rsplit('/').next().unwrap_or(from);
                if cmp_name(name, leaf) != core::cmp::Ordering::Equal
                    && fs::lstat(target_s).is_some()
                {
                    self.status = fsmsg::rename_note(fsmsg::EEXIST);
                    return;
                }
                let code = fs::rename_code(from, target_s);

                if code != 0 {
                    /* 原因分开说：跨卷 / 后端不支持 rename / 只读，三种情况
                     * 用户的下一步完全不同（改用复制 / 换目标卷 / 换目标盘）。 */
                    self.status = fsmsg::rename_note(code);
                    return;
                }
                true
            }
            MODAL_NEWFILE => {
                if fs::lstat(target_s).is_some() {
                    self.status = fsmsg::newfile_note(fsmsg::EEXIST);
                    return;
                }
                match fs::open(target_s, true) {
                    Some(fd) => {
                        fs::close(fd);
                        true
                    }
                    None => {
                        self.status = fsmsg::newfile_note(-1);
                        return;
                    }
                }
            }
            MODAL_NEWFOLDER => {
                let code = fs::mkdir_code(target_s);

                if code != 0 {
                    /* 内核现在会把「名字已存在」和「只读卷」分开回码
                     * （SVC_EEXIST / SVC_EROFS，见 kernel/trap.c:sys_fs_mkdir
                     * 与 SYS_MKDIR 的帮助行），文案见 apps/src/fsmsg.rs。 */
                    self.status = fsmsg::mkdir_note(code);
                    return;
                }
                true
            }
            _ => false,
        };
        if ok {
            self.status = match self.modal {
                MODAL_RENAME => fsmsg::rename_note(0),
                MODAL_NEWFILE => fsmsg::newfile_note(0),
                _ => fsmsg::mkdir_note(0),
            };
            self.modal = MODAL_NONE;
            self.refresh(port);
        } else {
            self.status = "操作失败：文件系统不支持";
        }
    }

    fn menu_action(&mut self, action: u16, port: u64) {
        match action {
            1 => self.open_selected(port),
            2 => self.copy_selected(false),
            3 => self.copy_selected(true),
            4 => self.paste(port),
            5 => self.rename_begin(),
            6 => self.delete_begin(),
            7 => self.new_folder_begin(),
            8 => self.properties_begin(),
            9 => self.new_file_begin(),
            10 => self.refresh(port),
            11 => self.sort_keep(SORT_NAME),
            12 => self.sort_keep(SORT_SIZE),
            13 => self.sort_keep(SORT_TYPE),
            14 => {
                self.sort_asc = !self.sort_asc;
                self.rebuild_display();
                self.show_selected();
                self.status = sort_status(self.sort, self.sort_asc);
            }
            15 => self.toggle_view(),
            _ => {}
        }
    }
}

/* ---- small helpers ----------------------------------------------------- */

fn contains_ci(hay: &str, needle: &[u8]) -> bool {
    let h = hay.as_bytes();

    if needle.is_empty() {
        return true;
    }
    if needle.len() > h.len() {
        return false;
    }
    let mut i = 0;
    while i + needle.len() <= h.len() {
        let mut k = 0;
        let mut ok = true;
        while k < needle.len() {
            if lower(h[i + k]) != lower(needle[k]) {
                ok = false;
                break;
            }
            k += 1;
        }
        if ok {
            return true;
        }
        i += 1;
    }
    false
}

fn lower(b: u8) -> u8 {
    if b >= b'A' && b <= b'Z' { b + 32 } else { b }
}

fn cmp_name(a: &str, b: &str) -> core::cmp::Ordering {
    let (a, b) = (a.as_bytes(), b.as_bytes());
    let n = if a.len() < b.len() { a.len() } else { b.len() };

    for i in 0..n {
        let x = lower(a[i]);
        let y = lower(b[i]);

        if x != y {
            return x.cmp(&y);
        }
    }
    a.len().cmp(&b.len())
}

fn join(base: &str, name: &str, out: &mut [u8; PATH_CAP]) -> Option<usize> {
    let mut len = base.len();

    if len >= PATH_CAP || base.as_bytes().contains(&0) || name.as_bytes().contains(&0) {
        return None;
    }
    out[..len].copy_from_slice(base.as_bytes());
    if len > 1 {
        if len + 1 >= PATH_CAP {
            return None;
        }
        out[len] = b'/';
        len += 1;
    }
    let n = name.len();
    if len + n >= PATH_CAP {
        return None;
    }
    out[len..len + n].copy_from_slice(name.as_bytes());
    Some(len + n)
}

/// Pick a free name in `dir`: "name", then "name (2)", "name (3)"...
fn unique_dest(dir: &str, name: &str, out: &mut [u8; PATH_CAP]) -> Option<usize> {
    let mut len = join(dir, name, out)?;
    if fs::lstat(core::str::from_utf8(&out[..len]).unwrap_or("")).is_none() {
        return Some(len);
    }
    for n in 2u32..100u32 {
        let mut name2 = [0u8; DIALOG_CAP];
        let Some(m) = pathbar::numbered(name, n, &mut name2) else {
            continue;
        };
        let nm = core::str::from_utf8(&name2[..m]).unwrap_or("");
        len = join(dir, nm, out)?;
        if fs::lstat(core::str::from_utf8(&out[..len]).unwrap_or("")).is_none() {
            return Some(len);
        }
    }
    None
}

fn copy_file(src: &str, dst: &str) -> bool {
    if src == dst {
        return false;
    }
    let Some(sf) = fs::open(src, false) else { return false };
    /* The destination is emptied by O_TRUNC inside open(), so pasting a short
     * file over a longer one no longer keeps the old tail, and the entry is
     * still there if the open fails (an unlink-first version lost it). */
    let Some(df) = fs::open_flags(dst, fs::CREATE | fs::TRUNC) else {
        fs::close(sf);
        return false;
    };
    let mut buf = [0u8; COPY_BUF];
    let mut total = 0u64;
    let mut ok = true;

    loop {
        let n = fs::read(sf, &mut buf);
        if n < 0 {
            ok = false;
            break;
        }
        if n == 0 {
            break;
        }
        total += n as u64;
        if total > COPY_MAX {
            ok = false;
            break;
        }
        let mut off = 0usize;
        while off < n as usize {
            let w = fs::write(df, &buf[off..n as usize]);
            if w <= 0 {
                ok = false;
                break;
            }
            off += w as usize;
        }
        if !ok {
            break;
        }
    }
    fs::close(sf);
    fs::close(df);
    if !ok {
        let _ = fs::unlink(dst);
    }
    ok
}

fn copy_tree(src: &str, dst: &str, depth: u8) -> bool {
    if depth > COPY_DEPTH {
        return false;
    }
    /* A symlink is copied by recreating the link with the same stored target,
     * never by following it: copying a link to a folder must not duplicate
     * the whole target tree, and a dangling link still copies as a link. */
    let Some(ls) = fs::lstat(src) else { return false };
    if ls.mode == fs::MODE_LINK {
        let mut target = [0u8; 256];
        let n = fs::readlink(src, &mut target);
        if n <= 0 {
            return false;
        }
        let Ok(t) = core::str::from_utf8(&target[..n as usize]) else { return false };
        return fs::symlink(t, dst) == 0;
    }
    let Some(st) = fs::stat(src) else { return false };
    if st.mode != fs::MODE_DIR {
        return copy_file(src, dst);
    }
    if !fs::mkdir(dst) {
        return false;
    }
    let Some(fd) = fs::opendir(src) else {
        let _ = delete_tree(dst, depth);
        return false;
    };
    let mut ok = true;

    loop {
        let Some(item) = fs::readdir(fd) else {
            ok = false;
            break;
        };
        let Some(entry) = item else { break };
        let name = entry.name();
        if name == "." || name == ".." {
            continue;
        }
        let mut cs = [0u8; PATH_CAP];
        let mut cd = [0u8; PATH_CAP];
        let Some(csl) = join(src, name, &mut cs) else {
            ok = false;
            break;
        };
        let Some(cdl) = join(dst, name, &mut cd) else {
            ok = false;
            break;
        };
        let s = core::str::from_utf8(&cs[..csl]).unwrap_or("");
        let d = core::str::from_utf8(&cd[..cdl]).unwrap_or("");
        if !copy_tree(s, d, depth + 1) {
            ok = false;
            break;
        }
    }
    fs::close(fd);
    if !ok {
        /* This level's directory was created by us and nothing else claims it
         * yet: an abort halfway down used to leave a tree truncated at the
         * first failure (a folder that looks copied until the missing half is
         * noticed). Remove what was written and leave the source alone. */
        let _ = delete_tree(dst, depth);
    }
    ok
}

/* Recursive delete. Returns 0 when the whole tree is gone, otherwise the
 * kernel's reason for the *first* item that refused (see
 * `fsmsg::delete_note`). It used to return a bool, which threw that reason
 * away: "directory not empty", "read-only volume", "the program tree" and
 * "still open" all arrived at the status bar as one sentence. */
fn delete_tree(path: &str, depth: u8) -> i64 {
    if depth > COPY_DEPTH {
        return -1;
    }
    /* lstat first: deleting a symlink removes only the link itself. Using
     * stat here followed a link-to-folder and recursively erased everything
     * inside the target. */
    let Some(ls) = fs::lstat(path) else { return -1 };
    if ls.mode == fs::MODE_LINK {
        return fs::unlink_code(path);
    }
    let st = ls;
    if st.mode == fs::MODE_DIR {
        let Some(fd) = fs::opendir(path) else { return -1 };
        let mut code = 0;

        loop {
            let Some(item) = fs::readdir(fd) else {
                code = -1;
                break;
            };
            let Some(entry) = item else { break };
            let name = entry.name();
            if name == "." || name == ".." {
                continue;
            }
            let mut child = [0u8; PATH_CAP];
            let Some(len) = join(path, name, &mut child) else {
                code = -1;
                break;
            };
            let s = core::str::from_utf8(&child[..len]).unwrap_or("");
            let child_code = delete_tree(s, depth + 1);
            if child_code != 0 {
                /* 子项删不掉就停在这里：继续删兄弟项只会让「删了一半」更难
                 * 收拾，而用户要的是知道为什么删不掉。 */
                code = child_code;
                break;
            }
        }
        fs::close(fd);
        if code != 0 {
            return code;
        }
    }
    fs::unlink_code(path)
}

/* ---- geometry --------------------------------------------------------- */

fn btn_rect(i: u8) -> (i16, i16, i16, i16) {
    (8 + i as i16 * (ui::px(BTN_W) + 4), 8, ui::px(BTN_W), ui::px(BTN_H))
}

fn cmd_rect(i: usize) -> (i16, i16, i16, i16) {
    let mut x = 8;

    for j in 0..i {
        x += ui::px(CMD_W[j]) + 4;
    }
    (x, ui::px(TOOL_H) + 5, ui::px(CMD_W[i]), ui::px(BTN_H))
}

fn search_rect() -> (i16, i16, i16, i16) {
    (search_x(), ui::px(TOOL_H) + 5, search_w(), ui::px(BTN_H))
}

fn inside(r: (i16, i16, i16, i16), x: i32, y: i32) -> bool {
    x >= r.0 as i32
        && x < (r.0 + r.2) as i32
        && y >= r.1 as i32
        && y < (r.1 + r.3) as i32
}

fn sort_status(sort: u8, asc: bool) -> &'static str {
    match (sort, asc) {
        (SORT_SIZE, true) => "按大小升序",
        (SORT_SIZE, false) => "按大小降序",
        (SORT_TYPE, true) => "按类型升序",
        (SORT_TYPE, false) => "按类型降序",
        (_, true) => "按名称升序",
        (_, false) => "按名称降序",
    }
}

fn nav_group_label(g: u8) -> &'static str {
    match g {
        explorer::GROUP_QUICK => ui::l("快速访问", "Quick access"),
        explorer::GROUP_PC => ui::l("此电脑", "This PC"),
        _ => ui::l("系统位置", "System"),
    }
}

fn nav_label(id: u8) -> &'static str {
    match id {
        explorer::ITEM_HOME => ui::l("主页", "Home"),
        explorer::ITEM_DESKTOP => ui::l("桌面", "Desktop"),
        explorer::ITEM_DOWNLOADS => ui::l("下载", "Downloads"),
        explorer::ITEM_DOCUMENTS => ui::l("文档", "Documents"),
        explorer::ITEM_PICTURES => ui::l("图片", "Pictures"),
        explorer::ITEM_MUSIC => ui::l("音乐", "Music"),
        explorer::ITEM_VIDEOS => ui::l("视频", "Videos"),
        explorer::ITEM_ROOT => ui::l("系统盘 (/)", "System (/)"),
        explorer::ITEM_DISK0 => ui::l("本地磁盘 0", "Disk 0"),
        explorer::ITEM_DISK1 => ui::l("本地磁盘 1", "Disk 1"),
        explorer::ITEM_DISK2 => ui::l("本地磁盘 2", "Disk 2"),
        explorer::ITEM_DISK3 => ui::l("本地磁盘 3", "Disk 3"),
        explorer::ITEM_MEDIA => ui::l("媒体", "Media"),
        explorer::ITEM_APPS => ui::l("应用", "Apps"),
        explorer::ITEM_DEVICES => ui::l("设备", "Devices"),
        explorer::ITEM_PROCESSES => ui::l("进程", "Processes"),
        explorer::ITEM_PROGRAMS => ui::l("程序", "Programs"),
        _ => ui::l("元数据", "Meta"),
    }
}

fn virt_label(dir: u8) -> &'static str {
    match dir {
        0 => ui::l("应用", "Apps"),
        1 => ui::l("设备", "Devices"),
        2 => ui::l("进程", "Processes"),
        _ => ui::l("程序", "Programs"),
    }
}

fn nav_color(id: u8) -> u32 {
    match id {
        explorer::ITEM_HOME | explorer::ITEM_DESKTOP | explorer::ITEM_DOWNLOADS
        | explorer::ITEM_DOCUMENTS | explorer::ITEM_PICTURES | explorer::ITEM_MUSIC
        | explorer::ITEM_VIDEOS | explorer::ITEM_MEDIA => ui::warn(),
        explorer::ITEM_APPS | explorer::ITEM_PROGRAMS => ui::accent(),
        explorer::ITEM_DEVICES => ui::good(),
        explorer::ITEM_PROCESSES => ui::warn(),
        _ => ui::dim(),
    }
}

fn nav_rows_for(st: &State) -> ([explorer::NavRow; explorer::NAV_MAX], usize) {
    let mut rows = [explorer::NavRow::Header(0); explorer::NAV_MAX];
    let n = explorer::nav_rows(&st.nav_open, &mut rows);
    (rows, n)
}

fn nav_visible_count() -> usize {
    let bottom = ui::ch() - ui::px(STATUS_H) - 2;
    let room = bottom - ui::px(NAV_TOP);
    if room <= 0 {
        1
    } else {
        (room / ui::px(NAV_PITCH)).max(1) as usize
    }
}

fn nav_clamp_scroll(scroll: usize, total: usize) -> usize {
    let vis = nav_visible_count();
    let max = total.saturating_sub(vis);
    if scroll > max { max } else { scroll }
}

fn nav_rect(vis_i: usize) -> (i16, i16, i16, i16) {
    (8, ui::px(NAV_TOP) + vis_i as i16 * ui::px(NAV_PITCH),
     nav_w() - 16, ui::px(NAV_ROW_H))
}

/* A destination glyph for the navigation pane. Each row used to start with the
 * same 8x8 rounded square, so the only thing telling the eight destinations
 * apart was the colour - and the colour also carried the kind of thing the row
 * pointed at, which made two different questions look like one. Drawn from the
 * same axis-aligned primitives the rest of the window uses, in a px(14) box
 * (10 px at the desktop's 700 UI scale), with every offset a tenth of the box
 * so the shapes do not collapse into each other when `px()` rounds down. */
fn nav_glyph(w: &mut wm::Win, x: i16, y: i16, id: u8, c: u32) {
    let g = ui::px(14);
    let at = |t: i16| -> i16 { y + g * t / 10 };
    let cx = x + g / 2;

    match id {
        explorer::ITEM_HOME => {
            w.round_frame(x, at(3), g, at(9) - at(3), 1, c);
            w.fill(cx - 1, at(1), 2, at(3) - at(1), c);
        }
        explorer::ITEM_DESKTOP => {
            w.round_frame(x, y, g, at(7) - y, 1, c);
            w.fill(cx - 1, at(7), 2, 2, c);
            w.fill(x + g * 2 / 10, at(9), g * 6 / 10, 1, c);
        }
        explorer::ITEM_DOWNLOADS => {
            w.fill(cx - 1, y + 1, 2, g * 5 / 10, c);
            w.fill(x + g * 2 / 10, at(7), g * 6 / 10, 2, c);
        }
        explorer::ITEM_DOCUMENTS => {
            w.round_frame(x + 1, at(1), g - 2, at(9) - at(1), 1, c);
            w.fill(x + g * 3 / 10, at(4), g * 4 / 10, 1, c);
        }
        explorer::ITEM_PICTURES => {
            w.round_frame(x, at(2), g, at(9) - at(2), 1, c);
            w.fill(x + g * 3 / 10, at(6), g * 3 / 10, g * 2 / 10, c);
        }
        explorer::ITEM_MUSIC => {
            w.fill(x + g * 6 / 10, at(1), 2, at(7) - at(1), c);
            w.fill(x + g * 3 / 10, at(7), g * 4 / 10, 2, c);
        }
        explorer::ITEM_VIDEOS => {
            w.fill(x + g * 3 / 10, at(3), g * 4 / 10, 1, c);
            w.fill(x + g * 3 / 10, at(5), g * 5 / 10, 1, c);
            w.fill(x + g * 3 / 10, at(7), g * 4 / 10, 1, c);
        }
        explorer::ITEM_ROOT | explorer::ITEM_DISK0 | explorer::ITEM_DISK1
        | explorer::ITEM_DISK2 | explorer::ITEM_DISK3 => {
            w.round_frame(x, at(2), g, at(8) - at(2), 1, c);
            w.fill(x + g * 2 / 10, at(5), g * 6 / 10, 2, c);
        }
        explorer::ITEM_MEDIA => {
            w.fill(x, y + 2, g * 5 / 10, 3, c);
            w.round_fill(x, at(4), g, at(9) - at(4), 1, c);
        }
        explorer::ITEM_APPS => {
            let t = g * 4 / 10;
            let s = g * 5 / 10;
            w.fill(x, y, t, t, c);
            w.fill(x + s, y, t, t, c);
            w.fill(x, y + s, t, t, c);
            w.fill(x + s, y + s, t, t, c);
        }
        explorer::ITEM_DEVICES => {
            w.round_frame(x, at(1), g, at(7) - at(1), 1, c);
            w.fill(x + g * 2 / 10, at(9), g * 6 / 10, 1, c);
        }
        explorer::ITEM_PROCESSES => {
            w.fill(x + 1, at(3), 2, at(9) - at(3), c);
            w.fill(cx - 1, at(1), 2, at(9) - at(1), c);
            w.fill(x + g - 3, at(5), 2, at(9) - at(5), c);
        }
        explorer::ITEM_PROGRAMS => {
            w.round_frame(x, at(1), g, at(9) - at(1), 1, c);
            w.fill(x + 1, at(3), g - 2, 1, c);
        }
        _ => {
            w.round_frame(x, at(1), g, at(9) - at(1), 1, c);
            w.fill(x + g * 4 / 10, at(4), g * 4 / 10, 1, c);
            w.fill(x + g * 4 / 10, at(6), g * 3 / 10, 1, c);
        }
    }
}

fn kind_label(st: &State, r: &Row) -> &'static str {
    if st.disk {
        if r.link {
            ui::l("符号链接", "Symbolic link")
        } else if r.kind == fs::MODE_DIR as u8 {
            ui::l("文件夹", "Folder")
        } else if openwith::is_exe(r.name()) {
            ui::l("应用程序", "Application")
        } else if openwith::ext_is(r.name(), "pdf") {
            ui::l("PDF 文档", "PDF document")
        } else if openwith::app_for(r.name()).is_some() {
            if is_video_name(r.name()) {
                ui::l("视频", "Video")
            } else {
                ui::l("图片", "Picture")
            }
        } else if ext_in(r.name(), &["txt", "md", "log", "cfg", "ini", "json", "toml", "rs", "c", "h"]) {
            ui::l("文本文档", "Text document")
        } else if ext_in(r.name(), &["zip", "gz", "tar", "xz", "7z", "rar"]) {
            ui::l("压缩文件", "Archive")
        } else if ext_in(r.name(), &["mp3", "wav", "flac", "ogg", "m4a"]) {
            ui::l("音频", "Audio")
        } else {
            ui::l("文件", "File")
        }
    } else {
        match r.kind {
            sinfo::KIND_APP => ui::l("应用", "App"),
            sinfo::KIND_DEV => ui::l("设备", "Device"),
            sinfo::KIND_EXE => ui::l("程序", "Program"),
            _ => ui::l("虚拟", "Virtual"),
        }
    }
}

fn ext_in(name: &str, exts: &[&str]) -> bool {
    for e in exts {
        if openwith::ext_is(name, e) {
            return true;
        }
    }
    false
}

/// Type column text for one row. Symlinks show their target inline
/// ("符号链接 → target") so the link and the file it points at are visibly
/// different entries, and a dangling link says so.
fn kind_buf<'a>(st: &State, r: &Row, buf: &'a mut ui::Buf) -> &'a str {
    if st.disk && r.link {
        buf.s(kind_label(st, r));
        if r.tlen > 0 {
            buf.s(" → ").s(r.target());
        }
        if r.dangling {
            buf.s(ui::l("（目标不存在）", " (missing target)"));
        }
        buf.str()
    } else {
        kind_label(st, r)
    }
}

fn is_video_name(name: &str) -> bool {
    ext_in(name, &["avi", "mjpeg", "mjpg"])
}

fn short_tag(st: &State, r: &Row) -> &'static str {
    if st.disk {
        if r.link {
            return "LNK";
        }
        if r.kind == fs::MODE_DIR as u8 {
            return "DIR";
        }
        if openwith::is_exe(r.name()) {
            return "EXE";
        }
        if openwith::ext_is(r.name(), "pdf") {
            return "PDF";
        }
        if openwith::app_for(r.name()).is_some() {
            return if is_video_name(r.name()) { "VID" } else { "IMG" };
        }
        if ext_in(r.name(), &["txt", "md", "log", "cfg", "ini", "json", "toml", "rs", "c", "h"]) {
            return "TXT";
        }
        if ext_in(r.name(), &["zip", "gz", "tar", "xz", "7z", "rar"]) {
            return "ZIP";
        }
        if ext_in(r.name(), &["mp3", "wav", "flac", "ogg", "m4a"]) {
            return "AUD";
        }
        "FILE"
    } else {
        match r.kind {
            sinfo::KIND_APP => "APP",
            sinfo::KIND_DEV => "DEV",
            sinfo::KIND_EXE => "EXE",
            _ => "SYS",
        }
    }
}

fn icon_color(st: &State, r: &Row) -> u32 {
    if st.disk {
        if r.link {
            if r.dangling { ui::danger() } else { ui::link_color() }
        } else if r.kind == fs::MODE_DIR as u8 {
            ui::warn()
        } else if openwith::is_exe(r.name()) {
            ui::accent()
        } else if openwith::ext_is(r.name(), "pdf") {
            ui::danger()
        } else if openwith::app_for(r.name()).is_some() {
            ui::good()
        } else if ext_in(r.name(), &["zip", "gz", "tar", "xz", "7z", "rar"]) {
            ui::warn()
        } else {
            ui::dim()
        }
    } else {
        match r.kind {
            sinfo::KIND_APP | sinfo::KIND_EXE => ui::accent(),
            sinfo::KIND_DEV => ui::good(),
            _ => ui::dim(),
        }
    }
}

fn size_label<'a>(st: &State, r: &Row, buf: &'a mut [u8; 16]) -> &'a str {
    if st.disk {
        if r.link || r.kind == fs::MODE_DIR as u8 {
            "—"
        } else {
            ui::fmt_size(r.size, buf)
        }
    } else {
        match r.kind {
            sinfo::KIND_APP | sinfo::KIND_EXE => ui::fmt_size(r.size, buf),
            _ => "—",
        }
    }
}

fn visible_rows(st: &State) -> usize {
    let room = ui::ch() - list_y() - ui::px(STATUS_H);
    let n = if room <= 0 { 1 } else { (room / ui::px(ROW_H)) as usize };

    if n > st.dn { st.dn } else { n }
}

fn visible_grid_rows() -> usize {
    let room = ui::ch() - grid_y() - ui::px(STATUS_H);
    let cell_h = grid_cell_h();
    if room <= 0 || cell_h <= 0 {
        1
    } else {
        (room / cell_h).max(1) as usize
    }
}

fn grid_at(st: &State, x: i32, y: i32) -> Option<usize> {
    explorer::grid_hit(
        x, y, list_x(), grid_y(), grid_cell_w(), grid_cell_h(),
        explorer::GRID_COLS, visible_grid_rows(), st.offset, st.dn,
    )
}

#[derive(Clone, Copy, PartialEq)]
enum Hit {
    None,
    Btn(u8),
    Crumb(usize),
    Cmd(usize),
    Search,
    Addr,
    Col(u8),
    Row(usize),
    Nav(usize),
}

fn addr_crumb_layout(st: &State) -> ([usize; pathbar::MAX_CRUMBS], usize, bool) {
    let mut pref = [0usize; pathbar::MAX_CRUMBS];
    if !st.disk {
        return (pref, 0, false);
    }
    let n = pathbar::crumbs(st.path(), &mut pref);
    let mut total = 0i16;
    for k in 0..n {
        let label = if k == 0 {
            ui::l("系统盘", "System")
        } else {
            pathbar::crumb_label(st.path(), pref[k])
        };
        total += ui::width(label);
        if k + 1 < n {
            total += ui::width("  ›  ");
        }
    }
    let fits = total <= addr_w() - ui::px(16);
    (pref, n, fits)
}

fn addr_crumb_at(st: &State, x: i32) -> Option<usize> {
    let (pref, n, fits) = addr_crumb_layout(st);
    if !fits || n == 0 {
        return None;
    }
    let mut cx = addr_x() + ui::px(8);
    for k in 0..n {
        let label = if k == 0 {
            ui::l("系统盘", "System")
        } else {
            pathbar::crumb_label(st.path(), pref[k])
        };
        let w = ui::width(label);
        if x >= cx as i32 && x < (cx + w) as i32 {
            return Some(pref[k]);
        }
        cx += w;
        if k + 1 < n {
            cx += ui::width("  ›  ");
        }
    }
    None
}

fn hit_test(st: &State, x: i32, y: i32) -> Hit {
    for i in 0..4u8 {
        if inside(btn_rect(i), x, y) {
            return Hit::Btn(i);
        }
    }
    for i in 0..CMD_W.len() {
        if inside(cmd_rect(i), x, y) {
            return Hit::Cmd(i);
        }
    }
    if inside(search_rect(), x, y) {
        return Hit::Search;
    }
    /* The address field. Clicking a breadcrumb segment jumps to that folder;
     * clicking empty space in the field starts editing the full path. */
    if inside((addr_x(), ui::px(8), addr_w(), ui::px(BTN_H)), x, y) {
        if !st.pbar_focus {
            if let Some(pref) = addr_crumb_at(st, x) {
                return Hit::Crumb(pref);
            }
        }
        return Hit::Addr;
    }
    if st.view_mode == VIEW_DETAILS
        && x >= list_x() as i32
        && x < (list_x() + list_w()) as i32
        && y >= content_y() as i32
        && y < list_y() as i32
    {
        if x < type_x() as i32 {
            return Hit::Col(0);
        }
        if x < (size_r() - ui::px(72)) as i32 {
            return Hit::Col(1);
        }
        return Hit::Col(2);
    }
    let (_rows, total) = nav_rows_for(st);
    let vis = nav_visible_count();
    for vi in 0..vis {
        let slot = st.nav_scroll + vi;
        if slot >= total {
            break;
        }
        if inside(nav_rect(vi), x, y) {
            return Hit::Nav(slot);
        }
    }
    if st.view_mode == VIEW_ICONS {
        if let Some(pos) = grid_at(st, x, y) {
            return Hit::Row(pos);
        }
        return Hit::None;
    }
    for i in 0..visible_rows(st) {
        let y0 = list_y() + i as i16 * ui::px(ROW_H);

        if x >= list_x() as i32
            && x < (list_x() + list_w()) as i32
            && y >= y0 as i32
            && y < (y0 + ui::px(ROW_BODY)) as i32
        {
            return Hit::Row(st.offset + i);
        }
    }
    Hit::None
}

/* ---- painting --------------------------------------------------------- */

fn draw(w: &mut wm::Win, st: &mut State, accent: u32) {
    w.clear();
    w.fill(0, 0, ui::cw(), ui::ch(), ui::bg());

    /* Toolbar and command bar. */
    w.fill(0, 0, ui::cw(), ui::px(TOOL_H), ui::card_bg());
    w.fill(0, ui::px(TOOL_H) - 1, ui::cw(), 1, ui::line());
    w.fill(0, ui::px(TOOL_H), ui::cw(), ui::px(CMD_H), ui::card_bg());
    w.fill(0, ui::px(TOOL_H + CMD_H) - 1, ui::cw(), 1, ui::line());

    let labels = [
        ui::l("返回", "Back"),
        ui::l("前进", "Forward"),
        ui::l("上级", "Up"),
        ui::l("刷新", "Refresh"),
    ];
    let enabled = [st.pos > 0, st.pos + 1 < st.count, st.disk && st.path_len > 1, true];

    for i in 0..4u8 {
        let (bx, by, bw, bh) = btn_rect(i);
        let on = enabled[i as usize];

        if on && st.hover_btn == i as i8 {
            w.round_fill(bx, by, bw, bh, 6, ui::subtle());
        }
        let tw = ui::width(labels[i as usize]);

        w.text(bx + (bw - tw) / 2, by + 5,
               if on { ui::text() } else { ui::line() },
               labels[i as usize]);
    }

    /* Address bar: the full path, with the current segment in accent. While
     * it is being edited it shows what was typed and a caret, and the frame
     * takes the accent colour the same way the search field does. */
    w.round_fill(addr_x(), ui::px(8), addr_w(), ui::px(BTN_H),
                 ui::px(6) as u8, ui::bg());
    w.round_frame(addr_x(), ui::px(8), addr_w(), ui::px(BTN_H),
                  ui::px(6) as u8,
                  if st.pbar_focus { accent } else { ui::line() });
    if st.pbar_focus {
        let t = st.pbar.text();
        let tx = addr_x() + ui::px(8);

        w.text(tx, ui::px(13), ui::text(), ui::fit(t, addr_w() - ui::px(16)));
        if !st.pbar.select_all() {
            let cx = tx + ui::width(st.pbar.head());
            let cw = ui::char_adv('M');

            if cx + cw < addr_x() + addr_w() - ui::px(6) {
                w.fill(cx, ui::px(13), cw, 13, accent);
            }
        }
    } else if st.disk {
        let (pref, n, fits) = addr_crumb_layout(st);
        if fits && n > 0 {
            let mut cx = addr_x() + ui::px(8);
            for k in 0..n {
                let label = if k == 0 {
                    ui::l("系统盘", "System")
                } else {
                    pathbar::crumb_label(st.path(), pref[k])
                };
                let cw = ui::width(label);
                let col = if k + 1 == n { accent } else { ui::text() };

                w.text(cx, ui::px(13), col, label);
                cx += cw;
                if k + 1 < n {
                    let sep = "  ›  ";
                    w.text(cx, ui::px(13), ui::dim(), sep);
                    cx += ui::width(sep);
                }
            }
        } else {
            w.text(addr_x() + ui::px(8), ui::px(13), ui::text(),
                   ui::fit(st.path(), addr_w() - ui::px(16)));
        }
    } else {
        let mut ab = ui::Buf::new();
        ab.s(ui::l("此电脑", "This PC")).s("  ›  ").s(virt_label(st.dir));
        w.text(addr_x() + ui::px(8), ui::px(13), ui::text(),
               ui::fit(ab.str(), addr_w() - ui::px(16)));
    }

    let can_run = st.dn > 0
        && !st.disk
        && st.current().map(|r| r.kind == sinfo::KIND_APP || r.kind == sinfo::KIND_EXE)
            == Some(true);
    let verb = if can_run { ui::l("运行", "Run") } else { ui::l("打开", "Open") };
    let fill = if st.dn > 0 { accent } else { ui::line() };

    w.round_fill(open_x(), ui::px(8), open_w(), ui::px(BTN_H),
                 ui::px(6) as u8, fill);
    {
        let tw = ui::width(verb);

        w.text(open_x() + (open_w() - tw) / 2, ui::px(13),
               ui::on_color(fill), verb);
    }

    /* Command bar. New is the primary action, like Explorer's accent pill;
     * clipboard and file operations stay quiet until hovered. */
    for i in 0..CMD_W.len() {
        let (cx, cy, cw, ch) = cmd_rect(i);
        let enabled = match i {
            1 | 2 | 4 | 5 | 6 => st.dn > 0 && st.disk,
            3 => st.clip_valid && st.disk,
            _ => st.disk,
        };
        if i == 0 && enabled {
            w.round_fill(cx, cy, cw, ch, 5, accent);
            let tw = ui::width(CMD_LABELS[i]);
            w.text(cx + (cw - tw) / 2, cy + 5, ui::on_accent(), CMD_LABELS[i]);
            continue;
        }
        if enabled && st.hover_cmd == i as i8 {
            w.round_fill(cx, cy, cw, ch, 5, ui::subtle());
        }
        let tw = ui::width(CMD_LABELS[i]);
        w.text(cx + (cw - tw) / 2, cy + 5,
               if enabled { ui::text() } else { ui::line() }, CMD_LABELS[i]);
    }

    /* Search box. */
    let (sx, sy, sw, sh) = search_rect();

    w.round_fill(sx, sy, sw, sh, ui::px(6) as u8, ui::bg());
    w.round_frame(sx, sy, sw, sh, ui::px(6) as u8,
                  if st.filter_focus { accent } else { ui::line() });
    if st.filter_len == 0 && !st.filter_focus {
        w.text(sx + ui::px(8), sy + 5, ui::line(), ui::l("搜索当前文件夹", "Search"));
    } else {
        let f = st.filter_str();
        w.text(sx + ui::px(8), sy + 5, ui::text(),
               ui::fit(f, sw - ui::px(16)));
        if st.filter_focus {
            let cw = ui::char_adv('M');
            let cx = sx + ui::px(8) + ui::width(f);
            w.fill(cx, sy + 5, cw, 13, accent);
        }
    }

    /* Navigation pane: collapsible Home / Quick access / This PC / System
     * groups. Long groups scroll with the wheel instead of spilling past the
     * status bar. */
    w.fill(nav_w(), ui::px(TOOL_H + CMD_H), 1,
           ui::ch() - ui::px(TOOL_H + CMD_H) - ui::px(STATUS_H), ui::line());
    let cur = st.nav();
    let (rows, total) = nav_rows_for(st);
    let vis = nav_visible_count();
    st.nav_scroll = nav_clamp_scroll(st.nav_scroll, total);
    let first = st.nav_scroll;
    for vi in 0..vis {
        let slot = first + vi;
        if slot >= total {
            break;
        }
        let (nx, ny, nw, nh) = nav_rect(vi);
        match rows[slot] {
            explorer::NavRow::Header(g) => {
                if st.hover_nav == slot as i16 {
                    w.round_fill(nx, ny, nw, nh, 4, ui::subtle());
                }
                let open = st.nav_open[g as usize];
                w.text(nx + ui::px(6), ny + ui::px(3), ui::dim(),
                       if open { "▾" } else { "▸" });
                w.text(nx + ui::px(20), ny + ui::px(3), ui::dim(),
                       nav_group_label(g));
            }
            explorer::NavRow::Item(id) => {
                let sel = cur == Some(id);
                if sel {
                    w.round_fill(nx, ny, nw, nh, 5, ui::row_sel());
                    w.round_fill(nx, ny + 4, 3, nh - 8, 1, accent);
                } else if st.hover_nav == slot as i16 {
                    w.round_fill(nx, ny, nw, nh, 5, ui::subtle());
                }
                nav_glyph(w, nx + ui::px(10), ny + ui::px(3), id, nav_color(id));
                w.text(nx + ui::px(28), ny + ui::px(3),
                       if sel { ui::text() } else { ui::dim() },
                       ui::fit(nav_label(id), nw - ui::px(32)));
            }
        }
    }
    if total > vis {
        let track = (ui::ch() - ui::px(STATUS_H) - ui::px(NAV_TOP)).max(1) as usize;
        let bar_h = (track * vis / total).max(12) as i16;
        let bar_y = ui::px(NAV_TOP)
            + (track.saturating_sub(bar_h as usize) * st.nav_scroll
                / (total - vis).max(1)) as i16;
        w.fill(nav_w() - 4, bar_y, 2, bar_h, ui::line());
    }

    draw_content(w, st, accent);

    /* Status bar. */
    w.fill(0, ui::ch() - ui::px(STATUS_H), ui::cw(), 1, ui::line());
    w.text(12, ui::ch() - ui::px(STATUS_H) + 6, ui::dim(), st.status);
    {
        let mut cb = ui::Buf::new();

        if st.dn != st.n as usize && st.filter_len > 0 {
            cb.num(st.dn as u32).s(" / ");
        }
        cb.num(st.total as u32).s(" ").s(ui::l("项", "items"));
        if st.dn > 0 {
            cb.s("   ·   ").s(ui::l("已选择 1 项", "1 selected"));
        }
        cb.s("   ·   ")
            .s(if st.view_mode == VIEW_ICONS {
                ui::l("大图标", "Large icons")
            } else {
                ui::l("详细信息", "Details")
            });
        if st.clip_valid {
            cb.s("   ·   ").s(ui::l("剪贴板已就绪", "Clipboard ready"));
        }
        w.text(ui::cw() - 12 - ui::width(cb.str()),
               ui::ch() - ui::px(STATUS_H) + 6, ui::dim(), cb.str());
    }

    draw_modal(w, st, accent);
    st.menu.draw(w);
    w.invalidate();
}

fn draw_content(w: &mut wm::Win, st: &mut State, accent: u32) {
    if st.view_mode == VIEW_ICONS {
        draw_grid(w, st, accent);
    } else {
        draw_details(w, st, accent);
    }
}

fn draw_details(w: &mut wm::Win, st: &mut State, accent: u32) {
    let col_y = content_y();
    let mut hn = ui::Buf::new();

    hn.s(ui::l("名称", "Name"));
    if st.sort == SORT_NAME && st.dn > 0 {
        hn.s(if st.sort_asc { " ↑" } else { " ↓" });
    }
    w.text(name_x(), col_y + ui::px(2), ui::dim(), hn.str());
    let mut ht = ui::Buf::new();

    ht.s(ui::l("类型", "Type"));
    if st.sort == SORT_TYPE && st.dn > 0 {
        ht.s(if st.sort_asc { " ↑" } else { " ↓" });
    }
    w.text(type_x(), col_y + ui::px(2), ui::dim(), ht.str());
    {
        let mut hs = ui::Buf::new();
        hs.s(ui::l("大小", "Size"));
        if st.sort == SORT_SIZE && st.dn > 0 {
            hs.s(if st.sort_asc { " ↑" } else { " ↓" });
        }
        w.text(size_r() - ui::width(hs.str()), col_y + ui::px(2), ui::dim(), hs.str());
    }
    w.fill(list_x(), list_y() - 1, list_w(), 1, ui::line());

    let mut shown = visible_rows(st);
    if shown == 0 {
        w.text(list_x() + 8, list_y() + 10, ui::dim(), empty_label(st));
        return;
    }
    if !st.free_scroll {
        if st.sel < st.offset {
            st.offset = st.sel;
        }
        if st.sel >= st.offset + shown {
            st.offset = st.sel + 1 - shown;
        }
    }
    if st.offset + shown > st.dn {
        st.offset = st.dn.saturating_sub(shown);
    }
    shown = visible_rows(st);

    for i in 0..shown {
        let pos = st.offset + i;
        let Some(r) = st.row_at(pos) else { break };
        let y = list_y() + i as i16 * ui::px(ROW_H);
        let sel = pos == st.sel;

        if sel {
            w.round_fill(list_x(), y, list_w(), ui::px(ROW_BODY), 5, ui::row_sel());
            w.round_fill(list_x(), y + 4, 3, ui::px(ROW_BODY) - 8, 1, accent);
        } else if st.hover_row == pos as i16 {
            w.round_fill(list_x(), y, list_w(), ui::px(ROW_BODY), 5, ui::subtle());
        }
        let ix = list_x() + ui::px(6);
        let iy = y + ui::px(4);
        if st.disk && r.link {
            /* Link glyph: an outlined tile with a small chain/arrow mark,
             * deliberately different from the folder and file shapes. */
            let c = icon_color(st, &r);
            w.round_frame(ix, iy, ui::px(15), ui::px(16), 2, c);
            w.fill(ix + ui::px(3), iy + ui::px(7), ui::px(6), 2, c);
            w.fill(ix + ui::px(9), iy + ui::px(4), 3, 3, c);
            w.fill(ix + ui::px(10), iy + ui::px(8), 2, 2, c);
        } else if st.disk && r.kind == fs::MODE_DIR as u8 {
            w.fill(ix, iy + 2, ui::px(7), ui::px(3), icon_color(st, &r));
            w.round_fill(ix, iy + 4, ui::px(16), ui::px(12), 2, icon_color(st, &r));
        } else {
            w.round_fill(ix, iy, ui::px(14), ui::px(16), 2, icon_color(st, &r));
            w.fill(ix + ui::px(4), iy + ui::px(6), ui::px(6), 2, ui::card_bg());
        }
        w.text(name_x(), y + ui::px(5),
               if st.disk && r.link { icon_color(st, &r) } else { ui::text() },
               ui::fit(r.name(), type_x() - name_x() - 10));
        {
            let mut kb = ui::Buf::new();
            let desc = kind_buf(st, &r, &mut kb);
            let max_w = (size_r() - ui::px(64) - type_x()).max(40);
            w.text(type_x(), y + ui::px(5), ui::dim(), ui::fit(desc, max_w));
        }
        {
            let mut sb = [0u8; 16];
            let sz = size_label(st, &r, &mut sb);
            w.text(size_r() - ui::width(sz), y + ui::px(5), ui::dim(), sz);
        }
    }
}

fn empty_label(st: &State) -> &'static str {
    if st.filter_len > 0 {
        ui::l("没有匹配项", "No matches")
    } else if st.disk {
        ui::l("此文件夹为空", "This folder is empty")
    } else {
        ui::l("（空）", "(empty)")
    }
}

fn draw_grid(w: &mut wm::Win, st: &mut State, accent: u32) {
    let shown_rows = visible_grid_rows();
    if st.dn == 0 {
        w.text(list_x() + 12, grid_y() + ui::px(18), ui::dim(), empty_label(st));
        return;
    }
    if !st.free_scroll {
        let (sel, off) = explorer::grid_show_selected(
            st.sel, st.offset, explorer::GRID_COLS, shown_rows, st.dn);
        st.sel = sel;
        st.offset = off;
    }
    st.offset = explorer::grid_offset(
        st.offset, st.dn, explorer::GRID_COLS, shown_rows, 0);

    let cell_w = grid_cell_w();
    let cell_h = grid_cell_h();
    let icon = ui::px(38);
    for rr in 0..shown_rows {
        for cc in 0..explorer::GRID_COLS {
            let pos = st.offset + rr * explorer::GRID_COLS + cc;
            if pos >= st.dn {
                break;
            }
            let Some(r) = st.row_at(pos) else { break };
            let cx = list_x() + cc as i16 * cell_w;
            let cy = grid_y() + rr as i16 * cell_h;
            let sel = pos == st.sel;

            if sel {
                w.round_fill(cx + 3, cy + 2, cell_w - 6, cell_h - 4, 6, ui::row_sel());
                w.round_frame(cx + 3, cy + 2, cell_w - 6, cell_h - 4, 6, accent);
            } else if st.hover_row == pos as i16 {
                w.round_fill(cx + 3, cy + 2, cell_w - 6, cell_h - 4, 6, ui::subtle());
            }
            let col = icon_color(st, &r);
            let ix = cx + (cell_w - icon) / 2;
            let iy = cy + ui::px(7);
            w.round_fill(ix, iy, icon, icon, 6, col);
            let tag = short_tag(st, &r);
            w.text(ix + (icon - ui::width(tag)) / 2, iy + (icon - 13) / 2,
                   ui::on_color(col), tag);
            let name = ui::fit(r.name(), cell_w - ui::px(10));
            w.text(cx + (cell_w - ui::width(name)) / 2, cy + ui::px(48),
                   ui::text(), name);
            let mut sub = ui::Buf::new();
            let mut kb = ui::Buf::new();
            sub.s(kind_buf(st, &r, &mut kb));
            let mut sbuf = [0u8; 16];
            let sz = size_label(st, &r, &mut sbuf);
            if sz != "—" {
                sub.s(" · ").s(sz);
            }
            let sub = ui::fit(sub.str(), cell_w - ui::px(10));
            w.text(cx + (cell_w - ui::width(sub)) / 2, cy + ui::px(64),
                   ui::dim(), sub);
        }
    }
}

fn draw_modal(w: &mut wm::Win, st: &mut State, accent: u32) {
    if st.modal == MODAL_NONE {
        return;
    }
    let mw = ui::px(390);
    let mh = if st.modal == MODAL_PROPS { ui::px(200) } else { ui::px(160) };
    let mx = (ui::cw() - mw) / 2;
    let my = (ui::ch() - mh) / 2;

    /* A shadow ring rather than a dark fill: the compositor's fill is
     * opaque, so a full-screen scrim would erase the window behind it. */
    w.round_fill(mx - ui::px(3), my - ui::px(3), mw + ui::px(6), mh + ui::px(6),
                 ui::px(10) as u8, ui::line());
    w.round_fill(mx, my, mw, mh, ui::px(8) as u8, ui::card_bg());
    w.round_frame(mx, my, mw, mh, ui::px(8) as u8, ui::line());
    w.fill(mx + ui::px(18), my + ui::px(42), mw - ui::px(36), 1, ui::line());

    let title = match st.modal {
        MODAL_RENAME => ui::l("重命名", "Rename"),
        MODAL_NEWFILE => ui::l("新建文件", "New file"),
        MODAL_NEWFOLDER => ui::l("新建文件夹", "New folder"),
        MODAL_DELETE => ui::l("删除", "Delete"),
        _ => ui::l("属性", "Properties"),
    };
    w.text(mx + ui::px(18), my + ui::px(14), ui::text(), title);

    match st.modal {
        MODAL_RENAME | MODAL_NEWFILE | MODAL_NEWFOLDER => {
            w.round_fill(mx + ui::px(18), my + ui::px(58), mw - ui::px(36),
                         ui::px(30), ui::px(6) as u8, ui::bg());
            w.round_frame(mx + ui::px(18), my + ui::px(58), mw - ui::px(36),
                          ui::px(30), ui::px(6) as u8, accent);
            let text = core::str::from_utf8(&st.modal_buf[..st.modal_len]).unwrap_or("");
            w.text(mx + ui::px(26), my + ui::px(64), ui::text(),
                   ui::fit(text, mw - ui::px(50)));
            let cw = ui::char_adv('M');
            let cx = mx + ui::px(26) + ui::width(text);
            w.fill(cx, my + ui::px(64), cw, 13, accent);
            w.text(mx + ui::px(18), my + ui::px(100), ui::line(),
                   ui::l("Enter 确定   ·   Esc 取消", "Enter OK   ·   Esc cancel"));
        }
        MODAL_DELETE => {
            let mut b = ui::Buf::new();
            b.s(ui::l("确定删除", "Delete")).s(" \"")
                .s(core::str::from_utf8(&st.modal_name[..st.modal_name_len]).unwrap_or(""))
                .s("\" ?");
            w.text(mx + ui::px(18), my + ui::px(64), ui::text(),
                   ui::fit(b.str(), mw - ui::px(36)));
            w.text(mx + ui::px(18), my + ui::px(86), ui::dim(),
                   if fs::lstat(core::str::from_utf8(&st.modal_path[..st.modal_path_len]).unwrap_or(""))
                       .map(|s| s.mode == fs::MODE_LINK) == Some(true)
                   {
                       ui::l("只删除符号链接本身，不影响目标文件", "Removes only the link itself, not its target")
                   } else {
                       ui::l("文件夹会连同内容一起删除", "A folder is deleted with its contents")
                   });
            w.text(mx + ui::px(18), my + ui::px(108), ui::line(),
                   ui::l("Enter 删除   ·   Esc 取消", "Enter delete   ·   Esc cancel"));
        }
        _ => {
            let path = core::str::from_utf8(&st.modal_path[..st.modal_path_len]).unwrap_or("");
            /* lstat: properties of a link describe the link itself (type,
             * target, whether the target resolves), not the target file. */
            let stt = fs::lstat(path);
            let is_link = stt.map(|s| s.mode == fs::MODE_LINK) == Some(true);
            let mut b = ui::Buf::new();

            w.text(mx + ui::px(18), my + ui::px(58), ui::dim(), ui::l("路径", "Path"));
            w.text(mx + ui::px(76), my + ui::px(58), ui::text(),
                   ui::fit(path, mw - ui::px(96)));
            w.text(mx + ui::px(18), my + ui::px(78), ui::dim(), ui::l("类型", "Type"));
            w.text(mx + ui::px(76), my + ui::px(78), ui::text(), match stt {
                Some(s) if s.mode == fs::MODE_LINK => ui::l("符号链接", "Symbolic link"),
                Some(s) if s.mode == fs::MODE_DIR => ui::l("文件夹", "Folder"),
                Some(_) => ui::l("文件", "File"),
                None => ui::l("不存在", "Missing"),
            });
            if is_link {
                let mut tb = [0u8; 256];
                let n = fs::readlink(path, &mut tb);
                let target = if n > 0 {
                    core::str::from_utf8(&tb[..n as usize]).unwrap_or("")
                } else {
                    ""
                };
                w.text(mx + ui::px(18), my + ui::px(98), ui::dim(), ui::l("目标", "Target"));
                w.text(mx + ui::px(76), my + ui::px(98), ui::link_color(),
                       ui::fit(target, mw - ui::px(96)));
                w.text(mx + ui::px(18), my + ui::px(118), ui::dim(), ui::l("状态", "Status"));
                if fs::stat(path).is_some() {
                    w.text(mx + ui::px(76), my + ui::px(118), ui::good(),
                           ui::l("目标有效", "Target resolves"));
                } else {
                    w.text(mx + ui::px(76), my + ui::px(118), ui::danger(),
                           ui::l("目标不存在（悬空链接）", "Missing target (dangling)"));
                }
            } else {
                w.text(mx + ui::px(18), my + ui::px(98), ui::dim(), ui::l("大小", "Size"));
                if let Some(s) = stt {
                    if s.mode == fs::MODE_DIR {
                        b.s("—");
                    } else {
                        let mut sb = [0u8; 16];
                        b.s(ui::fmt_size(s.size.min(u32::MAX as u64) as u32, &mut sb));
                    }
                }
                w.text(mx + ui::px(76), my + ui::px(98), ui::text(), b.str());
            }
            w.text(mx + ui::px(18), my + ui::px(150), ui::line(),
                   ui::l("Enter / Esc 关闭", "Enter / Esc close"));
        }
    }
    let _ = accent;
}

fn fileman_menu(st: &mut State, x: i32, y: i32) {
    let hit = hit_test(st, x, y);

    match hit {
        Hit::Row(i) => {
            st.sel = i;
            if st.disk {
                st.menu.set(&[
                    ui::MenuItem::new(ui::l("打开", "Open"), 1, 0),
                    ui::MenuItem::new(ui::l("复制", "Copy"), 2, 0),
                    ui::MenuItem::new(ui::l("剪切", "Cut"), 3, 0),
                    ui::MenuItem::new(ui::l("粘贴", "Paste"), 4, 0),
                    ui::MenuItem::new(ui::l("重命名", "Rename"), 5, 0),
                    ui::MenuItem::new(ui::l("删除", "Delete"), 6, ui::MENU_DANGER),
                    ui::MenuItem::new(ui::l("新建文件夹", "New folder"), 7, 0),
                    ui::MenuItem::new(ui::l("属性", "Properties"), 8, 0),
                ]);
            } else {
                let Some(row) = st.row_at(i) else { return };
                let verb = if row.kind == sinfo::KIND_APP
                    || row.kind == sinfo::KIND_EXE
                {
                    ui::l("运行", "Run")
                } else {
                    ui::l("打开", "Open")
                };
                st.menu.set(&[
                    ui::MenuItem::new(verb, 1, 0),
                    ui::MenuItem::new(ui::l("属性", "Properties"), 2, 0),
                ]);
            }
        }
        _ => {
            st.menu.set(&[
                ui::MenuItem::new(ui::l("新建文件夹", "New folder"), 7, 0),
                ui::MenuItem::new(ui::l("新建文件", "New file"), 9, 0),
                ui::MenuItem::new(ui::l("粘贴", "Paste"), 4, 0),
                ui::MenuItem::new(ui::l("刷新", "Refresh"), 10, 0),
                ui::MenuItem::new(ui::l("按名称排序", "Sort by name"), 11, 0),
                ui::MenuItem::new(ui::l("按大小排序", "Sort by size"), 12, 0),
                ui::MenuItem::new(ui::l("切换视图", "Switch view"), 15, 0),
                ui::MenuItem::new(ui::l("属性", "Properties"), 8, 0),
            ]);
        }
    }
    st.menu.open(x, y, ui::cw(), ui::ch());
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] fileman up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else {
        sys::exit(1);
    };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else {
        sys::exit(2);
    };
    let (wx, wy, cw, ch) = ui::window_size(sys_port, 900, 560);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H, "文件资源管理器")
    else {
        sys::exit(3);
    };
    ui::set_layout(cw, ch, 900, 560);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut path = [0u8; PATH_CAP];
    let home = b"/Users/alice";

    path[..home.len()].copy_from_slice(home);
    let start = View::disk_path(path, home.len());
    let mut st = State {
        disk: start.disk,
        dir: start.dir,
        path,
        path_len: home.len(),
        rows: [Row { name: [0; 57], size: 0, kind: 0, link: false, target: [0; 64], tlen: 0, dangling: false }; ROW_CAP],
        n: 0,
        disp: [0; ROW_CAP],
        dn: 0,
        total: 0,
        sel: 0,
        offset: 0,
        free_scroll: false,
        sort: SORT_NAME,
        sort_asc: true,
        view_mode: VIEW_DETAILS,
        nav_open: [true, true, false],
        nav_scroll: 0,
        filter: [0; DIALOG_CAP],
        filter_len: 0,
        filter_focus: false,
        status: "主页",
        hover_btn: -1,
        hover_nav: -1,
        hover_row: -1,
        hover_cmd: -1,
        views: [start; HIST],
        pos: 0,
        count: 1,
        menu: ui::Menu::new(),
        clip: [0; PATH_CAP],
        clip_len: 0,
        clip_valid: false,
        clip_cut: false,
        modal: MODAL_NONE,
        modal_buf: [0; DIALOG_CAP],
        modal_len: 0,
        modal_fresh: false,
        modal_path: [0; PATH_CAP],
        modal_path_len: 0,
        modal_name: [0; 57],
        modal_name_len: 0,
        retry_ticks: 0,
        pbar: pathbar::Bar::new(),
        pbar_focus: false,
    };

    st.apply(start, sys_port);
    draw(&mut win, &mut st, accent);

    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, mods) => {
                    if st.modal != MODAL_NONE {
                        st.modal_key(k, sys_port);
                    } else if st.filter_focus {
                        st.search_key(k);
                    } else if st.pbar_focus {
                        st.path_key(k, sys_port);
                    } else if (mods & MOD_CTRL) != 0 && (k == 'l' as u32 || k == 'L' as u32) {
                        /* Ctrl+L 跳到地址栏。之前只能靠鼠标精确点在地址条
                         * 上——触控板飘几像素就落进面包屑的上一级。 */
                        st.addr_begin();
                    } else if (mods & MOD_CTRL) != 0
                        && (mods & MOD_SHIFT) != 0
                        && (k == 'n' as u32 || k == 'N' as u32)
                    {
                        st.new_folder_begin();
                    } else if (mods & MOD_ALT) != 0 && k == KEY_LEFT {
                        st.back(sys_port);
                    } else if (mods & MOD_ALT) != 0 && k == KEY_RIGHT {
                        st.forward(sys_port);
                    } else if (mods & MOD_CTRL) != 0 && clip::ctrl_action(k).is_some() {
                        /* Ctrl+C / Ctrl+X / Ctrl+V。命令条上一直有「复制、
                         * 粘贴」，状态栏也一直说「剪贴板」，但键盘上根本没有
                         * 这两个键：全选一下按 Ctrl+V 什么都不会发生，用户只会
                         * 以为剪贴板坏了。 */
                        match clip::ctrl_action(k) {
                            Some(clip::Action::Copy) => st.copy_selected(false),
                            Some(clip::Action::Cut) => st.copy_selected(true),
                            Some(clip::Action::Paste) => st.paste(sys_port),
                            None => {}
                        }
                    } else {
                        st.anchor_selection();
                        match k {
                            KEY_UP => {
                                if st.view_mode == VIEW_ICONS {
                                    st.sel = st.sel.saturating_sub(explorer::GRID_COLS);
                                } else if st.sel > 0 {
                                    st.sel -= 1;
                                }
                            }
                            KEY_DOWN => {
                                if st.view_mode == VIEW_ICONS {
                                    if st.sel + explorer::GRID_COLS < st.dn {
                                        st.sel += explorer::GRID_COLS;
                                    } else if st.dn > 0 {
                                        st.sel = st.dn - 1;
                                    }
                                } else if st.sel + 1 < st.dn {
                                    st.sel += 1;
                                }
                            }
                            KEY_LEFT if st.view_mode == VIEW_ICONS && st.sel > 0 => {
                                st.sel -= 1;
                            }
                            KEY_RIGHT if st.view_mode == VIEW_ICONS && st.sel + 1 < st.dn => {
                                st.sel += 1;
                            }
                            KEY_HOME => st.sel = 0,
                            KEY_END => st.sel = st.dn.saturating_sub(1),
                            /* A page is one screen of rows minus the selected
                             * row itself, so the previous screen's last line
                             * stays in view and the eye can follow the jump. */
                            KEY_PGUP => {
                                let step = if st.view_mode == VIEW_ICONS {
                                    visible_grid_rows().saturating_sub(1).max(1)
                                        * explorer::GRID_COLS
                                } else {
                                    visible_rows(&st).saturating_sub(1).max(1)
                                };
                                st.sel = st.sel.saturating_sub(step);
                            }
                            KEY_PGDN => {
                                let step = if st.view_mode == VIEW_ICONS {
                                    visible_grid_rows().saturating_sub(1).max(1)
                                        * explorer::GRID_COLS
                                } else {
                                    visible_rows(&st).saturating_sub(1).max(1)
                                };
                                st.sel = (st.sel + step).min(st.dn.saturating_sub(1));
                            }
                            KEY_ENTER => st.open_selected(sys_port),
                            KEY_BACK => st.up(sys_port),
                            KEY_DELETE => st.delete_begin(),
                            wm::KEY_F2 => st.rename_begin(),
                            wm::KEY_F5 => st.refresh(sys_port),
                            KEY_ESC => {
                                if st.menu.is_open() {
                                    st.menu.close();
                                } else if st.filter_len > 0 {
                                    st.filter_len = 0;
                                    st.rebuild_display();
                                }
                            }
                            _ => {}
                        }
                        st.show_selected();
                    }
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Mouse(m) if st.modal != MODAL_NONE => {
                    /* The dialog owns the window until it is answered. */
                    let _ = m;
                }
                wm::Ev::Mouse(m)
                    if st.menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    st.menu.motion(m.x, m.y);
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Mouse(m)
                    if st.menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    fileman_menu(&mut st, m.x, m.y);
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Mouse(m)
                    if st.menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(a) = st.menu.click(m.x, m.y) {
                        st.menu_action(a, sys_port);
                    } else {
                        st.menu.close();
                    }
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    /* The menu's actions use `sel`, which a wheel scroll may
                     * have left off screen. */
                    st.anchor_selection();
                    fileman_menu(&mut st, m.x, m.y);
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_MOVE => {
                    let (hb, hn, hr, hc): (i8, i16, i16, i8) = match hit_test(&st, m.x, m.y) {
                        Hit::Btn(i) => (i as i8, -1, -1, -1),
                        Hit::Cmd(i) => (-1, -1, -1, i as i8),
                        Hit::Search => (-1, -1, -1, 9),
                        Hit::Nav(slot) => (-1, slot as i16, -1, -1),
                        Hit::Row(i) => (-1, -1, i as i16, -1),
                        Hit::None | Hit::Addr | Hit::Crumb(_) | Hit::Col(_) => {
                            (-1, -1, -1, -1)
                        }
                    };

                    if hb != st.hover_btn
                        || hn != st.hover_nav
                        || hr != st.hover_row
                        || hc != st.hover_cmd
                    {
                        st.hover_btn = hb;
                        st.hover_nav = hn;
                        st.hover_row = hr;
                        st.hover_cmd = hc;
                        draw(&mut win, &mut st, accent);
                    }
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_WHEEL && !st.menu.is_open() =>
                {
                    if m.x < nav_w() as i32
                        && m.y >= ui::px(TOOL_H + CMD_H) as i32
                        && m.y < (ui::ch() - ui::px(STATUS_H)) as i32
                    {
                        let (_rows, total) = nav_rows_for(&st);
                        let vis = nav_visible_count();
                        st.nav_scroll = listview::wheel_offset(
                            st.nav_scroll, total, vis, m.wheel as i32);
                    } else if m.x >= list_x() as i32 && m.y >= content_y() as i32 {
                        /* Wheel scrolls the view without dragging the selection;
                         * `draw` honours `free_scroll` until the next click/key. */
                        if st.view_mode == VIEW_ICONS {
                            let next = explorer::grid_offset(
                                st.offset, st.dn, explorer::GRID_COLS,
                                visible_grid_rows(), m.wheel as i32);
                            if next != st.offset {
                                st.offset = next;
                                st.free_scroll = true;
                            }
                        } else {
                            let shown = visible_rows(&st).max(1);
                            let next = listview::wheel_offset(
                                st.offset, st.dn, shown, m.wheel as i32);
                            if next != st.offset {
                                st.offset = next;
                                st.free_scroll = true;
                            }
                        }
                    }
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Mouse(m)
                    if !st.menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    let hit = hit_test(&st, m.x, m.y);

                    /* A wheel scroll can leave the selected row off screen.
                     * Commands act on `sel`, so clicking anything but a row
                     * first pulls the selection onto what is visible. */
                    if !matches!(hit, Hit::Row(_)) {
                        st.anchor_selection();
                    }
                    if !matches!(hit, Hit::Search) {
                        st.filter_focus = false;
                    }
                    if !matches!(hit, Hit::Addr | Hit::Crumb(_)) {
                        st.pbar_focus = false;
                    }
                    match hit {
                        Hit::Btn(i) => match i {
                            0 => st.back(sys_port),
                            1 => st.forward(sys_port),
                            2 => st.up(sys_port),
                            _ => st.refresh(sys_port),
                        },
                        Hit::Crumb(pref) => {
                            if st.disk && pref >= 1 && pref < st.path_len {
                                let mut path = [0u8; PATH_CAP];
                                path[..pref].copy_from_slice(&st.path[..pref]);
                                st.go(View::disk_path(path, pref), sys_port);
                            }
                        }
                        Hit::Cmd(i) => match i {
                            0 => {
                                /* 命令条上这个按钮写的是「新建」，但以前点它只会
                                 * 建文件夹——想建一个空文件必须去右键菜单里找。
                                 * 双击出来的空目录、要放一个说明文件的场景，用户
                                 * 在工具栏上点「新建」十次也建不出文件。改成弹一层
                                 * 小菜单，两种都摆在明面上。 */
                                let (bx, by, _bw, bh) = cmd_rect(0);
                                st.menu.set(&[
                                    ui::MenuItem::new(ui::l("新建文件夹", "New folder"), 7, 0),
                                    ui::MenuItem::new(ui::l("新建文件", "New file"), 9, 0),
                                ]);
                                st.menu.open(bx as i32, (by + bh + 2) as i32, ui::cw(), ui::ch());
                            }
                            1 => st.copy_selected(true),
                            2 => st.copy_selected(false),
                            3 => st.paste(sys_port),
                            4 => st.rename_begin(),
                            5 => st.delete_begin(),
                            6 => st.properties_begin(),
                            7 => st.sort_next(),
                            _ => st.toggle_view(),
                        },
                        Hit::Col(c) => {
                            let field = match c {
                                0 => SORT_NAME,
                                1 => SORT_TYPE,
                                _ => SORT_SIZE,
                            };
                            st.sort_keep(field);
                        }
                        Hit::Search => {
                            st.filter_focus = true;
                        }
                        Hit::Addr => {
                            st.addr_begin();
                        }
                        Hit::Nav(slot) => {
                            let (rows, total) = nav_rows_for(&st);
                            if slot < total {
                                match rows[slot] {
                                    explorer::NavRow::Header(g) => {
                                        st.nav_open[g as usize] = !st.nav_open[g as usize];
                                        let (_r2, total2) = nav_rows_for(&st);
                                        st.nav_scroll = nav_clamp_scroll(st.nav_scroll, total2);
                                    }
                                    explorer::NavRow::Item(id) => {
                                        st.nav_activate(id, sys_port);
                                    }
                                }
                            }
                        }
                        Hit::Row(i) => {
                            if i == st.sel && !st.free_scroll {
                                st.open_selected(sys_port);
                            } else {
                                st.sel = i;
                                st.free_scroll = false;
                            }
                        }
                        Hit::None => {}
                    }
                    draw(&mut win, &mut st, accent);
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        /* More rows fit in a taller client area; the scroll
                         * offset that was legal before may now be past the
                         * end of the listing. Wheel with zero notches is the
                         * clamp. */
                        if st.view_mode == VIEW_ICONS {
                            st.offset = explorer::grid_offset(
                                st.offset, st.dn, explorer::GRID_COLS,
                                visible_grid_rows(), 0);
                        } else {
                            let shown = visible_rows(&st).max(1);
                            st.offset = listview::wheel_offset(st.offset, st.dn, shown, 0);
                        }
                        draw(&mut win, &mut st, accent);
                    }
                }
                _ => {}
            }
        }
        if st.retry_ticks > 0 {
            st.retry_ticks -= 1;
            if st.retry_ticks == 0 {
                if st.reload_disk() {
                    st.status = "文件系统已就绪";
                    draw(&mut win, &mut st, accent);
                } else {
                    st.retry_ticks = 30;
                }
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            draw(&mut win, &mut st, accent);
        }
        sys::sleep_ticks(1);
    }
}
