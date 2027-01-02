//! Novus OS - 防火墙基础面板.
//!
//! 纯 ring-3 客户端：规则、简易拦截开关与实时的通过/拦截计数保存在内核
//! net_firewall 模块（/Novus/kernel/core/firewall.cfg），本应用通过 sysinfo
//! 协议（0x0335/0x0336）管理入站/出站规则、查看正在监听/绑定的端口，并
//! 提供“拦截此端口”等简易拦截配置。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 800;
const CH: i16 = 600;
const LIST_X: i16 = 16;
const LIST_Y: i16 = 176;
const LIST_W: i16 = 520;
const LIST_H: i16 = 368;
const ROW_Y0: i16 = 214;
const ROW_H: i16 = 34;
const ROW_VISIBLE: usize = 8;
const SIDE_X: i16 = 552;
const SIDE_Y: i16 = 176;
const SIDE_W: i16 = 232;
const SIDE_H: i16 = 368;
const MAX_LISTENS: usize = 12;
const MODAL_X: i16 = 190;
const MODAL_Y: i16 = 140;
const MODAL_W: i16 = 420;
const MODAL_H: i16 = 330;

const TAB_RECTS: [(i16, i16, i16, i16); 3] = [
    (16, 136, 114, 28),
    (138, 136, 114, 28),
    (260, 136, 114, 28),
];
const ADD_RECT: (i16, i16, i16, i16) = (420, 136, 78, 28);
const EDIT_RECT: (i16, i16, i16, i16) = (504, 136, 78, 28);
const DEL_RECT: (i16, i16, i16, i16) = (588, 136, 78, 28);
const CLEAR_RECT: (i16, i16, i16, i16) = (672, 136, 78, 28);
const BLOCK_PORT_RECT: (i16, i16, i16, i16) = (420, 136, 116, 28);
const LISTEN_REFRESH_RECT: (i16, i16, i16, i16) = (544, 136, 84, 28);
const RESET_RECT: (i16, i16, i16, i16) = (16, CH - 42, 110, 28);
const REFRESH_RECT: (i16, i16, i16, i16) = (134, CH - 42, 90, 28);
const SIDE_TOG_Y: i16 = 216;
const SIDE_TOG_H: i16 = 38;

const ED_DIR: (i16, i16, i16, i16) = (300, 178, 180, 26);
const ED_PROTO: (i16, i16, i16, i16) = (300, 210, 180, 26);
const ED_ACTION: (i16, i16, i16, i16) = (300, 242, 180, 26);
const ED_PORT: (i16, i16, i16, i16) = (300, 274, 180, 26);
const ED_NAME: (i16, i16, i16, i16) = (300, 306, 180, 26);
const ED_ENABLED: (i16, i16, i16, i16) = (300, 338, 180, 26);
const ED_SAVE: (i16, i16, i16, i16) = (300, 410, 86, 28);
const ED_CANCEL: (i16, i16, i16, i16) = (396, 410, 86, 28);

struct Line {
    b: [u8; 256],
    n: usize,
}

impl Line {
    fn new() -> Line {
        Line { b: [0; 256], n: 0 }
    }

    fn s(&mut self, text: &str) {
        for &c in text.as_bytes() {
            if self.n + 1 >= self.b.len() {
                break;
            }
            self.b[self.n] = c;
            self.n += 1;
        }
    }

    fn u(&mut self, mut v: u64) {
        let mut tmp = [0u8; 20];
        let mut k = 0usize;
        if v == 0 {
            self.s("0");
            return;
        }
        while v > 0 && k < tmp.len() {
            tmp[k] = b'0' + (v % 10) as u8;
            v /= 10;
            k += 1;
        }
        while k > 0 {
            k -= 1;
            self.s(core::str::from_utf8(&tmp[k..k + 1]).unwrap_or(""));
        }
    }

    fn text(&self) -> &str {
        core::str::from_utf8(&self.b[..self.n]).unwrap_or("")
    }
}

fn cstr(buf: &[u8]) -> &str {
    let mut n = 0usize;
    while n < buf.len() && buf[n] != 0 {
        n += 1;
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn proto_label(proto: u8) -> &'static str {
    match proto {
        sinfo::FW_PROTO_TCP => "TCP",
        sinfo::FW_PROTO_UDP => "UDP",
        sinfo::FW_PROTO_ICMP => "ICMP",
        _ => ui::l("任意", "Any"),
    }
}

fn proto_from_v6(proto: u8) -> u8 {
    match proto {
        6 => sinfo::FW_PROTO_TCP,
        17 => sinfo::FW_PROTO_UDP,
        1 => sinfo::FW_PROTO_ICMP,
        _ => sinfo::FW_PROTO_ANY,
    }
}

fn action_label(action: u8) -> &'static str {
    if action == sinfo::FW_ACTION_BLOCK {
        ui::l("阻止", "Block")
    } else {
        ui::l("允许", "Allow")
    }
}

fn dir_label(dir: u8) -> &'static str {
    if dir == sinfo::FW_DIR_OUT {
        ui::l("出站", "Outbound")
    } else {
        ui::l("入站", "Inbound")
    }
}

#[derive(Clone, Copy)]
struct RuleView {
    index: u32,
    enabled: bool,
    dir: u8,
    proto: u8,
    action: u8,
    port: u16,
    name: [u8; 24],
}

impl RuleView {
    fn name(&self) -> &str {
        cstr(&self.name)
    }
}

#[derive(Clone, Copy)]
struct ListenView {
    proto: u32,
    port: u32,
    blocked: bool,
    name: [u8; 24],
}

impl ListenView {
    fn name(&self) -> &str {
        cstr(&self.name)
    }
}

#[derive(Clone, Copy)]
struct Editor {
    idx: i32,
    enabled: bool,
    dir: u8,
    proto: u8,
    action: u8,
    port_buf: [u8; 5],
    port_len: usize,
    name_buf: [u8; 24],
    name_len: usize,
    focus: u8, // 0 port, 1 name
}

