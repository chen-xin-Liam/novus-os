//! Unified runtime permission client (SYS_PERM = 90).
//!
//! The kernel owns the per-UID state and the pending prompt queue. An app
//! calls [`request`] before using a sensitive resource (or simply performs a
//! file/network syscall, which the service layer gates automatically); the
//! first request blocks while the built-in `permdlg` modal sheet asks the
//! user. Only the dialog and the shell hold UID_CAP_PERM to decide, list or
//! revoke remembered permissions.

use crate::sys;

pub const SYS_PERM: u64 = 90;

pub const PERM_FILE: u32 = 0x01;
pub const PERM_NET: u32 = 0x02;
pub const PERM_CAMERA: u32 = 0x04;
pub const PERM_ALL: u32 = 0x07;
pub const PERM_KIND_COUNT: usize = 3;

pub const STATE_ASK: u8 = 0;
pub const STATE_GRANTED_ONCE: u8 = 1;
pub const STATE_GRANTED_ALWAYS: u8 = 2;
pub const STATE_DENIED_ONCE: u8 = 3;
pub const STATE_DENIED_ALWAYS: u8 = 4;

pub const DECISION_ALLOW_ONCE: u32 = 0;
pub const DECISION_ALLOW_ALWAYS: u32 = 1;
pub const DECISION_DENY_ONCE: u32 = 2;
pub const DECISION_DENY_ALWAYS: u32 = 3;

pub const OP_STATUS: u64 = 0;
pub const OP_REQUEST: u64 = 1;
pub const OP_WAIT: u64 = 2;
pub const OP_POLL: u64 = 3;
pub const OP_DECIDE: u64 = 4;
pub const OP_LIST: u64 = 5;
pub const OP_REVOKE: u64 = 6;
pub const OP_PROMPT_STATE: u64 = 7;

pub const PROMPT_PENDING: u32 = 0;
pub const PROMPT_ALLOWED: u32 = 1;
pub const PROMPT_DENIED: u32 = 2;
pub const PROMPT_CANCELLED: u32 = 3;

/// Wait budget passed to SYS_PERM WAIT; the kernel clamps to 100..60000 ms.
pub const REQUEST_TIMEOUT_MS: u32 = 60000;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Prompt {
    pub id: u32,
    pub uid: u32,
    pub perm: u32,
    pub state: u32,
    pub app: [u8; 16],
    pub reason: [u8; 64],
}

impl Prompt {
    pub fn zeroed() -> Self {
        Self {
            id: 0,
            uid: 0,
            perm: 0,
            state: 0,
            app: [0u8; 16],
            reason: [0u8; 64],
        }
    }

    pub fn app_str(&self) -> &str {
        cstr(&self.app)
    }

    pub fn reason_str(&self) -> &str {
        cstr(&self.reason)
    }
}

const _: [(); 96] = [(); core::mem::size_of::<Prompt>()];

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Status {
    pub allowed: u32,
    pub trusted: u32,
    pub state: [u8; 8],
}

impl Status {
    pub fn zeroed() -> Self {
        Self { allowed: 0, trusted: 0, state: [0u8; 8] }
    }

    pub fn is_trusted(&self) -> bool {
        self.trusted != 0
    }

    /// True when `mask` is satisfied by a runtime grant (session or always).
    pub fn allowed_mask(&self, mask: u32) -> bool {
        (self.allowed & mask) == mask
    }

    pub fn state_of(&self, index: usize) -> u8 {
        if index < PERM_KIND_COUNT {
            self.state[index]
        } else {
            STATE_ASK
        }
    }
}

const _: [(); 16] = [(); core::mem::size_of::<Status>()];

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Entry {
    pub app: [u8; 16],
    pub state: [u8; 3],
    pub pad: u8,
}

impl Entry {
    pub fn zeroed() -> Self {
        Self { app: [0u8; 16], state: [0u8; 3], pad: 0 }
    }

    pub fn app_str(&self) -> &str {
        cstr(&self.app)
    }
}

const _: [(); 20] = [(); core::mem::size_of::<Entry>()];

fn cstr(bytes: &[u8]) -> &str {
    let mut n = 0usize;
    while n < bytes.len() && bytes[n] != 0 {
        n += 1;
    }
    core::str::from_utf8(&bytes[..n]).unwrap_or("")
}

