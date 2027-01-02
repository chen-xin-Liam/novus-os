//! Novus OS - 批量重命名（序列命名 / 查找替换 / 正则改名）。
//!
//! 规则与冲突判定全部放在 `novus_apps::batchrename`，这里负责目录浏览、
//! 预览、勾选、确认与安全执行。真正改名走两阶段：先把所有源文件改成
//! 目录内唯一的临时名，再落到目标名，这样交换、轮换以及仅改大小写都
//! 不会覆盖同一批里尚未移动的文件；任一步失败会尽量把已移动的文件
//! 回滚到原名，并根据 `fs::rename_code` 的错误码说明原因。
//!
//! 快捷键：F5 刷新目录，Ctrl+Enter 执行，Tab / Shift+Tab 切换字段，
//! Esc 退出字段编辑 / 关闭确认框 / 退出应用；文件资源管理器右键菜单
//! 「批量重命名…」会把当前目录经 launch 槽交给本应用。

#![no_std]
#![no_main]

use novus_apps::batchrename::{
    compile_regex, find_replace_name, parse_u32, regex_apply_name, resolve_conflicts,
    sequence_name, validate_sequence_template, Regex, NAME_MAX, PLAN_ERROR, PLAN_RENAME,
    PLAN_SKIP, PLAN_UNCHANGED, PLAN_MAX,
};
use novus_apps::{fs, fsmsg, ipc, launch, sinfo, sys, ui, wm};

const CW: i16 = 760;
const CH: i16 = 620;
const ROW_CAP: usize = PLAN_MAX;
const PATH_CAP: usize = 256;
const FIELD_CAP: usize = 96;

const MODE_SEQ: u8 = 0;
const MODE_FIND: u8 = 1;
const MODE_REGEX: u8 = 2;

const FOCUS_NONE: u8 = 0;
const FOCUS_PATH: u8 = 1;
const FOCUS_SEQ_TMPL: u8 = 2;
const FOCUS_SEQ_START: u8 = 3;
const FOCUS_SEQ_STEP: u8 = 4;
const FOCUS_SEQ_DIGITS: u8 = 5;
const FOCUS_FIND: u8 = 6;
const FOCUS_REPL: u8 = 7;
const FOCUS_RX_PAT: u8 = 8;
const FOCUS_RX_REPL: u8 = 9;

const SEQ_FIELDS: [u8; 5] = [
    FOCUS_PATH, FOCUS_SEQ_TMPL, FOCUS_SEQ_START, FOCUS_SEQ_STEP, FOCUS_SEQ_DIGITS,
];
const FIND_FIELDS: [u8; 3] = [FOCUS_PATH, FOCUS_FIND, FOCUS_REPL];
const RX_FIELDS: [u8; 3] = [FOCUS_PATH, FOCUS_RX_PAT, FOCUS_RX_REPL];

const MOD_SHIFT: u8 = 0x01;
const MOD_CTRL: u8 = 0x02;

#[derive(Clone, Copy)]
struct Text {
    buf: [u8; FIELD_CAP],
    len: usize,
}

impl Text {
    const fn new() -> Text {
        Text { buf: [0u8; FIELD_CAP], len: 0 }
    }

    fn str(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("")
    }

    fn set(&mut self, s: &str) {
        let b = s.as_bytes();
        let n = fit_utf8(b, self.buf.len());
        self.buf[..n].copy_from_slice(&b[..n]);
        self.len = n;
    }

    fn push_char(&mut self, c: u32) -> bool {
        let Some(ch) = core::char::from_u32(c) else { return false };
        let mut enc = [0u8; 4];
        let bytes = ch.encode_utf8(&mut enc).as_bytes();
        if self.len + bytes.len() > self.buf.len() {
            return false;
        }
        self.buf[self.len..self.len + bytes.len()].copy_from_slice(bytes);
        self.len += bytes.len();
        true
    }

    fn backspace(&mut self) -> bool {
        if self.len == 0 {
            return false;
        }
        let mut i = self.len - 1;
        while i > 0 && self.buf[i] & 0xC0 == 0x80 {
            i -= 1;
        }
        self.len = i;
        true
    }
}

