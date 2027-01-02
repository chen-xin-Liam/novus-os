//! Novus OS login, lock screen, user switching and session manager.

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const KEY_BACK: u32 = wm::KEY_BACK;
const KEY_ENTER: u32 = wm::KEY_ENTER;

const DESIGN_W: i16 = 460;
const DESIGN_H: i16 = 350;

const FIELD_X: i16 = 96;
const FIELD_W: i16 = 348;
const USER_Y: i16 = 122;
const PASS_Y: i16 = 158;
const ACTION_Y: i16 = 196;
const EXTRA_Y: i16 = 232;
const POWER_Y: i16 = 268;
const ACC_X0: i16 = 16;
const ACC_W: i16 = 206;
const ACC_GAP: i16 = 6;
const ACC_Y0: i16 = 58;
const ACC_ROW: i16 = 30;
const ACC_H: i16 = 26;

fn as_str(bytes: &[u8], len: usize) -> &str {
    core::str::from_utf8(&bytes[..len]).unwrap_or("")
}

fn trunc_name(bytes: &[u8; 32], len: usize) -> &str {
    let s = as_str(bytes, len);
    let mut end = 0usize;
    let mut n = 0usize;

    for (i, ch) in s.char_indices() {
        if n >= 8 {
            break;
        }
        n += 1;
        end = i + ch.len_utf8();
    }
    &s[..end]
}

fn hit(m: &wm::MouseEvent, x: i16, y: i16, w: i16, h: i16) -> bool {
    let x0 = ui::px(x) as i32;
    let y0 = ui::px(y) as i32;
    let x1 = ui::px(x + w) as i32;
    let y1 = ui::px(y + h) as i32;

    m.x >= x0 && m.x < x1 && m.y >= y0 && m.y < y1
}

fn add_char(buf: &mut [u8], len: &mut usize, key: u32, cap: usize) {
    if key < 0x20 || key > 0x10FFFF {
        return;
    }
    let Some(ch) = core::char::from_u32(key) else { return };
    let mut enc = [0u8; 4];
    let s = ch.encode_utf8(&mut enc);

    if *len + s.len() <= cap {
        buf[*len..*len + s.len()].copy_from_slice(s.as_bytes());
        *len += s.len();
    }
}

fn erase(buf: &mut [u8], len: &mut usize) {
    if *len > 0 {
        *len -= 1;
        while *len > 0 && (buf[*len] & 0xC0) == 0x80 {
            *len -= 1;
        }
        buf[*len] = 0;
    }
}

struct State {
    users: [[u8; 32]; 4],
    slen: [usize; 4],
    count: usize,
    username: [u8; 32],
    user_len: usize,
    password: [u8; 64],
    pass_len: usize,
    active: [u8; 32],
    active_len: usize,
    focus: u8,
    last_state: i64,
    live: bool,
    ready: bool,
    logged: bool,
    locked: bool,
    switching: bool,
    setup: bool,
    add_mode: bool,
    note: &'static str,
}

impl State {
    fn new() -> State {
        let mut s = State {
            users: [[0u8; 32]; 4],
            slen: [0usize; 4],
            count: 0,
            username: [0u8; 32],
            user_len: 0,
            password: [0u8; 64],
            pass_len: 0,
            active: [0u8; 32],
            active_len: 0,
            focus: 0,
            last_state: -2,
            live: false,
            ready: false,
            logged: false,
            locked: false,
            switching: false,
            setup: false,
            add_mode: false,
            note: "",
        };

        s.reload(false);
        if s.setup {
            s.note = "创建首个账户，密码至少 4 字节";
            s.focus = 0;
        } else if s.locked {
            s.focus = 1;
            s.prefill_active();
            s.note = if s.switching {
                "选择要切换的账户，输入密码登录"
            } else {
                "屏幕已锁定：输入密码解锁"
            };
        } else if s.logged {
            s.focus = 1;
            s.note = if s.live { "Live 会话无需登录" } else { "会话已登录" };
        } else if s.ready {
            s.focus = 1;
            if s.count > 0 {
                s.username = s.users[0];
                s.user_len = s.slen[0];
            }
            s.note = "选择账户或输入用户名和密码";
        }
        s
    }