impl Editor {
    fn new(dir: u8) -> Editor {
        let mut e = Editor {
            idx: -1,
            enabled: true,
            dir,
            proto: sinfo::FW_PROTO_TCP,
            action: sinfo::FW_ACTION_BLOCK,
            port_buf: [0; 5],
            port_len: 0,
            name_buf: [0; 24],
            name_len: 0,
            focus: 0,
        };
        e.set_port(80);
        e
    }

    fn set_port(&mut self, port: u32) {
        self.port_buf = [0; 5];
        self.port_len = 0;
        if port == 0 {
            return;
        }
        let mut tmp = [0u8; 5];
        let mut k = 0usize;
        let mut v = port;
        while v > 0 && k < 5 {
            tmp[k] = b'0' + (v % 10) as u8;
            v /= 10;
            k += 1;
        }
        let mut i = 0usize;
        while k > 0 {
            k -= 1;
            self.port_buf[i] = tmp[k];
            i += 1;
        }
        self.port_len = i;
    }

    fn set_name(&mut self, src: &[u8]) {
        self.name_buf = [0; 24];
        let n = if src.len() > 23 { 23 } else { src.len() };
        let mut i = 0usize;
        while i < n {
            self.name_buf[i] = src[i];
            i += 1;
        }
        self.name_len = n;
    }

    fn port_value(&self) -> Option<u16> {
        if self.port_len == 0 {
            return Some(0);
        }
        let mut v: u32 = 0;
        let mut i = 0usize;
        while i < self.port_len {
            let c = self.port_buf[i];
            if !c.is_ascii_digit() {
                return None;
            }
            v = v * 10 + (c - b'0') as u32;
            if v > 65535 {
                return None;
            }
            i += 1;
        }
        Some(v as u16)
    }

    fn from_rule(r: &RuleView) -> Editor {
        let mut e = Editor::new(r.dir);
        e.idx = r.index as i32;
        e.enabled = r.enabled;
        e.proto = r.proto;
        e.action = r.action;
        e.set_port(r.port as u32);
        e.set_name(&r.name);
        e
    }

    fn from_listen(l: &ListenView) -> Editor {
        let mut e = Editor::new(sinfo::FW_DIR_IN);
        e.proto = proto_from_v6(l.proto as u8);
        if e.proto == sinfo::FW_PROTO_ANY {
            e.proto = sinfo::FW_PROTO_TCP;
        }
        e.action = sinfo::FW_ACTION_BLOCK;
        e.set_port(l.port);
        e.set_name(&l.name);
        e
    }
}

struct State {
    rsp: sinfo::FirewallRsp,
    have: bool,
    note: &'static str,
    tab: u8, // 0 inbound rules, 1 outbound rules, 2 listening ports
    page: usize,
    selected: usize,
    rule_n: usize,
    rules: [RuleView; sinfo::FW_RULE_MAX],
    listen_n: usize,
    listens: [ListenView; MAX_LISTENS],
    editor: Option<Editor>,
    editor_note: &'static str,
    confirm_clear: bool,
    ticks: u32,
}

fn empty_rule() -> RuleView {
    RuleView {
        index: 0,
        enabled: false,
        dir: 0,
        proto: 0,
        action: 0,
        port: 0,
        name: [0; 24],
    }
}

fn empty_listen() -> ListenView {
    ListenView {
        proto: 0,
        port: 0,
        blocked: false,
        name: [0; 24],
    }
}

impl State {
    fn new(port: u64) -> State {
        let mut st = State {
            rsp: sinfo::FirewallRsp::default(),
            have: false,
            note: "",
            tab: 0,
            page: 0,
            selected: 0,
            rule_n: 0,
            rules: [empty_rule(); sinfo::FW_RULE_MAX],
            listen_n: 0,
            listens: [empty_listen(); MAX_LISTENS],
            editor: None,
            editor_note: "",
            confirm_clear: false,
            ticks: 0,
        };
        st.reload(port);
        st
    }

    fn reload(&mut self, port: u64) {
        let Some(r) = sinfo::firewall_query(port) else {
            self.have = false;
            self.note = ui::l("无法连接系统服务", "sysinfo unavailable");
            return;
        };
        self.rsp = r;
        self.have = true;
        let rn = if r.rule_count as usize > sinfo::FW_RULE_MAX {
            sinfo::FW_RULE_MAX
        } else {
            r.rule_count as usize
        };
        self.rule_n = 0;
        let mut i = 0usize;
        while i < rn {
            if let Some(q) = sinfo::firewall_get_rule(port, i as u32) {
                if q.status == sinfo::FW_STATUS_OK {
                    self.rules[i] = RuleView {
                        index: q.rule_index,
                        enabled: q.rule_enabled != 0,
                        dir: q.rule_direction as u8,
                        proto: q.rule_proto as u8,
                        action: q.rule_action as u8,
                        port: q.rule_port as u16,
                        name: q.rule_name,
                    };
                    self.rule_n = i + 1;
                } else {
                    break;
                }
            } else {
                break;
            }
            i += 1;
        }
        let ln = if r.listen_count as usize > MAX_LISTENS {
            MAX_LISTENS
        } else {
            r.listen_count as usize
        };
        self.listen_n = 0;
        let mut j = 0usize;
        while j < ln {
            if let Some(q) = sinfo::firewall_listen(port, j as u32) {
                if q.status == sinfo::FW_STATUS_OK {
                    self.listens[j] = ListenView {
                        proto: q.listen_proto,
                        port: q.listen_port,
                        blocked: q.listen_blocked != 0,
                        name: q.listen_name,
                    };
                    self.listen_n = j + 1;
                } else {
                    break;
                }
            } else {
                break;
            }
            j += 1;
        }
        let max_sel = if self.tab == 2 {
            self.listen_n
        } else {
            self.rule_n
        };
        if self.selected >= max_sel {
            self.selected = 0;
        }
        self.clamp_page();
    }

    fn refresh_summary(&mut self, port: u64) {
        if let Some(r) = sinfo::firewall_query(port) {
            self.rsp = r;
            self.have = true;
        }
    }