fn fit_utf8(b: &[u8], max: usize) -> usize {
    let mut n = b.len().min(max);
    while n > 0 && n < b.len() && (b[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    n
}

struct State {
    path: [u8; PATH_CAP],
    path_len: usize,
    dir: [u8; PATH_CAP],
    dir_len: usize,
    focus: u8,
    mode: u8,
    confirm: bool,

    seq_tmpl: Text,
    seq_start: Text,
    seq_step: Text,
    seq_digits: Text,
    seq_keep_ext: bool,
    find: Text,
    repl: Text,
    find_match_case: bool,
    find_keep_ext: bool,
    rx_pat: Text,
    rx_repl: Text,
    rx_ignore_case: bool,
    rx_keep_ext: bool,

    rows: [[u8; 57]; ROW_CAP],
    row_len: [u8; ROW_CAP],
    row_count: usize,
    total: usize,
    truncated: bool,
    selected: [bool; ROW_CAP],
    new_names: [[u8; NAME_MAX]; ROW_CAP],
    new_len: [u8; ROW_CAP],
    kinds: [u8; ROW_CAP],
    notes: [&'static str; ROW_CAP],

    scroll: usize,
    global_error: &'static str,
    /* 0 = 空闲提示，1 = 操作成功，2 = 操作失败 */
    status_kind: u8,
    status_count: usize,
    status_note: &'static str,
    status_rb_fail: bool,
}

impl State {
    const fn new() -> State {
        State {
            path: [0u8; PATH_CAP],
            path_len: 0,
            dir: [0u8; PATH_CAP],
            dir_len: 0,
            focus: FOCUS_NONE,
            mode: MODE_SEQ,
            confirm: false,
            seq_tmpl: Text::new(),
            seq_start: Text::new(),
            seq_step: Text::new(),
            seq_digits: Text::new(),
            seq_keep_ext: true,
            find: Text::new(),
            repl: Text::new(),
            find_match_case: true,
            find_keep_ext: true,
            rx_pat: Text::new(),
            rx_repl: Text::new(),
            rx_ignore_case: false,
            rx_keep_ext: true,
            rows: [[0u8; 57]; ROW_CAP],
            row_len: [0u8; ROW_CAP],
            row_count: 0,
            total: 0,
            truncated: false,
            selected: [false; ROW_CAP],
            new_names: [[0u8; NAME_MAX]; ROW_CAP],
            new_len: [0u8; ROW_CAP],
            kinds: [PLAN_SKIP; ROW_CAP],
            notes: [""; ROW_CAP],
            scroll: 0,
            global_error: "",
            status_kind: 0,
            status_count: 0,
            status_note: "",
            status_rb_fail: false,
        }
    }

    fn path_str(&self) -> &str {
        core::str::from_utf8(&self.path[..self.path_len]).unwrap_or("")
    }

    fn set_path(&mut self, s: &str) {
        let b = s.as_bytes();
        let n = fit_utf8(b, PATH_CAP - 1);
        self.path[..n].copy_from_slice(&b[..n]);
        self.path_len = n;
    }

    fn restore_path_from_dir(&mut self) {
        let n = self.dir_len.min(PATH_CAP - 1);
        self.path[..n].copy_from_slice(&self.dir[..n]);
        self.path_len = n;
    }

    fn path_push_char(&mut self, c: u32) -> bool {
        let Some(ch) = core::char::from_u32(c) else { return false };
        let mut enc = [0u8; 4];
        let bytes = ch.encode_utf8(&mut enc).as_bytes();
        if self.path_len + bytes.len() >= PATH_CAP {
            return false;
        }
        self.path[self.path_len..self.path_len + bytes.len()].copy_from_slice(bytes);
        self.path_len += bytes.len();
        true
    }

    fn path_backspace(&mut self) -> bool {
        if self.path_len == 0 {
            return false;
        }
        let mut i = self.path_len - 1;
        while i > 0 && self.path[i] & 0xC0 == 0x80 {
            i -= 1;
        }
        self.path_len = i;
        true
    }

    fn field_mut(&mut self, f: u8) -> Option<&mut Text> {
        match f {
            FOCUS_SEQ_TMPL => Some(&mut self.seq_tmpl),
            FOCUS_SEQ_START => Some(&mut self.seq_start),
            FOCUS_SEQ_STEP => Some(&mut self.seq_step),
            FOCUS_SEQ_DIGITS => Some(&mut self.seq_digits),
            FOCUS_FIND => Some(&mut self.find),
            FOCUS_REPL => Some(&mut self.repl),
            FOCUS_RX_PAT => Some(&mut self.rx_pat),
            FOCUS_RX_REPL => Some(&mut self.rx_repl),
            _ => None,
        }
    }

    fn active_fields(&self) -> &'static [u8] {
        match self.mode {
            MODE_FIND => &FIND_FIELDS,
            MODE_REGEX => &RX_FIELDS,
            _ => &SEQ_FIELDS,
        }
    }

    fn row_name(&self, i: usize) -> &str {
        let n = (self.row_len[i] as usize).min(57);
        core::str::from_utf8(&self.rows[i][..n]).unwrap_or("")
    }

    fn new_name(&self, i: usize) -> &str {
        let n = (self.new_len[i] as usize).min(NAME_MAX);
        core::str::from_utf8(&self.new_names[i][..n]).unwrap_or("")
    }

    fn join(&self, name: &str, out: &mut [u8; PATH_CAP]) -> Option<usize> {
        let d = &self.dir[..self.dir_len.min(PATH_CAP)];
        let nb = name.as_bytes();
        let root = d.len() == 1 && d[0] == b'/';
        let mut n;
        if root {
            out[0] = b'/';
            n = 1;
        } else {
            if d.len() + 1 + nb.len() >= PATH_CAP {
                return None;
            }
            out[..d.len()].copy_from_slice(d);
            out[d.len()] = b'/';
            n = d.len() + 1;
        }
        if n + nb.len() >= PATH_CAP {
            return None;
        }
        out[n..n + nb.len()].copy_from_slice(nb);
        n += nb.len();
        Some(n)
    }

    fn reload(&mut self) -> bool {
        let path = self.path_str();
        let ok_dir = fs::stat(path).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
        if !ok_dir {
            self.row_count = 0;
            self.total = 0;
            self.truncated = false;
            self.global_error = "无法打开目录：路径不存在或不是文件夹";
            self.dir = self.path;
            self.dir_len = self.path_len;
            self.confirm = false;
            return false;
        }
        let Some(fd) = fs::opendir(path) else {
            self.row_count = 0;
            self.total = 0;
            self.truncated = false;
            self.global_error = "无法打开目录：没有访问权限";
            self.dir = self.path;
            self.dir_len = self.path_len;
            self.confirm = false;
            return false;
        };
        self.row_count = 0;
        self.total = 0;
        let mut read_err = false;
        loop {
            match fs::readdir(fd) {
                Some(Some(e)) => {
                    let name = e.name();
                    if name == "." || name == ".." || name.is_empty() {
                        continue;
                    }
                    self.total += 1;
                    if self.row_count < ROW_CAP {
                        let i = self.row_count;
                        let n = fit_utf8(name.as_bytes(), 56);
                        self.rows[i] = [0u8; 57];
                        self.rows[i][..n].copy_from_slice(&name.as_bytes()[..n]);
                        self.row_len[i] = n as u8;
                        self.selected[i] = true;
                        self.row_count += 1;
                    }
                }
                Some(None) => break,
                None => {
                    read_err = true;
                    break;
                }
            }
        }
        fs::close(fd);
        self.truncated = self.total > self.row_count;
        self.dir = self.path;
        self.dir_len = self.path_len;
        self.scroll = 0;
        self.confirm = false;
        self.compute_plans();
        if read_err {
            self.status_kind = 2;
            self.status_note = "读取目录时出错";
        }
        true
    }

    fn counts(&self) -> (usize, usize, usize) {
        let mut sel = 0usize;
        let mut ren = 0usize;
        let mut err = 0usize;
        for i in 0..self.row_count {
            match self.kinds[i] {
                PLAN_SKIP => {}
                PLAN_RENAME => {
                    sel += 1;
                    ren += 1;
                }
                PLAN_ERROR => {
                    sel += 1;
                    err += 1;
                }
                PLAN_UNCHANGED => sel += 1,
                _ => {}
            }
        }
        (sel, ren, err)
    }

    fn all_selected(&self) -> bool {
        if self.row_count == 0 {
            return false;
        }
        let mut all = true;
        for i in 0..self.row_count {
            if !self.selected[i] {
                all = false;
                break;
            }
        }
        all
    }

    fn compute_plans(&mut self) {
        self.global_error = "";
        for i in 0..ROW_CAP {
            self.kinds[i] = PLAN_SKIP;
            self.notes[i] = "";
            self.new_len[i] = 0;
            self.new_names[i] = [0u8; NAME_MAX];
        }
        let n = self.row_count;
        let mode = self.mode;
        let mut regex: Option<Regex> = None;
        let mut seq_start = 0u32;
        let mut seq_step = 1u32;
        let mut seq_digits = 3u32;

        match mode {
            MODE_SEQ => {
                if let Err(e) = validate_sequence_template(self.seq_tmpl.str()) {
                    self.global_error = e;
                } else {
                    match parse_u32(self.seq_start.str()) {
                        Some(v) => seq_start = v,
                        None => self.global_error = "起始序号应为 0-999999999",
                    }
                    if self.global_error.is_empty() {
                        match parse_u32(self.seq_step.str()) {
                            Some(v) if v > 0 => seq_step = v,
                            Some(_) => self.global_error = "步长必须大于 0",
                            None => self.global_error = "步长应为正整数",
                        }
                    }
                    if self.global_error.is_empty() {
                        match parse_u32(self.seq_digits.str()) {
                            Some(v) if (1..=9).contains(&v) => seq_digits = v,
                            _ => self.global_error = "位数应为 1-9",
                        }
                    }
                }
            }
            MODE_FIND => {
                if self.find.str().is_empty() {
                    self.global_error = "查找内容不能为空";
                } else if self.repl.str().as_bytes().iter().any(|&c| c == b'/' || c == 0) {
                    self.global_error = "替换文本含非法字符";
                }
            }
            _ => {
                if self.rx_pat.str().is_empty() {
                    self.global_error = "正则表达式为空";
                } else {
                    match compile_regex(self.rx_pat.str(), self.rx_ignore_case) {
                        Ok(r) => regex = Some(r),
                        Err(e) => self.global_error = e,
                    }
                }
            }
        }

        let mut seq_idx = 0u32;
        for i in 0..n {
            if !self.selected[i] {
                self.kinds[i] = PLAN_SKIP;
                continue;
            }
            if !self.global_error.is_empty() {
                self.kinds[i] = PLAN_ERROR;
                self.notes[i] = self.global_error;
                continue;
            }
            if mode == MODE_SEQ {
                seq_idx = seq_idx.saturating_add(1);
            }
            let orig_len = (self.row_len[i] as usize).min(57);
            let orig = match core::str::from_utf8(&self.rows[i][..orig_len]) {
                Ok(s) => s,
                Err(_) => {
                    self.kinds[i] = PLAN_ERROR;
                    self.notes[i] = "原文件名不是有效的 UTF-8";
                    continue;
                }
            };
            let res: Result<usize, &'static str> = match mode {
                MODE_SEQ => sequence_name(
                    orig,
                    self.seq_tmpl.str(),
                    seq_idx.saturating_sub(1),
                    seq_start,
                    seq_step,
                    seq_digits,
                    self.seq_keep_ext,
                    &mut self.new_names[i],
                ),
                MODE_FIND => find_replace_name(
                    orig,
                    self.find.str(),
                    self.repl.str(),
                    self.find_match_case,
                    self.find_keep_ext,
                    &mut self.new_names[i],
                ),
                _ => match regex.as_ref() {
                    Some(re) => regex_apply_name(
                        re,
                        orig,
                        self.rx_repl.str(),
                        self.rx_keep_ext,
                        &mut self.new_names[i],
                    ),
                    None => Err(self.global_error),
                },
            };
            match res {
                Ok(len) if len <= NAME_MAX => {
                    self.new_len[i] = len as u8;
                    if &self.new_names[i][..len] == orig.as_bytes() {
                        self.kinds[i] = PLAN_UNCHANGED;
                    } else {
                        self.kinds[i] = PLAN_RENAME;
                    }
                }
                Ok(_) => {
                    self.kinds[i] = PLAN_ERROR;
                    self.notes[i] = "目标文件名过长";
                }
                Err(e) => {
                    self.kinds[i] = PLAN_ERROR;
                    self.notes[i] = e;
                }
            }
        }

        let orig_copy = self.rows;
        let mut orig_refs: [&str; ROW_CAP] = [""; ROW_CAP];
        for i in 0..n {
            let l = (self.row_len[i] as usize).min(57);
            orig_refs[i] = core::str::from_utf8(&orig_copy[i][..l]).unwrap_or("");
        }
        resolve_conflicts(
            &orig_refs[..n],
            &mut self.new_names,
            &mut self.new_len,
            &mut self.kinds,
            &mut self.notes,
        );
    }

    fn sync_path_and_reload(&mut self) {
        self.restore_path_from_dir();
        self.reload();
    }

    fn execute(&mut self) {
        let mut idxs = [0usize; ROW_CAP];
        let mut n = 0usize;
        for i in 0..self.row_count {
            if self.kinds[i] == PLAN_RENAME {
                idxs[n] = i;
                n += 1;
            }
        }
        if n == 0 {
            return;
        }

        /* The list may be truncated at 128 entries, so re-check every target
           against the real directory. A target equal to a selected source
           name is safe because phase 1 vacates all of them first. */
        for k in 0..n {
            let i = idxs[k];
            let target = self.new_name(i);
            let mut vacated = false;
            for j in 0..n {
                if eq_ci(target.as_bytes(), self.row_name(idxs[j]).as_bytes()) {
                    vacated = true;
                    break;
                }
            }
            if vacated {
                continue;
            }
            let mut tp = [0u8; PATH_CAP];
            let Some(len) = self.join(target, &mut tp) else {
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "路径过长，无法重命名";
                self.status_rb_fail = false;
                return;
            };
            let Ok(p) = core::str::from_utf8(&tp[..len]) else {
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "目标文件名不是有效的 UTF-8";
                self.status_rb_fail = false;
                return;
            };
            if fs::stat(p).is_some() {
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "目标已存在（包括列表未显示的文件）";
                self.status_rb_fail = false;
                return;
            }
        }

        /* ---- choose temp names that collide with nothing ---- */
        let mut temp = [[0u8; NAME_MAX]; ROW_CAP];
        let mut temp_len = [0u8; ROW_CAP];
        for k in 0..n {
            let mut chosen = false;
            let mut attempt = 0u32;
            while attempt < 64 {
                let tl = temp_candidate(k, attempt, &mut temp[k]);
                let tstr = match core::str::from_utf8(&temp[k][..tl]) {
                    Ok(s) => s,
                    Err(_) => break,
                };
                let tb = tstr.as_bytes();
                let mut bad = false;
                for j in 0..self.row_count {
                    if eq_ci(tb, self.row_name(j).as_bytes()) {
                        bad = true;
                        break;
                    }
                }
                if !bad {
                    for j in 0..n {
                        if eq_ci(tb, self.new_name(idxs[j]).as_bytes()) {
                            bad = true;
                            break;
                        }
                    }
                }
                if !bad {
                    let mut tp = [0u8; PATH_CAP];
                    if let Some(len) = self.join(tstr, &mut tp) {
                        if let Ok(p) = core::str::from_utf8(&tp[..len]) {
                            if fs::stat(p).is_some() {
                                bad = true;
                            }
                        }
                    } else {
                        bad = true;
                    }
                }
                if !bad {
                    temp_len[k] = tl as u8;
                    chosen = true;
                    break;
                }
                attempt += 1;
            }
            if !chosen {
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "无法生成可用的临时文件名";
                self.status_rb_fail = false;
                return;
            }
        }

        /* ---- phase 1: every source moves to its temp name ---- */
        let mut moved = 0usize;
        for k in 0..n {
            let i = idxs[k];
            let mut src = [0u8; PATH_CAP];
            let mut dst = [0u8; PATH_CAP];
            let sno = self.row_name(i);
            let tno = match core::str::from_utf8(&temp[k][..temp_len[k] as usize]) {
                Ok(s) => s,
                Err(_) => "",
            };
            let (Some(sl), Some(dl)) = (self.join(sno, &mut src), self.join(tno, &mut dst)) else {
                let rb = self.rollback_phase1(&idxs, &temp, &temp_len, moved);
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "路径过长，无法重命名";
                self.status_rb_fail = rb;
                self.sync_path_and_reload();
                return;
            };
            let (Ok(sp), Ok(dp)) = (
                core::str::from_utf8(&src[..sl]),
                core::str::from_utf8(&dst[..dl]),
            ) else {
                let rb = self.rollback_phase1(&idxs, &temp, &temp_len, moved);
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "路径不是有效的 UTF-8";
                self.status_rb_fail = rb;
                self.sync_path_and_reload();
                return;
            };
            let code = fs::rename_code(sp, dp);
            if code != 0 {
                let rb_fail = self.rollback_phase1(&idxs, &temp, &temp_len, moved);
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = fsmsg::rename_note(code);
                self.status_rb_fail = rb_fail;
                self.sync_path_and_reload();
                return;
            }
            moved += 1;
        }

        /* ---- phase 2: temps land on their final names ---- */
        for k in 0..n {
            let i = idxs[k];
            let mut src = [0u8; PATH_CAP];
            let mut dst = [0u8; PATH_CAP];
            let tno = match core::str::from_utf8(&temp[k][..temp_len[k] as usize]) {
                Ok(s) => s,
                Err(_) => "",
            };
            let target = self.new_name(i);
            let (Some(sl), Some(dl)) = (self.join(tno, &mut src), self.join(target, &mut dst)) else {
                let rb_fail = self.rollback_phase2(&idxs, &temp, &temp_len, n, k);
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "路径过长，无法完成重命名";
                self.status_rb_fail = rb_fail;
                self.sync_path_and_reload();
                return;
            };
            let (Ok(sp), Ok(dp)) = (
                core::str::from_utf8(&src[..sl]),
                core::str::from_utf8(&dst[..dl]),
            ) else {
                let rb_fail = self.rollback_phase2(&idxs, &temp, &temp_len, n, k);
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = "路径不是有效的 UTF-8";
                self.status_rb_fail = rb_fail;
                self.sync_path_and_reload();
                return;
            };
            let code = fs::rename_code(sp, dp);
            if code != 0 {
                let rb_fail = self.rollback_phase2(&idxs, &temp, &temp_len, n, k);
                self.status_kind = 2;
                self.status_count = 0;
                self.status_note = fsmsg::rename_note(code);
                self.status_rb_fail = rb_fail;
                self.sync_path_and_reload();
                return;
            }
        }

        self.status_kind = 1;
        self.status_count = n;
        self.status_note = "";
        self.status_rb_fail = false;
        self.sync_path_and_reload();
    }

    /// Move `moved` temps in `0..moved` back to their original names.
    fn rollback_phase1(
        &self,
        idxs: &[usize; ROW_CAP],
        temp: &[[u8; NAME_MAX]; ROW_CAP],
        temp_len: &[u8; ROW_CAP],
        moved: usize,
    ) -> bool {
        let mut failed = false;
        let mut j = moved;
        while j > 0 {
            j -= 1;
            let i = idxs[j];
            let mut tpath = [0u8; PATH_CAP];
            let mut opath = [0u8; PATH_CAP];
            let tno = core::str::from_utf8(&temp[j][..temp_len[j] as usize]).unwrap_or("");
            let ono = self.row_name(i);
            let (Some(tl), Some(ol)) = (self.join(tno, &mut tpath), self.join(ono, &mut opath)) else {
                failed = true;
                continue;
            };
            let (Ok(tp), Ok(op)) = (
                core::str::from_utf8(&tpath[..tl]),
                core::str::from_utf8(&opath[..ol]),
            ) else {
                failed = true;
                continue;
            };
            if fs::rename_code(tp, op) != 0 {
                failed = true;
            }
        }
        failed
    }

    /// Undo a phase-2 failure: finals already placed are moved back to their
    /// temp names, then every temp (including the failed one) returns to its
    /// original source name.
    fn rollback_phase2(
        &self,
        idxs: &[usize; ROW_CAP],
        temp: &[[u8; NAME_MAX]; ROW_CAP],
        temp_len: &[u8; ROW_CAP],
        total: usize,
        done: usize,
    ) -> bool {
        let mut failed = false;
        let mut j = done;
        while j > 0 {
            j -= 1;
            let i = idxs[j];
            let mut fpath = [0u8; PATH_CAP];
            let mut tpath = [0u8; PATH_CAP];
            let target = self.new_name(i);
            let tno = core::str::from_utf8(&temp[j][..temp_len[j] as usize]).unwrap_or("");
            let (Some(fl), Some(tl)) = (self.join(target, &mut fpath), self.join(tno, &mut tpath)) else {
                failed = true;
                continue;
            };
            let (Ok(fp), Ok(tp)) = (
                core::str::from_utf8(&fpath[..fl]),
                core::str::from_utf8(&tpath[..tl]),
            ) else {
                failed = true;
                continue;
            };
            if fs::rename_code(fp, tp) != 0 {
                failed = true;
            }
        }
        let mut k = 0usize;
        while k < total {
            let i = idxs[k];
            let mut tpath = [0u8; PATH_CAP];
            let mut opath = [0u8; PATH_CAP];
            let tno = core::str::from_utf8(&temp[k][..temp_len[k] as usize]).unwrap_or("");
            let ono = self.row_name(i);
            let (Some(tl), Some(ol)) = (self.join(tno, &mut tpath), self.join(ono, &mut opath)) else {
                failed = true;
                k += 1;
                continue;
            };
            let (Ok(tp), Ok(op)) = (
                core::str::from_utf8(&tpath[..tl]),
                core::str::from_utf8(&opath[..ol]),
            ) else {
                failed = true;
                k += 1;
                continue;
            };
            if fs::rename_code(tp, op) != 0 {
                failed = true;
            }
            k += 1;
        }
        failed
    }
}

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut i = 0usize;
    while i < a.len() {
        let x = if a[i].is_ascii_uppercase() { a[i] + 32 } else { a[i] };
        let y = if b[i].is_ascii_uppercase() { b[i] + 32 } else { b[i] };
        if x != y {
            return false;
        }
        i += 1;
    }
    true
}

