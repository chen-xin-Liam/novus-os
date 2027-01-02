//! Shared model for the unified permission dialog (file/network/camera).
//!
//! Kept free of syscalls and window calls so the host regression test can
//! drive the exact labels, keyboard selection and hit testing the dialog
//! uses, and `scripts/shell-exec-selftest.rs` can check the shell side.

pub const KEY_ESC: u32 = 0x11_0000;
pub const KEY_UP: u32 = 0x11_0001;
pub const KEY_DOWN: u32 = 0x11_0002;
pub const KEY_LEFT: u32 = 0x11_0003;
pub const KEY_RIGHT: u32 = 0x11_0004;
pub const KEY_TAB: u32 = 0x11_0008;
pub const KEY_ENTER: u32 = 0x11_0009;
pub const MOD_SHIFT: u8 = 0x01;

pub const BUTTON_COUNT: usize = 4;

/* Decision values shared with SYS_PERM (PERM_DECISION_*). */
pub const ALLOW_ONCE: u32 = 0;
pub const ALLOW_ALWAYS: u32 = 1;
pub const DENY_ONCE: u32 = 2;
pub const DENY_ALWAYS: u32 = 3;

/* Permission bits shared with SYS_PERM (PERM_*). */
pub const PERM_FILE: u32 = 0x01;
pub const PERM_NET: u32 = 0x02;
pub const PERM_CAMERA: u32 = 0x04;

/// Chinese/English caption for each choice button, in button order.
pub fn decision_labels(decision: u32) -> (&'static str, &'static str) {
    match decision {
        ALLOW_ONCE => ("仅本次允许", "Allow once"),
        ALLOW_ALWAYS => ("始终允许", "Always allow"),
        DENY_ONCE => ("拒绝", "Deny"),
        DENY_ALWAYS => ("始终拒绝", "Always deny"),
        _ => ("拒绝", "Deny"),
    }
}

/// Title of one permission category.
pub fn permission_title(bit: u32) -> (&'static str, &'static str) {
    match bit {
        PERM_FILE => ("文件与存储", "Files & storage"),
        PERM_NET => ("网络访问", "Network access"),
        PERM_CAMERA => ("摄像头", "Camera"),
        _ => ("权限", "Permission"),
    }
}

/// One-line explanation shown under each permission title.
pub fn permission_desc(bit: u32) -> (&'static str, &'static str) {
    match bit {
        PERM_FILE => (
            "读取、创建和修改您的文档、照片与下载文件",
            "Read, create and modify your documents, photos and downloads",
        ),
        PERM_NET => (
            "连接互联网或局域网并收发数据",
            "Connect to the internet or local network and transfer data",
        ),
        PERM_CAMERA => ("拍摄照片和视频", "Take photos and videos"),
        _ => ("", ""),
    }
}

/// Short badge text drawn in the colored permission tile.
pub fn permission_tag(bit: u32) -> &'static str {
    match bit {
        PERM_FILE => "F",
        PERM_NET => "N",
        PERM_CAMERA => "C",
        _ => "?",
    }
}

/// Badge color for each category (ARGB 0x00RRGGBB accepted by the WM).
pub fn permission_color(bit: u32) -> u32 {
    match bit {
        PERM_FILE => 0x2F6FED,
        PERM_NET => 0x0F7B6C,
        PERM_CAMERA => 0x7A4FD0,
        _ => 0x6B7280,
    }
}

/// Label for a status cell (used by `perm status` and listings).
pub fn state_text(state: u8, trusted: bool) -> (&'static str, &'static str) {
    if trusted && state <= 0 {
        return ("系统放行", "system");
    }
    match state {
        0 => ("未决定", "ask"),
        1 => ("本次允许", "allowed-session"),
        2 => ("始终允许", "allowed-always"),
        3 => ("本次拒绝", "denied-once"),
        4 => ("始终拒绝", "denied-always"),
        _ => ("未知", "unknown"),
    }
}

/// Iterate permission bits present in a mask, lowest category first.
pub fn bit_at(index: usize) -> u32 {
    1u32 << index
}

pub fn mask_bits(mask: u32) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;
    while i < 3 {
        if (mask & bit_at(i)) != 0 {
            n += 1;
        }
        i += 1;
    }
    n
}

/// Keyboard handling for the modal sheet. Returns the decision to submit
/// when a key activates a button; otherwise updates `selected`.
pub fn handle_key(key: u32, mods: u8, selected: &mut usize) -> Option<u32> {
    if *selected >= BUTTON_COUNT {
        *selected = 0;
    }
    match key {
        KEY_LEFT | KEY_UP => {
            *selected = (*selected + BUTTON_COUNT - 1) % BUTTON_COUNT;
            None
        }
        KEY_RIGHT | KEY_DOWN => {
            *selected = (*selected + 1) % BUTTON_COUNT;
            None
        }
        KEY_TAB => {
            if (mods & MOD_SHIFT) != 0 {
                *selected = (*selected + BUTTON_COUNT - 1) % BUTTON_COUNT;
            } else {
                *selected = (*selected + 1) % BUTTON_COUNT;
            }
            None
        }
        KEY_ENTER => Some(*selected as u32),
        KEY_ESC => Some(DENY_ONCE),
        0x31 | 0x79 | 0x59 => Some(ALLOW_ONCE),
        0x32 | 0x61 | 0x41 => Some(ALLOW_ALWAYS),
        0x33 | 0x6E | 0x4E => Some(DENY_ONCE),
        0x34 | 0x64 | 0x44 => Some(DENY_ALWAYS),
        _ => None,
    }
}

/// Hit test a pointer position against the four button rectangles.
pub fn hit_button(x: i32, y: i32, rects: &[(i16, i16, i16, i16); BUTTON_COUNT]) -> Option<u32> {
    let mut i = 0usize;
    while i < BUTTON_COUNT {
        let (rx, ry, rw, rh) = rects[i];
        if x >= rx as i32
            && x < rx as i32 + rw as i32
            && y >= ry as i32
            && y < ry as i32 + rh as i32
        {
            return Some(i as u32);
        }
        i += 1;
    }
    None
}

/// Default focus: "仅本次允许" is the least-privilege allow choice. Esc still
/// maps to deny once, so closing the sheet never grants anything.
pub const DEFAULT_SELECTED: usize = ALLOW_ONCE as usize;