    fn prefill_active(&mut self) {
        if self.active_len > 0 {
            self.username = self.active;
            self.user_len = self.active_len;
        } else if self.count > 0 {
            self.username = self.users[0];
            self.user_len = self.slen[0];
        }
    }

    fn refresh_users(&mut self) {
        let mut n = sys::session_user_count();
        if n < 0 {
            n = 0;
        }
        if n > 4 {
            n = 4;
        }
        self.count = n as usize;
        for i in 0..4usize {
            self.users[i] = [0u8; 32];
            self.slen[i] = 0;
            if i < self.count {
                if let Some((u, l)) = sys::session_user_at(i as u8) {
                    self.users[i] = u;
                    self.slen[i] = l;
                }
            }
        }
    }

    fn refresh_active(&mut self) {
        if let Some((u, l)) = sys::session_whoami() {
            self.active = u;
            self.active_len = l;
        } else {
            self.active = [0u8; 32];
            self.active_len = 0;
        }
    }

    fn reload(&mut self, announce: bool) {
        let st = sys::session_state();
        if st < 0 {
            return;
        }
        let old_locked = self.locked;
        let old_logged = self.logged;
        let old_ready = self.ready;

        self.last_state = st;
        self.live = (st & 1) != 0;
        let auth = (st & 2) != 0;
        self.ready = (st & 4) != 0;
        self.locked = (st & 8) != 0;
        self.switching = (st & 16) != 0;
        self.logged = auth && !self.locked;
        self.setup = !self.live && !self.ready;
        self.refresh_users();
        self.refresh_active();

        if !announce {
            return;
        }
        if self.locked && !old_locked {
            self.add_mode = false;
            self.password = [0u8; 64];
            self.pass_len = 0;
            self.prefill_active();
            self.focus = 1;
            self.note = if self.switching {
                "选择要切换的账户，输入密码登录"
            } else {
                "屏幕已锁定：输入密码解锁"
            };
        } else if !self.locked && old_locked {
            self.add_mode = false;
            self.password = [0u8; 64];
            self.pass_len = 0;
            self.focus = 1;
            self.note = "已解锁";
        } else if self.ready && !old_ready && self.setup {
            self.note = "创建首个账户，密码至少 4 字节";
            self.focus = 0;
        } else if !self.logged && !self.locked && old_logged && self.ready {
            self.add_mode = false;
            self.password = [0u8; 64];
            self.pass_len = 0;
            self.username = [0u8; 32];
            self.user_len = 0;
            self.focus = 0;
            self.note = "已注销";
        }
    }

    fn can_edit_user(&self) -> bool {
        !self.logged || self.add_mode
    }

    fn is_active_selected(&self) -> bool {
        self.active_len > 0
            && self.user_len == self.active_len
            && self.username[..self.user_len] == self.active[..self.active_len]
    }

    fn select_account(&mut self, idx: usize) {
        if idx >= self.count || idx >= 4 {
            return;
        }
        self.username = self.users[idx];
        self.user_len = self.slen[idx];
        self.password = [0u8; 64];
        self.pass_len = 0;
        self.focus = 1;
    }