fn push_dec(out: &mut [u8], mut n: usize, mut v: u32) -> usize {
    let mut digits = [0u8; 10];
    let mut dn = 0usize;
    loop {
        digits[dn] = b'0' + (v % 10) as u8;
        dn += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    while dn > 0 {
        dn -= 1;
        if n < out.len() {
            out[n] = digits[dn];
            n += 1;
        }
    }
    n
}

fn temp_candidate(k: usize, attempt: u32, out: &mut [u8; NAME_MAX]) -> usize {
    let prefix = b".nvbrtmp_";
    let mut n = 0usize;
    out[..prefix.len()].copy_from_slice(prefix);
    n += prefix.len();
    n = push_dec(out, n, k as u32);
    if attempt > 0 {
        if n < NAME_MAX {
            out[n] = b'_';
            n += 1;
        }
        n = push_dec(out, n, attempt);
    }
    n.min(NAME_MAX)
}

fn path_rect() -> (i16, i16, i16, i16) {
    let x = ui::px(20);
    let y = ui::px(64);
    let w = (ui::cw() - x - ui::px(102)).max(ui::px(120));
    (x, y, w, ui::px(28))
}

fn refresh_rect() -> (i16, i16, i16, i16) {
    let r = path_rect();
    let w = ui::px(74);
    (ui::cw() - ui::px(20) - w, r.1, w, r.3)
}

fn tab_rect(i: usize) -> (i16, i16, i16, i16) {
    let x = ui::px(20) + (i as i16) * ui::px(122);
    (x, ui::px(100), ui::px(114), ui::px(30))
}

fn card_rect() -> (i16, i16, i16, i16) {
    (ui::px(20), ui::px(138), ui::cw() - ui::px(40), ui::px(106))
}

fn field_y() -> i16 {
    ui::px(150)
}

fn field_h() -> i16 {
    ui::px(28)
}

fn seq_tmpl_rect() -> (i16, i16, i16, i16) { (ui::px(72), field_y(), ui::px(250), field_h()) }
fn seq_start_rect() -> (i16, i16, i16, i16) { (ui::px(372), field_y(), ui::px(56), field_h()) }
fn seq_step_rect() -> (i16, i16, i16, i16) { (ui::px(476), field_y(), ui::px(56), field_h()) }
fn seq_digits_rect() -> (i16, i16, i16, i16) { (ui::px(580), field_y(), ui::px(50), field_h()) }

fn find_rect() -> (i16, i16, i16, i16) { (ui::px(72), field_y(), ui::px(200), field_h()) }
fn repl_rect() -> (i16, i16, i16, i16) { (ui::px(336), field_y(), ui::px(200), field_h()) }
fn rx_pat_rect() -> (i16, i16, i16, i16) { (ui::px(72), field_y(), ui::px(280), field_h()) }
fn rx_repl_rect() -> (i16, i16, i16, i16) { (ui::px(420), field_y(), ui::px(240), field_h()) }

fn checkbox_rect(x: i16, y: i16, label: &str) -> (i16, i16, i16, i16) {
    (x, y, ui::px(22) + ui::width(label), ui::px(20))
}

fn cb_seq_keep_rect() -> (i16, i16, i16, i16) {
    checkbox_rect(ui::px(72), ui::px(190), ui::l("保留扩展名", "Keep extension"))
}
fn cb_find_case_rect() -> (i16, i16, i16, i16) {
    checkbox_rect(ui::px(552), field_y() + ui::px(4), ui::l("区分大小写", "Match case"))
}
fn cb_find_keep_rect() -> (i16, i16, i16, i16) {
    checkbox_rect(ui::px(652), field_y() + ui::px(4), ui::l("保留扩展名", "Keep ext"))
}
fn cb_rx_case_rect() -> (i16, i16, i16, i16) {
    checkbox_rect(ui::px(72), ui::px(190), ui::l("忽略大小写", "Ignore case"))
}
fn cb_rx_keep_rect() -> (i16, i16, i16, i16) {
    checkbox_rect(ui::px(196), ui::px(190), ui::l("保留扩展名", "Keep extension"))
}

fn summary_y() -> i16 {
    ui::px(252)
}

fn select_all_rect() -> (i16, i16, i16, i16) {
    let w = ui::px(62);
    let ex = execute_rect();
    (ex.0 - ui::px(8) - w, summary_y(), w, ui::px(30))
}

fn execute_rect() -> (i16, i16, i16, i16) {
    let w = ui::px(112);
    (ui::cw() - ui::px(20) - w, summary_y(), w, ui::px(30))
}

fn list_rect() -> (i16, i16, i16, i16) {
    let x = ui::px(20);
    let y = ui::px(290);
    let bottom = ui::ch() - ui::px(52);
    (x, y, ui::cw() - ui::px(40), (bottom - y).max(ui::px(80)))
}

fn row_pitch() -> i16 {
    ui::px(30)
}

fn visible_rows() -> usize {
    let r = list_rect();
    let room = r.3 - ui::px(12);
    if room <= row_pitch() / 2 {
        1
    } else {
        (room / row_pitch()) as usize
    }
}

fn row_rect(pos: usize, scroll: usize) -> (i16, i16, i16, i16) {
    let lr = list_rect();
    let j = pos.saturating_sub(scroll) as i16;
    (lr.0 + ui::px(4), lr.1 + ui::px(6) + j * row_pitch(),
     lr.2 - ui::px(8), row_pitch() - ui::px(4))
}

fn modal_rect() -> (i16, i16, i16, i16) {
    let w = ui::px(380);
    let h = ui::px(170);
    ((ui::cw() - w) / 2, (ui::ch() - h) / 2, w, h)
}

fn modal_ok_rect() -> (i16, i16, i16, i16) {
    let m = modal_rect();
    let w = ui::px(96);
    let h = ui::px(30);
    (m.0 + m.2 - ui::px(18) - w, m.1 + m.3 - ui::px(14) - h, w, h)
}

fn modal_cancel_rect() -> (i16, i16, i16, i16) {
    let ok = modal_ok_rect();
    (ok.0 - ui::px(8) - ui::px(84), ok.1, ui::px(84), ok.3)
}

fn draw_checkbox(w: &mut wm::Win, x: i16, y: i16, label: &str, on: bool, accent: u32) {
    let s = ui::px(16);
    let yy = y + (ui::px(20) - s) / 2;
    w.round_fill(x, yy, s, s, ui::px(4) as u8, if on { accent } else { ui::bg() });
    w.round_frame(x, yy, s, s, ui::px(4) as u8, if on { accent } else { ui::line() });
    if on {
        w.fill(x + ui::px(4), yy + ui::px(7), ui::px(8), ui::px(2), ui::on_color(accent));
    }
    w.text(x + ui::px(22), y + ui::px(3), ui::text(), label);
}

fn draw_field(w: &mut wm::Win, r: (i16, i16, i16, i16), text: &str, focused: bool, accent: u32) {
    w.round_fill(r.0, r.1, r.2, r.3, ui::px(6) as u8, ui::bg());
    w.round_frame(r.0, r.1, r.2, r.3, ui::px(6) as u8, if focused { accent } else { ui::line() });
    let inner = ui::fit(text, r.2 - ui::px(14));
    w.text(r.0 + ui::px(7), r.1 + (r.3 - 14) / 2, ui::text(), inner);
    if focused {
        let tx = r.0 + ui::px(7) + ui::width(inner);
        w.fill(tx, r.1 + ui::px(6), ui::px(2).max(1), r.3 - ui::px(12), accent);
    }
}

fn draw_field_label(w: &mut wm::Win, x: i16, y: i16, label: &str) {
    w.text(x, y, ui::dim(), label);
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());

    /* ---- header ---- */
    win.text_big(ui::px(20), ui::px(12), ui::text(), ui::l("批量重命名", "Batch Rename"));
    win.text(ui::px(20), ui::px(38), ui::dim(),
             ui::l("序列命名 · 查找替换 · 正则改名，先预览再执行",
                   "Sequence, find & replace, regex - preview before applying"));
    win.fill(ui::px(20), ui::px(56), ui::cw() - ui::px(40), 1, ui::line());
    win.round_fill(ui::px(20), ui::px(56), ui::px(44), ui::px(3), ui::px(2) as u8, accent);

    /* ---- directory row ---- */
    let pr = path_rect();
    draw_field(win, pr, st.path_str(), st.focus == FOCUS_PATH, accent);
    let rr = refresh_rect();
    ui::ghost(win, rr.0, rr.1, rr.2, rr.3, ui::l("刷新", "Refresh"));

    /* ---- mode tabs ---- */
    let tabs = [
        ui::l("序列命名", "Sequence"),
        ui::l("查找替换", "Find & Replace"),
        ui::l("正则改名", "Regex"),
    ];
    for (i, label) in tabs.iter().enumerate() {
        let r = tab_rect(i);
        if st.mode == i as u8 {
            ui::button(win, r.0, r.1, r.2, r.3, label, accent);
        } else {
            ui::ghost(win, r.0, r.1, r.2, r.3, label);
        }
    }

    /* ---- parameter card ---- */
    let cr = card_rect();
    ui::card(win, cr.0, cr.1, cr.2, cr.3);
    let ly = field_y() + ui::px(7);
    match st.mode {
        MODE_SEQ => {
            draw_field_label(win, ui::px(32), ly, ui::l("模板", "Pattern"));
            draw_field(win, seq_tmpl_rect(), st.seq_tmpl.str(), st.focus == FOCUS_SEQ_TMPL, accent);
            draw_field_label(win, ui::px(338), ly, ui::l("起始", "Start"));
            draw_field(win, seq_start_rect(), st.seq_start.str(), st.focus == FOCUS_SEQ_START, accent);
            draw_field_label(win, ui::px(442), ly, ui::l("步长", "Step"));
            draw_field(win, seq_step_rect(), st.seq_step.str(), st.focus == FOCUS_SEQ_STEP, accent);
            draw_field_label(win, ui::px(546), ly, ui::l("位数", "Digits"));
            draw_field(win, seq_digits_rect(), st.seq_digits.str(), st.focus == FOCUS_SEQ_DIGITS, accent);
            let cb = cb_seq_keep_rect();
            draw_checkbox(win, cb.0, cb.1, ui::l("保留扩展名", "Keep extension"),
                          st.seq_keep_ext, accent);
            win.text(ui::px(210), ui::px(193), ui::dim(),
                     ui::l("{name}=原名  {n}=序号  {ext}=带点扩展名  {{ }} 字面花括号",
                           "{name}=stem  {n}=number  {ext}=.ext  {{ }} literal"));
        }
        MODE_FIND => {
            draw_field_label(win, ui::px(32), ly, ui::l("查找", "Find"));
            draw_field(win, find_rect(), st.find.str(), st.focus == FOCUS_FIND, accent);
            draw_field_label(win, ui::px(286), ly, ui::l("替换为", "Replace"));
            draw_field(win, repl_rect(), st.repl.str(), st.focus == FOCUS_REPL, accent);
            let c1 = cb_find_case_rect();
            draw_checkbox(win, c1.0, c1.1, ui::l("区分大小写", "Match case"),
                          st.find_match_case, accent);
            let c2 = cb_find_keep_rect();
            draw_checkbox(win, c2.0, c2.1, ui::l("保留扩展名", "Keep ext"),
                          st.find_keep_ext, accent);
            win.text(ui::px(72), ui::px(193), ui::dim(),
                     ui::l("替换全部出现；保留扩展名时只改主名，扩展名保持不变。",
                           "Replaces every occurrence; keep-ext edits the stem only."));
        }
        _ => {
            draw_field_label(win, ui::px(32), ly, ui::l("正则", "Regex"));
            draw_field(win, rx_pat_rect(), st.rx_pat.str(), st.focus == FOCUS_RX_PAT, accent);
            draw_field_label(win, ui::px(368), ly, ui::l("替换为", "Replace"));
            draw_field(win, rx_repl_rect(), st.rx_repl.str(), st.focus == FOCUS_RX_REPL, accent);
            let c1 = cb_rx_case_rect();
            draw_checkbox(win, c1.0, c1.1, ui::l("忽略大小写", "Ignore case"),
                          st.rx_ignore_case, accent);
            let c2 = cb_rx_keep_rect();
            draw_checkbox(win, c2.0, c2.1, ui::l("保留扩展名", "Keep extension"),
                          st.rx_keep_ext, accent);
            win.text(ui::px(340), ui::px(193), ui::dim(),
                     ui::l("分组 $1-$9 · $0/$& 整体 · $$ 字面 $",
                           "Groups $1-$9, $0/$& whole, $$ literal $"));
        }
    }

    /* ---- summary row ---- */
    let (sel, ren, err) = st.counts();
    let sy = summary_y() + ui::px(8);
    if !st.global_error.is_empty() {
        win.text(ui::px(20), sy, ui::danger(), ui::fit(st.global_error, ui::cw() - ui::px(20) - select_all_rect().2 - ui::px(8) - ui::px(20)));
    } else {
        let mut b = ui::Buf::new();
        b.s(ui::l("已选 ", "Selected ")).num(sel as u32)
            .s(ui::l(" 项 · 将重命名 ", " - rename "))
            .num(ren as u32)
            .s(ui::l(" 项", ""));
        if err > 0 {
            b.s(ui::l(" · 错误 ", " - errors ")).num(err as u32);
            win.text(ui::px(20), sy, ui::warn(), b.str());
        } else {
            win.text(ui::px(20), sy, ui::text(), b.str());
        }
        if st.truncated {
            win.text(ui::px(20) + ui::width(b.str()) + ui::px(10), sy, ui::dim(),
                     ui::l("（目录条目较多，仅显示前 128 项）", "(showing first 128 entries)"));
        }
    }
    let sar = select_all_rect();
    ui::ghost(win, sar.0, sar.1, sar.2, sar.3,
              if st.all_selected() { ui::l("全不选", "None") } else { ui::l("全选", "All") });
    let er = execute_rect();
    let can = ren > 0 && err == 0;
    ui::button(win, er.0, er.1, er.2, er.3, ui::l("执行重命名", "Rename"), if can { accent } else { ui::line() });

    /* ---- preview list ---- */
    let lr = list_rect();
    ui::card(win, lr.0, lr.1, lr.2, lr.3);
    if st.row_count == 0 {
        let msg = if !st.global_error.is_empty() {
            ui::l("当前没有可显示的文件", "No files to show")
        } else {
            ui::l("目录为空", "This folder is empty")
        };
        ui::empty(win, lr.0 + ui::px(16), lr.1 + ui::px(20), msg);
    } else {
        let vis = visible_rows();
        let end = (st.scroll + vis).min(st.row_count);
        for i in st.scroll..end {
            let r = row_rect(i, st.scroll);
            let kind = st.kinds[i];
            let selected = st.selected[i];
            if i % 2 == 1 {
                win.round_fill(r.0, r.1, r.2, r.3, ui::px(5) as u8, ui::row_bg());
            }
            /* checkbox */
            let cs = ui::px(14);
            let cx = r.0 + ui::px(10);
            let cy = r.1 + (r.3 - cs) / 2;
            win.round_fill(cx, cy, cs, cs, ui::px(3) as u8,
                           if selected { accent } else { ui::bg() });
            win.round_frame(cx, cy, cs, cs, ui::px(3) as u8,
                            if selected { accent } else { ui::line() });
            if selected {
                win.fill(cx + ui::px(4), cy + ui::px(6), ui::px(6), ui::px(2), ui::on_color(accent));
            }
            let ty = r.1 + (r.3 - 14) / 2;
            let old_x = cx + cs + ui::px(8);
            let old_w = ui::px(248);
            win.text(old_x, ty, if selected { ui::text() } else { ui::dim() },
                     ui::fit(st.row_name(i), old_w));
            let arrow_x = old_x + old_w + ui::px(6);
            win.text(arrow_x, ty, ui::dim(), "→");
            let new_x = arrow_x + ui::width("→") + ui::px(8);
            let new_w = (r.0 + r.2 - ui::px(12) - new_x).max(40);
            match kind {
                PLAN_RENAME => {
                    win.text(new_x, ty, ui::good(), ui::fit(st.new_name(i), new_w));
                }
                PLAN_UNCHANGED => {
                    win.text(new_x, ty, ui::dim(), ui::l("不变", "unchanged"));
                }
                PLAN_ERROR => {
                    let mut b = ui::Buf::new();
                    if st.new_len[i] > 0 {
                        b.s(st.new_name(i)).s("  ");
                    }
                    b.s(st.notes[i]);
                    win.text(new_x, ty, ui::danger(), ui::fit(b.str(), new_w));
                }
                _ => {
                    win.text(new_x, ty, ui::dim(), ui::l("未选择", "not selected"));
                }
            }
        }
        if st.row_count > vis {
            let track_h = lr.3 - ui::px(16);
            let tx = lr.0 + lr.2 - ui::px(9);
            let ty = lr.1 + ui::px(8);
            win.round_fill(tx, ty, ui::px(4), track_h, ui::px(2) as u8, ui::line());
            let thumb_h = (track_h * vis as i16 / st.row_count as i16).max(ui::px(16));
            let max_scroll = st.row_count.saturating_sub(vis).max(1) as i16;
            let off = (track_h - thumb_h) * st.scroll as i16 / max_scroll;
            win.round_fill(tx, ty + off, ui::px(4), thumb_h, ui::px(2) as u8, accent);
        }
    }

    /* ---- footer status ---- */
    let fy = ui::ch() - ui::px(32);
    if st.status_kind == 1 {
        let mut b = ui::Buf::new();
        b.s(ui::l("已重命名 ", "Renamed ")).num(st.status_count as u32).s(ui::l(" 项", " items"));
        win.text(ui::px(20), fy, ui::good(), b.str());
    } else if st.status_kind == 2 {
        let mut b = ui::Buf::new();
        b.s(ui::l("重命名失败：", "Rename failed: ")).s(st.status_note);
        if st.status_rb_fail {
            b.s(ui::l("；部分文件未能回滚，请检查目录", "; rollback incomplete, check the folder"));
        }
        win.text(ui::px(20), fy, ui::danger(), ui::fit(b.str(), ui::cw() - ui::px(40)));
    } else if st.status_kind == 3 {
        win.text(ui::px(20), fy, ui::warn(), ui::fit(st.status_note, ui::cw() - ui::px(40)));
    } else {
        win.text(ui::px(20), fy, ui::dim(),
                 ui::l("F5 刷新 · Ctrl+Enter 执行 · Tab 切换字段 · 点击行勾选/取消",
                       "F5 refresh - Ctrl+Enter rename - Tab field - click a row to toggle"));
    }

    /* ---- confirmation dialog ---- */
    if st.confirm {
        let m = modal_rect();
        win.round_fill(m.0 - ui::px(3), m.1 - ui::px(3), m.2 + ui::px(6), m.3 + ui::px(6),
                       ui::px(10) as u8, ui::line());
        win.round_fill(m.0, m.1, m.2, m.3, ui::px(8) as u8, ui::card_bg());
        win.round_frame(m.0, m.1, m.2, m.3, ui::px(8) as u8, ui::line());
        win.text(m.0 + ui::px(18), m.1 + ui::px(14), ui::text(),
                 ui::l("确认批量重命名", "Confirm batch rename"));
        win.fill(m.0 + ui::px(18), m.1 + ui::px(40), m.2 - ui::px(36), 1, ui::line());
        let mut b = ui::Buf::new();
        b.s(ui::l("将重命名 ", "Rename ")).num(ren as u32).s(ui::l(" 个文件。", " files."));
        win.text(m.0 + ui::px(18), m.1 + ui::px(54), ui::text(), ui::fit(b.str(), m.2 - ui::px(36)));
        win.text(m.0 + ui::px(18), m.1 + ui::px(76), ui::dim(),
                 ui::fit(ui::l("先移动到临时名再落位；失败会尽量自动回滚。",
                               "Sources move to temp names first; failures roll back."),
                         m.2 - ui::px(36)));
        let ok = modal_ok_rect();
        let can_ok = modal_cancel_rect();
        ui::ghost(win, can_ok.0, can_ok.1, can_ok.2, can_ok.3, ui::l("取消", "Cancel"));
        ui::button(win, ok.0, ok.1, ok.2, ok.3, ui::l("确认", "Confirm"), accent);
    }

    win.invalidate();
}