    fn active_count(&self) -> usize {
        if self.tab == 2 {
            self.listen_n
        } else {
            let dir = if self.tab == 1 { sinfo::FW_DIR_OUT } else { sinfo::FW_DIR_IN };
            let mut n = 0usize;
            let mut i = 0usize;
            while i < self.rule_n {
                if self.rules[i].dir == dir {
                    n += 1;
                }
                i += 1;
            }
            n
        }
    }

    fn clamp_page(&mut self) {
        if self.tab == 2 {
            self.page = 0;
            return;
        }
        let n = self.active_count();
        let pages = if n == 0 { 1 } else { (n + ROW_VISIBLE - 1) / ROW_VISIBLE };
        if self.page >= pages {
            self.page = pages - 1;
        }
    }

    fn filtered(&self) -> ([usize; sinfo::FW_RULE_MAX], usize) {
        let dir = if self.tab == 1 { sinfo::FW_DIR_OUT } else { sinfo::FW_DIR_IN };
        let mut out = [0usize; sinfo::FW_RULE_MAX];
        let mut n = 0usize;
        let mut i = 0usize;
        while i < self.rule_n {
            if self.rules[i].dir == dir {
                out[n] = i;
                n += 1;
            }
            i += 1;
        }
        (out, n)
    }

    fn after_op(&mut self, port: u64, status: u32, ok_note: &'static str) -> bool {
        if status == sinfo::FW_STATUS_OK {
            self.reload(port);
            self.note = ok_note;
            true
        } else {
            self.note = match status {
                sinfo::FW_STATUS_INVALID => ui::l("规则无效，未保存", "Invalid rule"),
                sinfo::FW_STATUS_FULL => ui::l("规则数量已满（16 条）", "Rule table full"),
                sinfo::FW_STATUS_NOTFOUND => ui::l("规则不存在", "Rule not found"),
                _ => ui::l("操作失败", "Operation failed"),
            };
            self.reload(port);
            false
        }
    }

    fn toggle_cfg(&mut self, port: u64, which: usize) {
        if !self.have {
            return;
        }
        let r = &self.rsp;
        let mut en = r.enabled != 0;
        let mut bin = r.block_all_inbound != 0;
        let mut bout = r.block_all_outbound != 0;
        let mut bicmp = r.block_icmp != 0;
        match which {
            0 => en = !en,
            1 => bin = !bin,
            2 => bout = !bout,
            3 => bicmp = !bicmp,
            _ => return,
        }
        let st = sinfo::firewall_set_config(port, en, bin, bout, bicmp)
            .map(|r| r.status)
            .unwrap_or(sinfo::FW_STATUS_INVALID);
        self.confirm_clear = false;
        self.after_op(port, st, ui::l("拦截配置已保存", "Policy saved"));
    }

    fn toggle_rule(&mut self, port: u64, idx: u32) {
        let st = sinfo::firewall_toggle_rule(port, idx)
            .map(|r| r.status)
            .unwrap_or(sinfo::FW_STATUS_INVALID);
        self.confirm_clear = false;
        self.after_op(port, st, ui::l("规则状态已更新", "Rule updated"));
    }

    fn delete_selected(&mut self, port: u64) {
        if self.tab == 2 || self.selected >= self.rule_n {
            self.note = ui::l("请先选择一条规则", "Select a rule first");
            return;
        }
        let idx = self.rules[self.selected].index;
        let st = sinfo::firewall_del_rule(port, idx)
            .map(|r| r.status)
            .unwrap_or(sinfo::FW_STATUS_INVALID);
        self.confirm_clear = false;
        if self.after_op(port, st, ui::l("规则已删除", "Rule deleted")) {
            self.selected = self.selected.saturating_sub(1);
        }
    }

    fn clear_rules(&mut self, port: u64) {
        if self.tab == 2 {
            self.note = ui::l("请回到规则页", "Switch to a rule tab");
            return;
        }
        if !self.confirm_clear {
            self.confirm_clear = true;
            self.note = ui::l("再点一次确认清空", "Click again to confirm clear");
            return;
        }
        self.confirm_clear = false;
        let st = sinfo::firewall_clear_rules(port)
            .map(|r| r.status)
            .unwrap_or(sinfo::FW_STATUS_INVALID);
        self.selected = 0;
        self.page = 0;
        self.after_op(port, st, ui::l("已清空全部规则", "All rules cleared"));
    }

    fn reset_defaults(&mut self, port: u64) {
        let st = sinfo::firewall_reset(port)
            .map(|r| r.status)
            .unwrap_or(sinfo::FW_STATUS_INVALID);
        self.confirm_clear = false;
        self.selected = 0;
        self.page = 0;
        self.editor = None;
        self.after_op(port, st, ui::l("已恢复默认策略", "Defaults restored"));
    }

    fn open_new_editor(&mut self) {
        if self.tab == 2 {
            self.note = ui::l("仅规则页可添加规则", "Add rules from a rule tab");
            return;
        }
        let dir = if self.tab == 1 { sinfo::FW_DIR_OUT } else { sinfo::FW_DIR_IN };
        self.editor = Some(Editor::new(dir));
        self.editor_note = ui::l("端口 0 表示任意；仅 TCP/UDP 可设端口", "Port 0 = any; TCP/UDP only");
        self.confirm_clear = false;
    }

    fn open_edit_editor(&mut self) {
        if self.tab == 2 || self.selected >= self.rule_n {
            self.note = ui::l("请先选择一条规则", "Select a rule first");
            return;
        }
        let r = self.rules[self.selected];
        self.editor = Some(Editor::from_rule(&r));
        self.editor_note = ui::l("端口 0 表示任意；Tab 切换端口/名称", "Port 0 = any; Tab switches field");
        self.confirm_clear = false;
    }

    fn open_listen_editor(&mut self) {
        if self.tab != 2 || self.selected >= self.listen_n {
            self.note = ui::l("请先选择一个监听端口", "Select a port first");
            return;
        }
        let l = self.listens[self.selected];
        self.editor = Some(Editor::from_listen(&l));
        self.editor_note = ui::l("为该监听端口创建入站拦截规则", "Create inbound block rule for this port");
        self.confirm_clear = false;
    }