    fn after_result(&mut self, op: u8, rc: i64) {
        self.password = [0u8; 64];
        self.pass_len = 0;
        if rc == 0 {
            match op {
                1 => {
                    self.note = "账户已创建并登录";
                    self.setup = false;
                    self.logged = true;
                    self.locked = false;
                    self.add_mode = false;
                    self.focus = 1;
                }
                2 => {
                    self.note = "登录成功";
                    self.logged = true;
                    self.locked = false;
                    self.switching = false;
                    self.add_mode = false;
                    self.focus = 1;
                }
                8 => {
                    self.note = "已解锁";
                    self.logged = true;
                    self.locked = false;
                    self.switching = false;
                    self.add_mode = false;
                    self.focus = 1;
                }
                10 => {
                    self.note = "已添加账户";
                    self.add_mode = false;
                    self.username = [0u8; 32];
                    self.user_len = 0;
                    self.focus = 0;
                }
                _ => {}
            }
            self.reload(false);
            if op == 10 {
                self.username = [0u8; 32];
                self.user_len = 0;
            }
            return;
        }
        self.note = match rc {
            -1 => match op {
                2 | 8 => "用户名或密码错误",
                10 => "添加账户失败",
                _ => "操作失败，请重试",
            },
            -2 => "当前会话状态不允许此操作",
            -3 => "尝试次数过多，请 30 秒后再试",
            -4 => "Live 会话不支持该操作",
            -5 => "权限不足或会话已锁定",
            -21 => "用户名无效：不能为空或包含 /",
            -22 => "密码至少需要 4 个可打印字符",
            -23 => "最多支持 4 个本地账户",
            -24 => "用户名已存在",
            -35 => "请先同意使用条款",
            _ => "操作失败，请重试",
        };
        self.reload(false);
    }

    fn submit(&mut self) {
        let op;
        let rc;

        if self.locked {
            if self.user_len == 0 || self.pass_len == 0 {
                self.note = "请输入用户名和密码";
                return;
            }
            op = if self.is_active_selected() { 8 } else { 2 };
            rc = sys::session(op, &self.username, self.user_len,
                              &self.password, self.pass_len);
        } else if self.logged {
            if !self.add_mode {
                return;
            }
            if self.user_len == 0 || self.pass_len < 4 {
                self.note = "请输入用户名，密码至少 4 字节";
                return;
            }
            op = 10;
            rc = sys::session(op, &self.username, self.user_len,
                              &self.password, self.pass_len);
        } else if self.setup {
            if self.user_len == 0 || self.pass_len < 4 {
                self.note = "用户名不能为空，密码至少 4 字节";
                return;
            }
            op = 1;
            rc = sys::session(op, &self.username, self.user_len,
                              &self.password, self.pass_len);
        } else {
            if self.user_len == 0 || self.pass_len == 0 {
                self.note = "请输入用户名和密码";
                return;
            }
            op = 2;
            rc = sys::session(op, &self.username, self.user_len,
                              &self.password, self.pass_len);
        }
        self.after_result(op, rc);
    }

    fn do_lock(&mut self, win: &mut wm::Win) {
        let empty = [0u8; 32];
        let pass = [0u8; 64];
        let rc = sys::session(7, &empty, 0, &pass, 0);

        if rc == 0 {
            self.reload(false);
            self.add_mode = false;
            self.locked = true;
            self.switching = false;
            self.logged = false;
            self.password = [0u8; 64];
            self.pass_len = 0;
            self.prefill_active();
            self.focus = 1;
            self.note = "已锁定：输入密码解锁";
            win.raise();
        } else {
            self.note = "无法锁定当前会话";
        }
    }

    fn do_switch(&mut self, win: &mut wm::Win) {
        let empty = [0u8; 32];
        let pass = [0u8; 64];
        let rc = sys::session(9, &empty, 0, &pass, 0);

        if rc == 0 {
            self.reload(false);
            self.add_mode = false;
            self.locked = true;
            self.switching = true;
            self.logged = false;
            self.password = [0u8; 64];
            self.pass_len = 0;
            self.prefill_active();
            self.focus = 1;
            self.note = "选择要切换的账户，输入密码登录";
            win.raise();
        } else {
            self.note = "无法切换用户";
        }
    }

    fn do_logout(&mut self) {
        let empty = [0u8; 32];
        let pass = [0u8; 64];
        let rc = sys::session(3, &empty, 0, &pass, 0);

        if rc == 0 {
            self.reload(false);
            self.add_mode = false;
            self.logged = false;
            self.locked = false;
            self.switching = false;
            self.username = [0u8; 32];
            self.user_len = 0;
            self.password = [0u8; 64];
            self.pass_len = 0;
            self.focus = 0;
            self.note = "已注销";
        } else {
            self.note = "注销失败";
        }
    }
}