fn in_rect(r: (i16, i16, i16, i16), x: i32, y: i32) -> bool {
    ui::inside(r, x, y)
}

fn click(win: &mut wm::Win, st: &mut State, x: i32, y: i32, accent: u32) -> bool {
    /* confirmation modal eats every click while open */
    if st.confirm {
        if in_rect(modal_ok_rect(), x, y) {
            st.confirm = false;
            st.execute();
        } else if in_rect(modal_cancel_rect(), x, y) {
            st.confirm = false;
        }
        return true;
    }

    /* text fields */
    let mut focus_hit = FOCUS_NONE;
    if in_rect(path_rect(), x, y) {
        focus_hit = FOCUS_PATH;
    } else {
        match st.mode {
            MODE_SEQ => {
                for (f, r) in [
                    (FOCUS_SEQ_TMPL, seq_tmpl_rect()),
                    (FOCUS_SEQ_START, seq_start_rect()),
                    (FOCUS_SEQ_STEP, seq_step_rect()),
                    (FOCUS_SEQ_DIGITS, seq_digits_rect()),
                ] {
                    if in_rect(r, x, y) {
                        focus_hit = f;
                        break;
                    }
                }
            }
            MODE_FIND => {
                if in_rect(find_rect(), x, y) {
                    focus_hit = FOCUS_FIND;
                } else if in_rect(repl_rect(), x, y) {
                    focus_hit = FOCUS_REPL;
                }
            }
            _ => {
                if in_rect(rx_pat_rect(), x, y) {
                    focus_hit = FOCUS_RX_PAT;
                } else if in_rect(rx_repl_rect(), x, y) {
                    focus_hit = FOCUS_RX_REPL;
                }
            }
        }
    }
    if focus_hit != FOCUS_NONE {
        if st.focus == FOCUS_PATH && focus_hit != FOCUS_PATH {
            st.restore_path_from_dir();
        }
        st.focus = focus_hit;
        return true;
    }

    /* Refresh applies the path being edited instead of discarding it. */
    if in_rect(refresh_rect(), x, y) {
        st.focus = FOCUS_NONE;
        st.status_kind = 0;
        st.status_note = "";
        st.status_rb_fail = false;
        st.reload();
        return true;
    }

    /* leaving path edit by clicking elsewhere restores loaded dir */
    if st.focus == FOCUS_PATH {
        st.restore_path_from_dir();
        st.focus = FOCUS_NONE;
    }

    for i in 0..3usize {
        if in_rect(tab_rect(i), x, y) {
            st.mode = i as u8;
            st.focus = FOCUS_NONE;
            st.confirm = false;
            st.compute_plans();
            return true;
        }
    }
    /* checkboxes depend on the active mode */
    match st.mode {
        MODE_SEQ => {
            if in_rect(cb_seq_keep_rect(), x, y) {
                st.seq_keep_ext = !st.seq_keep_ext;
                st.compute_plans();
                return true;
            }
        }
        MODE_FIND => {
            if in_rect(cb_find_case_rect(), x, y) {
                st.find_match_case = !st.find_match_case;
                st.compute_plans();
                return true;
            }
            if in_rect(cb_find_keep_rect(), x, y) {
                st.find_keep_ext = !st.find_keep_ext;
                st.compute_plans();
                return true;
            }
        }
        _ => {
            if in_rect(cb_rx_case_rect(), x, y) {
                st.rx_ignore_case = !st.rx_ignore_case;
                st.compute_plans();
                return true;
            }
            if in_rect(cb_rx_keep_rect(), x, y) {
                st.rx_keep_ext = !st.rx_keep_ext;
                st.compute_plans();
                return true;
            }
        }
    }
    if in_rect(select_all_rect(), x, y) {
        let all = st.all_selected();
        for i in 0..st.row_count {
            st.selected[i] = !all;
        }
        st.compute_plans();
        return true;
    }
    if in_rect(execute_rect(), x, y) {
        let (_, ren, err) = st.counts();
        if ren == 0 {
            st.status_kind = 3;
            st.status_note = "请先勾选至少一个要重命名的文件";
            st.status_rb_fail = false;
        } else if err > 0 {
            st.status_kind = 3;
            st.status_note = "存在冲突或错误，请先取消勾选相关项或修正输入";
            st.status_rb_fail = false;
        } else {
            st.confirm = true;
        }
        return true;
    }
    /* rows */
    if in_rect(list_rect(), x, y) {
        let lr = list_rect();
        let rel_y = y - (lr.1 + ui::px(6)) as i32;
        if rel_y >= 0 {
            let j = (rel_y / row_pitch() as i32) as usize;
            let vis = visible_rows();
            let i = st.scroll + j;
            if j < vis && i < st.row_count {
                st.selected[i] = !st.selected[i];
                st.compute_plans();
            }
        }
        return true;
    }
    let _ = win;
    let _ = accent;
    true
}