    fn save_editor(&mut self, port: u64) {
        let Some(ed) = self.editor else { return };
        let Some(port_num) = ed.port_value() else {
            self.editor_note = ui::l("端口无效（0..65535）", "Invalid port (0..65535)");
            return;
        };
        if ed.proto != sinfo::FW_PROTO_TCP && ed.proto != sinfo::FW_PROTO_UDP
            && port_num != 0
        {
            self.editor_note = ui::l("ICMP/任意协议端口必须为 0", "ICMP/Any requires port 0");
            return;
        }
        let mut auto = Line::new();
        if ed.name_len == 0 {
            auto.s(action_label(ed.action));
            auto.s(" ");
            auto.s(proto_label(ed.proto));
            auto.s(" ");
            if port_num == 0 {
                auto.s("*");
            } else {
                auto.u(port_num as u64);
            }
        }
        let name: &[u8] = if ed.name_len == 0 {
            auto.text().as_bytes()
        } else {
            &ed.name_buf[..ed.name_len]
        };
        let res = if ed.idx < 0 {
            sinfo::firewall_add_rule(
                port, ed.dir, ed.proto, ed.action, port_num, ed.enabled, name,
            )
        } else {
            sinfo::firewall_set_rule(
                port, ed.idx as u32, ed.dir, ed.proto, ed.action, port_num,
                ed.enabled, name,
            )
        };
        let Some(r) = res else {
            self.editor_note = ui::l("系统服务不可用", "sysinfo unavailable");
            return;
        };
        if r.status == sinfo::FW_STATUS_OK {
            self.editor = None;
            self.editor_note = "";
            self.note = if ed.idx < 0 {
                ui::l("规则已添加", "Rule added")
            } else {
                ui::l("规则已更新", "Rule saved")
            };
            self.reload(port);
        } else {
            self.editor_note = match r.status {
                sinfo::FW_STATUS_FULL => ui::l("规则数量已满（16 条）", "Rule table full"),
                sinfo::FW_STATUS_INVALID => ui::l("规则无效，未保存", "Invalid rule"),
                sinfo::FW_STATUS_NOTFOUND => ui::l("规则不存在", "Rule not found"),
                _ => ui::l("保存失败", "Save failed"),
            };
        }
    }

    fn editor_click(&mut self, port: u64, mx: i32, my: i32) {
        let Some(mut ed) = self.editor else { return };
        if ui::inside(ED_CANCEL, mx, my) {
            self.editor = None;
            self.editor_note = "";
            return;
        }
        if ui::inside(ED_SAVE, mx, my) {
            self.editor = Some(ed);
            self.save_editor(port);
            return;
        }
        if ui::inside(ED_DIR, mx, my) {
            ed.dir = if ed.dir == sinfo::FW_DIR_IN { sinfo::FW_DIR_OUT } else { sinfo::FW_DIR_IN };
            ed.focus = 0;
        } else if ui::inside(ED_PROTO, mx, my) {
            ed.proto = match ed.proto {
                sinfo::FW_PROTO_TCP => sinfo::FW_PROTO_UDP,
                sinfo::FW_PROTO_UDP => sinfo::FW_PROTO_ICMP,
                sinfo::FW_PROTO_ICMP => sinfo::FW_PROTO_ANY,
                _ => sinfo::FW_PROTO_TCP,
            };
            if ed.proto != sinfo::FW_PROTO_TCP && ed.proto != sinfo::FW_PROTO_UDP {
                ed.port_buf = [0; 5];
                ed.port_len = 0;
            } else if ed.port_len == 0 {
                ed.set_port(80);
            }
        } else if ui::inside(ED_ACTION, mx, my) {
            ed.action = if ed.action == sinfo::FW_ACTION_BLOCK {
                sinfo::FW_ACTION_ALLOW
            } else {
                sinfo::FW_ACTION_BLOCK
            };
        } else if ui::inside(ED_PORT, mx, my) {
            ed.focus = 0;
        } else if ui::inside(ED_NAME, mx, my) {
            ed.focus = 1;
        } else if ui::inside(ED_ENABLED, mx, my) {
            ed.enabled = !ed.enabled;
        }
        self.editor = Some(ed);
    }

    fn editor_key(&mut self, port: u64, key: u32, mods: u8) -> bool {
        let Some(mut ed) = self.editor else { return false };
        let _ = mods;
        if key == wm::KEY_ESC {
            self.editor = None;
            self.editor_note = "";
            return true;
        }
        if key == wm::KEY_ENTER {
            self.editor = Some(ed);
            self.save_editor(port);
            return true;
        }
        if key == wm::KEY_TAB {
            ed.focus ^= 1;
            self.editor = Some(ed);
            return true;
        }
        if key == wm::KEY_BACK {
            if ed.focus == 0 {
                if ed.port_len > 0 {
                    ed.port_len -= 1;
                }
            } else if ed.name_len > 0 {
                let mut n = ed.name_len - 1;
                while n > 0 && (ed.name_buf[n] & 0xC0) == 0x80 {
                    n -= 1;
                }
                ed.name_len = n;
                let mut i = n;
                while i < ed.name_buf.len() {
                    ed.name_buf[i] = 0;
                    i += 1;
                }
            }
            self.editor = Some(ed);
            return true;
        }
        if key >= wm::KEY_BASE {
            return false;
        }
        if ed.focus == 0 {
            if key >= b'0' as u32 && key <= b'9' as u32 && ed.port_len < ed.port_buf.len() {
                ed.port_buf[ed.port_len] = key as u8;
                ed.port_len += 1;
                self.editor = Some(ed);
                return true;
            }
            return false;
        }
        if key < 0x20 || key > 0x10FFFF || key == 0x7F {
            return false;
        }
        let Some(ch) = core::char::from_u32(key) else { return false };
        let mut tmp = [0u8; 4];
        let bytes = ch.encode_utf8(&mut tmp).as_bytes();
        if ed.name_len + bytes.len() > ed.name_buf.len() - 1 {
            return false;
        }
        for &b in bytes {
            ed.name_buf[ed.name_len] = b;
            ed.name_len += 1;
        }
        self.editor = Some(ed);
        true
    }