fn fit_reason(bytes: &[u8]) -> &[u8] {
    let mut n = bytes.len().min(63);
    while n > 0 && n < bytes.len() && (bytes[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    &bytes[..n]
}

fn perm_call(op: u64, a: u64, b: u64, c: u64) -> i64 {
    sys::call(SYS_PERM, op, a, b, c)
}

pub fn valid_mask(mask: u32) -> bool {
    mask != 0 && (mask & !PERM_ALL) == 0
}

/// Query this UID's current permission state.
pub fn status() -> Result<Status, i64> {
    let mut st = Status::zeroed();
    let rc = perm_call(
        OP_STATUS,
        &mut st as *mut Status as u64,
        core::mem::size_of::<Status>() as u64,
        0,
    );
    if rc < 0 {
        Err(rc)
    } else {
        Ok(st)
    }
}

/// Explicitly request `mask`. Blocks until the dialog decides when needed.
/// Returns Ok(()) only when the user (or a remembered policy) allowed it.
pub fn request(mask: u32, reason: &str) -> Result<(), i64> {
    if !valid_mask(mask) {
        return Err(sys::SVC_EINVAL);
    }
    let r = fit_reason(reason.as_bytes());
    let rc = perm_call(
        OP_REQUEST,
        mask as u64,
        r.as_ptr() as u64,
        r.len() as u64,
    );
    if rc == 0 {
        return Ok(());
    }
    if rc < 0 {
        return Err(rc);
    }
    let id = rc as u64;
    let w = perm_call(OP_WAIT, id, REQUEST_TIMEOUT_MS as u64, 0);
    if w == 0 {
        Ok(())
    } else {
        Err(w)
    }
}

/// Convenience form returning 0 on success or a negative errno.
pub fn require(mask: u32, reason: &str) -> i64 {
    match request(mask, reason) {
        Ok(()) => 0,
        Err(e) => e,
    }
}

/// True when the requested mask is currently allowed for this UID.
pub fn allowed(mask: u32) -> bool {
    match status() {
        Ok(st) => st.is_trusted() || st.allowed_mask(mask),
        Err(_) => false,
    }
}

/// Dialog: fetch the oldest pending prompt. Ok(true) means `out` was filled.
pub fn poll(out: &mut Prompt) -> Result<bool, i64> {
    let rc = perm_call(
        OP_POLL,
        out as *mut Prompt as u64,
        core::mem::size_of::<Prompt>() as u64,
        0,
    );
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc > 0)
    }
}

/// Dialog: submit a decision for prompt `id` (DECISION_*).
pub fn decide(id: u32, decision: u32) -> Result<(), i64> {
    let rc = perm_call(OP_DECIDE, id as u64, decision as u64, 0);
    if rc < 0 {
        Err(rc)
    } else {
        Ok(())
    }
}

/// Dialog: ask whether a prompt is still pending (0=unknown/cancelled).
pub fn prompt_state(id: u32) -> Result<u32, i64> {
    let rc = perm_call(OP_PROMPT_STATE, id as u64, 0, 0);
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc as u32)
    }
}

/// Enumerate remembered (always) policy entries. Ok(false) is end of list.
pub fn list(index: u32, out: &mut Entry) -> Result<bool, i64> {
    let rc = perm_call(
        OP_LIST,
        index as u64,
        out as *mut Entry as u64,
        core::mem::size_of::<Entry>() as u64,
    );
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc > 0)
    }
}

/// Clear remembered and session permissions for `app` ("" or "*" = all).
/// Returns the number of remembered entries removed.
pub fn revoke(app: &str) -> Result<u32, i64> {
    let bytes = app.as_bytes();
    let n = bytes.len().min(15);
    let rc = perm_call(OP_REVOKE, bytes.as_ptr() as u64, n as u64, 0);
    if rc < 0 {
        Err(rc)
    } else {
        Ok(rc as u32)
    }
}

/// Map a permission bit to its kind index (0=file,1=network,2=camera).
pub fn kind_index(bit: u32) -> Option<usize> {
    if bit == PERM_FILE {
        Some(0)
    } else if bit == PERM_NET {
        Some(1)
    } else if bit == PERM_CAMERA {
        Some(2)
    } else {
        None
    }
}

/// Parse a permission name from a shell argument.
pub fn parse_kind(s: &str) -> Option<u32> {
    if s.eq_ignore_ascii_case("file") || s == "files" || s == "文件" {
        Some(PERM_FILE)
    } else if s.eq_ignore_ascii_case("net") || s.eq_ignore_ascii_case("network")
        || s.eq_ignore_ascii_case("网络")
    {
        Some(PERM_NET)
    } else if s.eq_ignore_ascii_case("camera") || s.eq_ignore_ascii_case("cam")
        || s == "摄像头"
    {
        Some(PERM_CAMERA)
    } else {
        None
    }
}

/// Name used on the shell/diagnostic side ("file", "network", "camera").
pub fn kind_name(bit: u32) -> &'static str {
    match bit {
        PERM_FILE => "file",
        PERM_NET => "network",
        PERM_CAMERA => "camera",
        _ => "unknown",
    }
}