fn draw_field(w: &mut wm::Win, x: i16, y: i16, label: &str, text: &str,
              focused: bool) {
    w.text(ui::px(18), ui::px(y + 6), ui::text(), label);
    w.fill(ui::px(x), ui::px(y), ui::px(FIELD_W), ui::px(28), ui::bg());
    w.frame(ui::px(x), ui::px(y), ui::px(FIELD_W), ui::px(28),
            if focused { ui::accent() } else { ui::line() });
    w.text(ui::px(x + 8), ui::px(y + 6), ui::text(), text);
}

fn draw(w: &mut wm::Win, s: &State, menu: &ui::Menu) {
    let editable = s.can_edit_user();
    let header = if s.setup {
        "首次启动：创建本地账户"
    } else if s.locked {
        if s.switching {
            "切换用户 · 选择账户并输入密码"
        } else {
            "屏幕已锁定 · 输入密码解锁"
        }
    } else if s.logged {
        "会话已登录"
    } else if s.live {
        "Live 会话"
    } else {
        "Novus OS 登录"
    };
    let hint = if s.logged && !s.add_mode {
        "可使用上方按钮锁定、切换用户、注销或添加账户"
    } else if s.logged && s.add_mode {
        "输入新账户名和密码（至少 4 字节），最多 4 个账户"
    } else if s.locked {
        "输入密码后按 Enter 解锁；点击其他账户可切换用户"
    } else if s.setup {
        "管理员账户将用于登录 Novus OS，密码至少 4 字节"
    } else {
        "选择已有账户或输入用户名，密码框按 Enter 提交"
    };

    w.clear();
    ui::shell(w, ui::cw(), ui::ch(), "本地账户", ui::accent());
    w.text(ui::px(18), ui::px(32), if s.locked { ui::warn() } else { ui::dim() },
           header);

    /* Account chips: up to four local accounts in a 2x2 grid. */
    for i in 0..4usize {
        if i >= s.count {
            continue;
        }
        let col = (i % 2) as i16;
        let row = (i / 2) as i16;
        let bx = ACC_X0 + col * (ACC_W + ACC_GAP);
        let by = ACC_Y0 + row * ACC_ROW;
        let label = trunc_name(&s.users[i], s.slen[i]);
        let selected = s.user_len == s.slen[i]
            && s.user_len > 0
            && s.users[i][..s.slen[i]] == s.username[..s.user_len];

        if selected {
            ui::button(w, ui::px(bx), ui::px(by), ui::px(ACC_W), ui::px(ACC_H),
                       label, ui::accent());
        } else {
            ui::ghost(w, ui::px(bx), ui::px(by), ui::px(ACC_W), ui::px(ACC_H),
                      label);
        }
    }

    let uname = as_str(&s.username, s.user_len);
    draw_field(w, FIELD_X, USER_Y, "用户名", uname, editable && s.focus == 0);

    let mut masked = [b' '; 64];
    for ch in masked.iter_mut().take(s.pass_len) {
        *ch = b'*';
    }
    let ptxt = core::str::from_utf8(&masked[..s.pass_len]).unwrap_or("");
    draw_field(w, FIELD_X, PASS_Y, "密码", ptxt, s.focus == 1);

    if s.logged && !s.add_mode {
        ui::button(w, ui::px(96), ui::px(ACTION_Y), ui::px(84), ui::px(28),
                   "锁定", ui::accent());
        ui::button(w, ui::px(186), ui::px(ACTION_Y), ui::px(104), ui::px(28),
                   "切换用户", ui::accent());
        ui::button(w, ui::px(296), ui::px(ACTION_Y), ui::px(84), ui::px(28),
                   "注销", ui::warn());
        ui::ghost(w, ui::px(96), ui::px(EXTRA_Y), ui::px(104), ui::px(26),
                  "添加用户");
    } else if s.logged && s.add_mode {
        ui::button(w, ui::px(96), ui::px(ACTION_Y), ui::px(120), ui::px(28),
                   "创建新用户", ui::accent());
        ui::ghost(w, ui::px(222), ui::px(ACTION_Y), ui::px(84), ui::px(28),
                  "取消");
    } else {
        let label = if s.setup {
            "创建账户"
        } else if s.locked {
            if s.is_active_selected() { "解锁" } else { "切换并登录" }
        } else {
            "登录"
        };
        ui::button(w, ui::px(96), ui::px(ACTION_Y), ui::px(120), ui::px(28),
                   label, ui::accent());
    }
    ui::button(w, ui::px(96), ui::px(POWER_Y), ui::px(96), ui::px(26),
               "关机", ui::warn());
    ui::button(w, ui::px(198), ui::px(POWER_Y), ui::px(96), ui::px(26),
               "重启", ui::accent());
    w.text(ui::px(18), ui::px(300), ui::dim(), s.note);
    w.text(ui::px(18), ui::px(322), ui::dim(), hint);
    menu.draw(w);
    w.invalidate();
}