    fn rule_row_click(&mut self, port: u64, mx: i32, my: i32, chevron: bool) -> bool {
        let (filt, n) = self.filtered();
        if my < ROW_Y0 as i32 || n == 0 {
            return false;
        }
        let mut row = ((my - ROW_Y0 as i32) / ROW_H as i32) as usize;
        if row >= ROW_VISIBLE {
            return false;
        }
        let start = self.page * ROW_VISIBLE;
        if start + row >= n {
            return false;
        }
        row = start + row;
        let global = filt[row];
        if mx < 56 || chevron {
            let idx = self.rules[global].index;
            self.selected = global;
            self.toggle_rule(port, idx);
        } else {
            self.selected = global;
            self.note = "";
        }
        true
    }
}

fn draw_summary(win: &mut wm::Win, st: &State, accent: u32) {
    win.fill(16, 72, CW - 32, 56, ui::canvas());
    win.frame(16, 72, CW - 32, 56, ui::line());
    let r = &st.rsp;
    let mut l1 = Line::new();
    l1.s(ui::l("防火墙：", "Firewall: "));
    l1.s(if r.enabled != 0 {
        ui::l("已启用", "enabled")
    } else {
        ui::l("已禁用", "disabled")
    });
    l1.s(ui::l(" · 规则 ", " · rules "));
    l1.u(r.rule_count as u64);
    l1.s(ui::l("/16 · 简易拦截：", "/16 · simple block: "));
    if r.block_all_inbound != 0 {
        l1.s(ui::l("全部入站 ", "all-in "));
    }
    if r.block_all_outbound != 0 {
        l1.s(ui::l("全部出站 ", "all-out "));
    }
    if r.block_icmp != 0 {
        l1.s("ICMP ");
    }
    if r.block_all_inbound == 0 && r.block_all_outbound == 0 && r.block_icmp == 0 {
        l1.s(ui::l("无", "none"));
    }
    win.text(26, 80, ui::text(), l1.text());

    let mut l2 = Line::new();
    l2.s(ui::l("已通过 ", "Passed "));
    l2.u(r.passed as u64);
    l2.s(ui::l(" · 已拦截 ", " · Blocked "));
    l2.u(r.blocked as u64);
    l2.s(ui::l("（入站 ", " (in "));
    l2.u(r.blocked_in as u64);
    l2.s(ui::l(" / 出站 ", " / out "));
    l2.u(r.blocked_out as u64);
    l2.s(ui::l("） · 监听端口 ", ") · listening "));
    l2.u(r.listen_count as u64);
    win.text(26, 100, ui::dim(), l2.text());
    let _ = accent;
}

fn draw_tabs(win: &mut wm::Win, st: &State, accent: u32) {
    let labels: [[&str; 2]; 3] = [
        ["入站规则", "Inbound rules"],
        ["出站规则", "Outbound rules"],
        ["端口监听", "Listening ports"],
    ];
    for i in 0..3 {
        let rect = TAB_RECTS[i];
        let text = ui::l(labels[i][0], labels[i][1]);
        if st.tab as usize == i {
            ui::button(win, rect.0, rect.1, rect.2, rect.3, text, accent);
        } else {
            ui::ghost(win, rect.0, rect.1, rect.2, rect.3, text);
        }
    }
    if st.tab == 2 {
        ui::ghost(win, BLOCK_PORT_RECT.0, BLOCK_PORT_RECT.1, BLOCK_PORT_RECT.2,
                  BLOCK_PORT_RECT.3, ui::l("拦截此端口", "Block port"));
        ui::ghost(win, LISTEN_REFRESH_RECT.0, LISTEN_REFRESH_RECT.1,
                  LISTEN_REFRESH_RECT.2, LISTEN_REFRESH_RECT.3,
                  ui::l("刷新", "Refresh"));
    } else {
        ui::ghost(win, ADD_RECT.0, ADD_RECT.1, ADD_RECT.2, ADD_RECT.3,
                  ui::l("添加规则", "Add"));
        ui::ghost(win, EDIT_RECT.0, EDIT_RECT.1, EDIT_RECT.2, EDIT_RECT.3,
                  ui::l("编辑", "Edit"));
        ui::ghost(win, DEL_RECT.0, DEL_RECT.1, DEL_RECT.2, DEL_RECT.3,
                  ui::l("删除", "Delete"));
        ui::ghost(win, CLEAR_RECT.0, CLEAR_RECT.1, CLEAR_RECT.2, CLEAR_RECT.3,
                  if st.confirm_clear {
                      ui::l("确认清空", "Confirm")
                  } else {
                      ui::l("清空", "Clear")
                  });
    }
}