fn on_key(win: &mut wm::Win, st: &mut State, k: u32, mods: u8) -> bool {
    let _ = win;
    if st.confirm {
        if k == wm::KEY_ENTER {
            st.confirm = false;
            st.execute();
            return true;
        }
        if k == wm::KEY_ESC {
            st.confirm = false;
            return true;
        }
        return false;
    }
    if k == wm::KEY_F5 {
        st.focus = FOCUS_NONE;
        st.reload();
        return true;
    }
    if k == wm::KEY_TAB {
        let fields = st.active_fields();
        let cur = fields.iter().position(|&f| f == st.focus);
        let next = if (mods & MOD_SHIFT) != 0 {
            match cur {
                Some(i) => (i + fields.len() - 1) % fields.len(),
                None => fields.len() - 1,
            }
        } else {
            match cur {
                Some(i) => (i + 1) % fields.len(),
                None => 0,
            }
        };
        if st.focus == FOCUS_PATH && fields[next] != FOCUS_PATH {
            st.restore_path_from_dir();
        }
        st.focus = fields[next];
        return true;
    }
    if k == wm::KEY_ESC {
        if st.focus != FOCUS_NONE {
            if st.focus == FOCUS_PATH {
                st.restore_path_from_dir();
            }
            st.focus = FOCUS_NONE;
            return true;
        }
        win.destroy();
        sys::exit(0);
    }
    if (mods & MOD_CTRL) != 0 && k == wm::KEY_ENTER {
        let (_, ren, err) = st.counts();
        if ren == 0 {
            st.status_kind = 3;
            st.status_note = "请先勾选至少一个要重命名的文件";
            st.status_rb_fail = false;
        } else if err > 0 {
            st.status_kind = 3;
            st.status_note = "存在冲突或错误，请先取消勾选相关项或修正输入";
            st.status_rb_fail = false;
        } else {
            st.confirm = true;
        }
        return true;
    }
    if st.focus != FOCUS_NONE {
        match k {
            wm::KEY_ENTER => {
                let was_path = st.focus == FOCUS_PATH;
                st.focus = FOCUS_NONE;
                if was_path {
                    let path = st.path_str();
                    if !path.is_empty() {
                        st.reload();
                    }
                }
                return true;
            }
            wm::KEY_BACK => {
                let changed = if st.focus == FOCUS_PATH {
                    st.path_backspace()
                } else if let Some(f) = st.field_mut(st.focus) {
                    f.backspace()
                } else {
                    false
                };
                if changed && st.focus != FOCUS_PATH {
                    st.compute_plans();
                }
                return true;
            }
            c if (mods & MOD_CTRL) == 0 && (0x20..=0x10FFFF).contains(&c) && c != 0x7F => {
                let changed = if st.focus == FOCUS_PATH {
                    st.path_push_char(c)
                } else if let Some(f) = st.field_mut(st.focus) {
                    f.push_char(c)
                } else {
                    false
                };
                if changed && st.focus != FOCUS_PATH {
                    st.compute_plans();
                }
                return true;
            }
            _ => return true,
        }
    }
    if (mods & MOD_CTRL) == 0 {
        match k {
            wm::KEY_PGUP => {
                let step = visible_rows().max(1);
                st.scroll = st.scroll.saturating_sub(step);
                return true;
            }
            wm::KEY_PGDN => {
                let vis = visible_rows().max(1);
                let max = st.row_count.saturating_sub(vis);
                st.scroll = (st.scroll + vis).min(max);
                return true;
            }
            _ => {}
        }
    }
    false
}