fn session_menu(menu: &mut ui::Menu, x: i32, y: i32, s: &State) {
    if s.locked {
        menu.set(&[
            ui::MenuItem::new("用户名", 1, 0),
            ui::MenuItem::new("密码", 2, 0),
            ui::MenuItem::new("切换用户", 7, 0),
            ui::MenuItem::new("注销", 3, ui::MENU_DANGER),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new("关机", 4, ui::MENU_DANGER),
            ui::MenuItem::new("重启", 5, 0),
        ]);
    } else if s.logged {
        menu.set(&[
            ui::MenuItem::new("用户名", 1, 0),
            ui::MenuItem::new("密码", 2, 0),
            ui::MenuItem::new("锁定", 6, 0),
            ui::MenuItem::new("切换用户", 7, 0),
            ui::MenuItem::new("注销", 3, ui::MENU_DANGER),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new("关机", 4, ui::MENU_DANGER),
            ui::MenuItem::new("重启", 5, 0),
        ]);
    } else {
        menu.set(&[
            ui::MenuItem::new("用户名", 1, 0),
            ui::MenuItem::new("密码", 2, 0),
            ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
            ui::MenuItem::new("关机", 4, ui::MENU_DANGER),
            ui::MenuItem::new("重启", 5, 0),
        ]);
    }
    menu.open(x, y, ui::cw(), ui::ch());
}