fn draw_rule_list(win: &mut wm::Win, st: &State, accent: u32) {
    win.fill(LIST_X, LIST_Y, LIST_W, LIST_H, ui::canvas());
    win.frame(LIST_X, LIST_Y, LIST_W, LIST_H, ui::line());
    win.text(LIST_X + 12, LIST_Y + 8, ui::dim(),
             ui::l("规则按顺序匹配，首个命中生效；点击左侧开关可启用/停用",
                   "Rules match top-down; click the box to enable/disable"));

    let (filt, n) = st.filtered();
    if n == 0 {
        ui::empty(win, LIST_X + 16, LIST_Y + 62,
                  ui::l("暂无规则，点击“添加规则”创建", "No rules yet; press Add"));
    }
    let start = st.page * ROW_VISIBLE;
    let mut i = 0usize;
    while i < ROW_VISIBLE {
        let pos = start + i;
        if pos >= n {
            break;
        }
        let global = filt[pos];
        let rule = st.rules[global];
        let y = ROW_Y0 + i as i16 * ROW_H;
        let selected = st.tab != 2 && st.selected == global;
        if selected {
            win.round_fill(LIST_X + 8, y, LIST_W - 16, 28, 4, ui::row_sel());
        } else {
            win.round_fill(LIST_X + 8, y, LIST_W - 16, 28, 4, ui::row_bg());
        }
        let bx = LIST_X + 14;
        let by = y + 7;
        if rule.enabled {
            win.fill(bx, by, 13, 13, accent);
        }
        win.frame(bx, by, 13, 13, ui::line());
        let mut line = Line::new();
        line.s("#");
        line.u(rule.index as u64);
        line.s("  ");
        line.s(action_label(rule.action));
        line.s(" ");
        line.s(proto_label(rule.proto));
        line.s(" ");
        if rule.port == 0 {
            line.s("*");
        } else {
            line.u(rule.port as u64);
        }
        line.s("  ");
        if rule.name().is_empty() {
            line.s(ui::l("（未命名）", "(unnamed)"));
        } else {
            line.s(rule.name());
        }
        let col = if !rule.enabled {
            ui::dim()
        } else if rule.action == sinfo::FW_ACTION_BLOCK {
            ui::danger()
        } else {
            ui::text()
        };
        win.text(bx + 22, y + 7, col, ui::fit(line.text(), LIST_W - 80));
        i += 1;
    }

    /* pager */
    let pages = if n == 0 { 1 } else { (n + ROW_VISIBLE - 1) / ROW_VISIBLE };
    let mut pg = Line::new();
    pg.s(ui::l("第 ", "Page "));
    pg.u((st.page + 1) as u64);
    pg.s("/");
    pg.u(pages as u64);
    pg.s(ui::l(" 页 · 共 ", " · "));
    pg.u(n as u64);
    pg.s(ui::l(" 条", " items"));
    win.text(LIST_X + 12, LIST_Y + LIST_H - 26, ui::dim(), pg.text());
    ui::ghost(win, LIST_X + LIST_W - 166, LIST_Y + LIST_H - 34, 72, 24,
              ui::l("上一页", "Prev"));
    ui::ghost(win, LIST_X + LIST_W - 86, LIST_Y + LIST_H - 34, 74, 24,
              ui::l("下一页", "Next"));
}

fn draw_listen_list(win: &mut wm::Win, st: &State, accent: u32) {
    let _ = accent;
    win.fill(LIST_X, LIST_Y, LIST_W, LIST_H, ui::canvas());
    win.frame(LIST_X, LIST_Y, LIST_W, LIST_H, ui::line());
    win.text(LIST_X + 12, LIST_Y + 8, ui::dim(),
             ui::l("内置服务监听与协议栈固定绑定的端口（含当前拦截状态）",
                   "Built-in listeners and fixed UDP sockets, with firewall state"));

    if st.listen_n == 0 {
        ui::empty(win, LIST_X + 16, LIST_Y + 62,
                  ui::l("当前没有监听端口", "No listening ports"));
    }
    let mut i = 0usize;
    while i < st.listen_n && i < ROW_VISIBLE {
        let l = st.listens[i];
        let y = ROW_Y0 + i as i16 * ROW_H;
        let selected = st.selected == i;
        let bg = if selected { ui::row_sel() } else { ui::row_bg() };
        win.round_fill(LIST_X + 8, y, LIST_W - 16, 28, 4, bg);
        let mut line = Line::new();
        line.s(proto_label(proto_from_v6(l.proto as u8)));
        line.s(" ");
        line.u(l.port as u64);
        line.s("  ");
        line.s(l.name());
        win.text(LIST_X + 22, y + 7, ui::text(),
                 ui::fit(line.text(), LIST_W - 190));
        win.text(LIST_X + LIST_W - 160, y + 7,
                 if l.blocked { ui::danger() } else { ui::dim() },
                 if l.blocked {
                     ui::l("被入站策略拦截", "blocked inbound")
                 } else {
                     ui::l("放行", "allowed")
                 });
        i += 1;
    }
    if st.listen_n > ROW_VISIBLE {
        win.text(LIST_X + 12, LIST_Y + LIST_H - 26, ui::dim(),
                 ui::l("还有更多监听项，使用编辑器查看", "More entries; scroll via refresh"));
    }
}

fn draw_sidebar(win: &mut wm::Win, st: &State, accent: u32) {
    win.fill(SIDE_X, SIDE_Y, SIDE_W, SIDE_H, ui::canvas());
    win.frame(SIDE_X, SIDE_Y, SIDE_W, SIDE_H, ui::line());
    win.text(SIDE_X + 12, SIDE_Y + 8, ui::text(), ui::l("简易拦截配置", "Simple blocking"));
    win.fill(SIDE_X + 12, SIDE_Y + 26, SIDE_W - 24, 1, ui::line());

    let r = &st.rsp;
    let vals: [bool; 4] = [
        r.enabled != 0,
        r.block_all_inbound != 0,
        r.block_all_outbound != 0,
        r.block_icmp != 0,
    ];
    let labels: [[&str; 2]; 4] = [
        ["防火墙总开关", "Firewall master"],
        ["拦截全部入站", "Block all inbound"],
        ["拦截全部出站", "Block all outbound"],
        ["拦截 ICMP (ping)", "Block ICMP (ping)"],
    ];
    for i in 0..4 {
        let y = SIDE_TOG_Y + i as i16 * SIDE_TOG_H;
        let on = vals[i];
        let x = SIDE_X + 10;
        if on {
            win.fill(x + 6, y + 9, 14, 14, accent);
        }
        win.frame(x + 6, y + 9, 14, 14, ui::line());
        win.text(x + 28, y + 3, if on { ui::text() } else { ui::dim() },
                 ui::l(labels[i][0], labels[i][1]));
        let mut s = Line::new();
        if i == 0 {
            s.s(ui::l("当前：", "State: "));
            s.s(if on { ui::l("已启用", "enabled") } else { ui::l("已禁用", "disabled") });
        } else {
            s.s(if on { ui::l("已开启", "on") } else { ui::l("已关闭", "off") });
        }
        win.text(x + 28, y + 19, ui::dim(), s.text());
    }

    win.fill(SIDE_X + 12, SIDE_TOG_Y + 4 * SIDE_TOG_H + 4, SIDE_W - 24, 1, ui::line());
    let ty = SIDE_TOG_Y + 4 * SIDE_TOG_H + 14;
    win.text(SIDE_X + 12, ty, ui::text(), ui::l("匹配说明", "Matching notes"));
    win.text(SIDE_X + 12, ty + 18, ui::dim(),
             ui::l("· 规则先于默认策略匹配", "· Rules precede defaults"));
    win.text(SIDE_X + 12, ty + 34, ui::dim(),
             ui::l("· 未命中时按左侧开关处理", "· Defaults apply on miss"));
    win.text(SIDE_X + 12, ty + 50, ui::dim(),
             ui::l("· 规则端口 0 表示任意", "· Rule port 0 = any"));
    win.text(SIDE_X + 12, ty + 70, ui::warn(),
             ui::l("注意：拦截全部出站会阻断 DHCP 续租/DNS 等网络请求",
                   "Note: block-all out also stops DHCP/DNS"));
    let _ = accent;
}