fn poll_launch_slot(st: &mut State, slot: &mut [u8; launch::ARG_MAX]) -> bool {
    let Some(n) = launch::take("renamer", slot) else { return false };
    let path = match core::str::from_utf8(&slot[..n]) {
        Ok(s) if !s.is_empty() => s,
        _ => return false,
    };
    st.set_path(path);
    st.focus = FOCUS_NONE;
    st.confirm = false;
    st.status_kind = 0;
    st.status_note = "";
    st.reload();
    true
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] renamer up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("批量重命名", "Batch Rename"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new();
    st.seq_tmpl.set("{name}_{n}");
    st.seq_start.set("1");
    st.seq_step.set("1");
    st.seq_digits.set("3");
    st.set_path("/Users/alice");

    let mut slot = [0u8; launch::ARG_MAX];
    if !poll_launch_slot(&mut st, &mut slot) {
        if !st.reload() {
            st.set_path("/");
            let _ = st.reload();
        }
    }
    draw(&mut win, &st, accent);

    let mut idle: u32 = 0;
    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    if click(&mut win, &mut st, m.x, m.y, accent) {
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL && !st.confirm => {
                    let vis = visible_rows().max(1);
                    let max = st.row_count.saturating_sub(vis);
                    if m.wheel > 0 {
                        st.scroll = st.scroll.saturating_sub((m.wheel as usize).max(1));
                    } else if m.wheel < 0 {
                        st.scroll = (st.scroll + (-m.wheel as usize).max(1)).min(max);
                    }
                    redraw = true;
                }
                wm::Ev::Key(k, mods) => {
                    if on_key(&mut win, &mut st, k, mods) {
                        redraw = true;
                    }
                }
                wm::Ev::Resize(nw, nh) => {
                    if ui::adopt_client_size(nw as i16, nh as i16) {
                        redraw = true;
                    }
                }
                _ => {}
            }
        }
        idle += 1;
        if idle >= 25 {
            idle = 0;
            if poll_launch_slot(&mut st, &mut slot) {
                redraw = true;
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