fn handle_menu_action(action: u16, s: &mut State, win: &mut wm::Win) {
    match action {
        1 => s.focus = 0,
        2 => s.focus = 1,
        3 => s.do_logout(),
        4 => { let _ = sys::power_off(); }
        5 => { let _ = sys::reboot(); }
        6 => s.do_lock(win),
        7 => s.do_switch(win),
        _ => {}
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] session manager up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let sys_port = ipc::lookup(sinfo::PORT_NAME).unwrap_or(0);
    let (wx, wy, cw, ch) = ui::window_size(sys_port, DESIGN_W, DESIGN_H);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H, "用户会话") else { sys::exit(2) };
    ui::set_layout(cw, ch, DESIGN_W, DESIGN_H);
    if sys_port != 0 {
        ui::init(sys_port);
    }
    let mut state = State::new();
    let mut menu = ui::Menu::new();
    let mut last_state = state.last_state;
    draw(&mut win, &state, &menu);
    /* The session window deliberately remains the session bootstrap service:
     * dismissing its close button cannot strand the desktop without a way to
     * authenticate, lock, switch user, log out, or request a power transition. */
    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    state.note = "会话窗口保持运行；请登录、锁定、注销或关机";
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    menu.motion(m.x, m.y);
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    session_menu(&mut menu, m.x, m.y, &state);
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        handle_menu_action(action, &mut state, &mut win);
                    } else {
                        menu.close();
                    }
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    session_menu(&mut menu, m.x, m.y, &state);
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC && menu.is_open() => {
                    menu.close();
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Mouse(m)
                    if !menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    /* Account chips. */
                    if (!state.logged || state.locked) && !state.add_mode {
                        for i in 0..state.count.min(4) {
                            let col = (i % 2) as i16;
                            let row = (i / 2) as i16;
                            let bx = ACC_X0 + col * (ACC_W + ACC_GAP);
                            let by = ACC_Y0 + row * ACC_ROW;
                            if hit(&m, bx, by, ACC_W, ACC_H) {
                                state.select_account(i);
                                break;
                            }
                        }
                    }
                    if state.can_edit_user() {
                        if hit(&m, FIELD_X, USER_Y, FIELD_W, 28) {
                            state.focus = 0;
                        } else if hit(&m, FIELD_X, PASS_Y, FIELD_W, 28) {
                            state.focus = 1;
                        }
                    } else if hit(&m, FIELD_X, PASS_Y, FIELD_W, 28) {
                        state.focus = 1;
                    }

                    if state.logged && !state.add_mode {
                        if hit(&m, 96, ACTION_Y, 84, 28) {
                            state.do_lock(&mut win);
                        } else if hit(&m, 186, ACTION_Y, 104, 28) {
                            state.do_switch(&mut win);
                        } else if hit(&m, 296, ACTION_Y, 84, 28) {
                            state.do_logout();
                        } else if hit(&m, 96, EXTRA_Y, 104, 26) {
                            state.add_mode = true;
                            state.username = [0u8; 32];
                            state.user_len = 0;
                            state.password = [0u8; 64];
                            state.pass_len = 0;
                            state.focus = 0;
                            state.note = "输入新用户名和密码";
                        }
                    } else if state.logged && state.add_mode {
                        if hit(&m, 96, ACTION_Y, 120, 28) {
                            state.submit();
                        } else if hit(&m, 222, ACTION_Y, 84, 28) {
                            state.add_mode = false;
                            state.username = [0u8; 32];
                            state.user_len = 0;
                            state.password = [0u8; 64];
                            state.pass_len = 0;
                            state.prefill_active();
                            state.focus = 1;
                            state.note = "已取消添加用户";
                        }
                    } else if hit(&m, 96, ACTION_Y, 120, 28) {
                        state.submit();
                    }

                    if hit(&m, 96, POWER_Y, 96, 26) {
                        let _ = sys::power_off();
                    } else if hit(&m, 198, POWER_Y, 96, 26) {
                        let _ = sys::reboot();
                    }
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Key(key, _mods) => {
                    let editable = state.can_edit_user();
                    if key == KEY_ENTER {
                        if state.logged && !state.add_mode {
                            /* no primary action from the fields */
                        } else if state.focus == 1 {
                            state.submit();
                        } else {
                            state.focus = 1;
                        }
                    } else if key == wm::KEY_TAB {
                        if editable {
                            state.focus = 1 - state.focus;
                        }
                    } else if key == KEY_BACK {
                        if editable {
                            if state.focus == 0 {
                                erase(&mut state.username, &mut state.user_len);
                            } else {
                                erase(&mut state.password, &mut state.pass_len);
                            }
                        }
                    } else if editable {
                        if state.focus == 0 {
                            add_char(&mut state.username, &mut state.user_len, key, 31);
                        } else {
                            add_char(&mut state.password, &mut state.pass_len, key, 63);
                        }
                    }
                    draw(&mut win, &state, &menu);
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        draw(&mut win, &state, &menu);
                    }
                }
                _ => {}
            }
        }
        if sys_port != 0 && ui::poll(sys_port) {
            draw(&mut win, &state, &menu);
        }
        let st = sys::session_state();
        if st >= 0 && st != last_state {
            let was_locked = state.locked;
            last_state = st;
            state.reload(true);
            if state.locked && !was_locked {
                win.raise();
            }
            draw(&mut win, &state, &menu);
        }
        /* B-39: block for a tick between event polls instead of spinning. */
        sys::sleep_ticks(1);
    }
}