fn draw_editor(win: &mut wm::Win, st: &State, accent: u32) {
    let Some(ed) = st.editor else { return };
    win.fill(MODAL_X, MODAL_Y, MODAL_W, MODAL_H, ui::card_bg());
    win.frame(MODAL_X, MODAL_Y, MODAL_W, MODAL_H, ui::line());
    win.round_fill(MODAL_X + 14, MODAL_Y + 8, 42, 3, 2, accent);
    win.text(MODAL_X + 16, MODAL_Y + 14, ui::text(),
             if ed.idx < 0 {
                 ui::l("添加防火墙规则", "Add firewall rule")
             } else {
                 ui::l("编辑防火墙规则", "Edit firewall rule")
             });
    win.fill(MODAL_X + 16, MODAL_Y + 31, MODAL_W - 32, 1, ui::line());

    win.text(MODAL_X + 16, ED_DIR.1 + 6, ui::text(), ui::l("方向", "Direction"));
    ui::ghost(win, ED_DIR.0, ED_DIR.1, ED_DIR.2, ED_DIR.3, dir_label(ed.dir));
    win.text(MODAL_X + 16, ED_PROTO.1 + 6, ui::text(), ui::l("协议", "Protocol"));
    ui::ghost(win, ED_PROTO.0, ED_PROTO.1, ED_PROTO.2, ED_PROTO.3, proto_label(ed.proto));
    win.text(MODAL_X + 16, ED_ACTION.1 + 6, ui::text(), ui::l("动作", "Action"));
    ui::ghost(win, ED_ACTION.0, ED_ACTION.1, ED_ACTION.2, ED_ACTION.3, action_label(ed.action));

    win.text(MODAL_X + 16, ED_PORT.1 + 6, ui::text(), ui::l("端口", "Port"));
    ui::ghost(win, ED_PORT.0, ED_PORT.1, ED_PORT.2, ED_PORT.3,
              if ed.focus == 0 { ui::l("（输入中）", "(typing)") } else { "" });
    let mut port_line = Line::new();
    if ed.port_len == 0 {
        port_line.s(ui::l("0（任意）", "0 (any)"));
    } else if let Ok(s) = core::str::from_utf8(&ed.port_buf[..ed.port_len]) {
        port_line.s(s);
    }
    if ed.focus == 0 {
        port_line.s("|");
    }
    win.text(ED_PORT.0 + 10, ED_PORT.1 + 6, ui::text(),
             ui::fit(port_line.text(), ED_PORT.2 - 20));

    win.text(MODAL_X + 16, ED_NAME.1 + 6, ui::text(), ui::l("名称", "Name"));
    ui::ghost(win, ED_NAME.0, ED_NAME.1, ED_NAME.2, ED_NAME.3,
              if ed.focus == 1 { ui::l("（输入中）", "(typing)") } else { "" });
    let mut name_line = Line::new();
    if let Ok(s) = core::str::from_utf8(&ed.name_buf[..ed.name_len]) {
        name_line.s(s);
    }
    if ed.focus == 1 {
        name_line.s("|");
    }
    if ed.name_len == 0 && ed.focus != 1 {
        name_line.s(ui::l("（留空自动命名）", "(auto if empty)"));
    }
    win.text(ED_NAME.0 + 10, ED_NAME.1 + 6, ui::text(),
             ui::fit(name_line.text(), ED_NAME.2 - 20));

    win.text(MODAL_X + 16, ED_ENABLED.1 + 6, ui::text(), ui::l("启用", "Enabled"));
    ui::ghost(win, ED_ENABLED.0, ED_ENABLED.1, ED_ENABLED.2, ED_ENABLED.3,
              if ed.enabled { ui::l("开", "on") } else { ui::l("关", "off") });
    if ed.enabled {
        win.fill(ED_ENABLED.0 + 8, ED_ENABLED.1 + 8, 12, 10, accent);
    }

    win.text(MODAL_X + 16, MODAL_Y + 230, ui::dim(),
             ui::fit(st.editor_note, MODAL_W - 32));
    ui::button(win, ED_SAVE.0, ED_SAVE.1, ED_SAVE.2, ED_SAVE.3,
               ui::l("保存", "Save"), accent);
    ui::ghost(win, ED_CANCEL.0, ED_CANCEL.1, ED_CANCEL.2, ED_CANCEL.3,
              ui::l("取消", "Cancel"));
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    ui::page(win, ui::cw(), ui::ch(),
             ui::l("防火墙", "Firewall"),
             ui::l("入站/出站规则管理 · 端口监听查看 · 简易拦截配置",
                   "Inbound/outbound rules · listening ports · simple blocking"));
    draw_summary(win, st, accent);
    draw_tabs(win, st, accent);
    if st.tab == 2 {
        draw_listen_list(win, st, accent);
    } else {
        draw_rule_list(win, st, accent);
    }
    draw_sidebar(win, st, accent);
    if st.confirm_clear {
        win.text(232, CH - 36, ui::warn(),
                 ui::l("再次点击“确认清空”将删除全部规则", "Click Confirm again to delete all rules"));
    } else if st.tab == 2 {
        win.text(232, CH - 36, ui::dim(),
                 ui::fit(st.note, CW - 456));
    } else {
        win.text(232, CH - 36, ui::dim(), ui::fit(st.note, CW - 456));
    }
    ui::ghost(win, RESET_RECT.0, RESET_RECT.1, RESET_RECT.2, RESET_RECT.3,
              ui::l("恢复默认", "Reset defaults"));
    ui::ghost(win, REFRESH_RECT.0, REFRESH_RECT.1, REFRESH_RECT.2, REFRESH_RECT.3,
              ui::l("刷新", "Refresh"));
    win.text(CW - 260, CH - 36, ui::dim(),
             ui::l("Esc 退出 · Enter 保存规则", "Esc quit · Enter save rule"));
    if st.editor.is_some() {
        draw_editor(win, st, accent);
    }
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] firewall up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("防火墙", "Firewall"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    let mut st = State::new(sys_port);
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
                    if st.editor.is_some() {
                        st.editor_click(sys_port, mx, my);
                        redraw = true;
                        continue;
                    }
                    if ui::inside(RESET_RECT, mx, my) {
                        st.reset_defaults(sys_port);
                        redraw = true;
                        continue;
                    }
                    if ui::inside(REFRESH_RECT, mx, my) {
                        st.reload(sys_port);
                        st.note = ui::l("已刷新", "Refreshed");
                        redraw = true;
                        continue;
                    }
                    let mut tab_hit = false;
                    for i in 0..3 {
                        if ui::inside(TAB_RECTS[i], mx, my) {
                            st.tab = i as u8;
                            st.page = 0;
                            st.selected = 0;
                            st.confirm_clear = false;
                            st.note = "";
                            st.reload(sys_port);
                            redraw = true;
                            tab_hit = true;
                            break;
                        }
                    }
                    if tab_hit {
                        continue;
                    }
                    let mut side_hit = false;
                    for i in 0..4 {
                        let y = SIDE_TOG_Y + i as i16 * SIDE_TOG_H;
                        if ui::inside((SIDE_X + 6, y, SIDE_W - 12, 34), mx, my) {
                            st.toggle_cfg(sys_port, i);
                            redraw = true;
                            side_hit = true;
                            break;
                        }
                    }
                    if side_hit {
                        continue;
                    }
                    if st.tab == 2 {
                        if ui::inside(BLOCK_PORT_RECT, mx, my) {
                            st.open_listen_editor();
                            redraw = true;
                        } else if ui::inside(LISTEN_REFRESH_RECT, mx, my) {
                            st.reload(sys_port);
                            st.note = ui::l("端口列表已刷新", "Ports refreshed");
                            redraw = true;
                        } else if my >= ROW_Y0 as i32 && st.listen_n > 0 {
                            let row = ((my - ROW_Y0 as i32) / ROW_H as i32) as usize;
                            if row < ROW_VISIBLE && row < st.listen_n {
                                st.selected = row;
                                redraw = true;
                            }
                        }
                    } else if ui::inside(ADD_RECT, mx, my) {
                        st.open_new_editor();
                        redraw = true;
                    } else if ui::inside(EDIT_RECT, mx, my) {
                        st.open_edit_editor();
                        redraw = true;
                    } else if ui::inside(DEL_RECT, mx, my) {
                        st.delete_selected(sys_port);
                        redraw = true;
                    } else if ui::inside(CLEAR_RECT, mx, my) {
                        st.clear_rules(sys_port);
                        redraw = true;
                    } else if ui::inside((LIST_X + LIST_W - 166, LIST_Y + LIST_H - 34, 72, 24), mx, my) {
                        if st.page > 0 {
                            st.page -= 1;
                            st.selected = 0;
                            st.confirm_clear = false;
                        }
                        redraw = true;
                    } else if ui::inside((LIST_X + LIST_W - 86, LIST_Y + LIST_H - 34, 74, 24), mx, my) {
                        let (_, n) = st.filtered();
                        let pages = if n == 0 { 1 } else { (n + ROW_VISIBLE - 1) / ROW_VISIBLE };
                        if st.page + 1 < pages {
                            st.page += 1;
                            st.selected = 0;
                            st.confirm_clear = false;
                        }
                        redraw = true;
                    } else {
                        let chevron = mx < 56;
                        let _ = st.rule_row_click(sys_port, mx, my, chevron);
                        redraw = true;
                    }
                }
                wm::Ev::Key(k, mods) => {
                    if st.editor.is_some() {
                        if st.editor_key(sys_port, k, mods) {
                            redraw = true;
                        }
                    } else if k == wm::KEY_ESC {
                        quit = true;
                    } else if k == wm::KEY_TAB {
                        st.tab = (st.tab + 1) % 3;
                        st.page = 0;
                        st.selected = 0;
                        st.confirm_clear = false;
                        st.note = "";
                        st.reload(sys_port);
                        redraw = true;
                    } else if k == wm::KEY_PGUP || k == wm::KEY_LEFT {
                        if st.page > 0 {
                            st.page -= 1;
                            st.selected = 0;
                            redraw = true;
                        }
                    } else if k == wm::KEY_PGDN || k == wm::KEY_RIGHT {
                        let (_, n) = st.filtered();
                        let pages = if n == 0 { 1 } else { (n + ROW_VISIBLE - 1) / ROW_VISIBLE };
                        if st.tab != 2 && st.page + 1 < pages {
                            st.page += 1;
                            st.selected = 0;
                            redraw = true;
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
        st.ticks = st.ticks.wrapping_add(1);
        if st.editor.is_none() && st.ticks % 60 == 0 {
            st.refresh_summary(sys_port);
            redraw = true;
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(1);
    }
}
