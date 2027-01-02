//! Kernel-enforced sandbox for Novus OS.
//!
//! `sandbox_create` reserves a session and records the timeout policy; the
//! child is forked, calls SYS_SANDBOX to install the restrictive policy bits
//! and then execve()s the target. The kernel refuses writes, outbound HTTP,
//! fork/exec and signals for that task even if it holds normal capabilities.
//! The daemon still kills the child at the session deadline.

pub const MAX_SESSIONS: usize = 8;
pub const DEFAULT_TIMEOUT_MS: u32 = 1500;

pub const SANDBOX_DENY_WRITE: u32 = 0x01;
pub const SANDBOX_DENY_NET: u32 = 0x02;
pub const SANDBOX_DENY_EXEC: u32 = 0x04;

#[derive(Clone, Copy)]
pub struct NovusPolicy {
    pub deny_file_write: bool,
    pub deny_net: bool,
    pub max_syscalls: u32,
    pub timeout_ms: u32,
}

impl Default for NovusPolicy {
    fn default() -> Self {
        Self {
            deny_file_write: true,
            deny_net: true,
            max_syscalls: 128,
            timeout_ms: DEFAULT_TIMEOUT_MS,
        }
    }
}

impl NovusPolicy {
    /// Accept the portable 6-byte policy encoding, with an optional trailing
    /// little-endian timeout in milliseconds.
    pub fn from_bytes(bytes: &[u8]) -> Self {
        let mut p = Self::default();
        if bytes.len() >= 1 { p.deny_file_write = bytes[0] != 0; }
        if bytes.len() >= 2 { p.deny_net = bytes[1] != 0; }
        if bytes.len() >= 6 {
            p.max_syscalls = u32::from_le_bytes([bytes[2], bytes[3], bytes[4], bytes[5]]);
        }
        if bytes.len() >= 10 {
            p.timeout_ms = u32::from_le_bytes([bytes[6], bytes[7], bytes[8], bytes[9]]);
        }
        p
    }

    pub fn core_policy(&self) -> nd_core::sandbox::SandboxPolicy {
        nd_core::sandbox::SandboxPolicy {
            deny_file_write: self.deny_file_write,
            deny_net: self.deny_net,
            max_syscalls: self.max_syscalls,
        }
    }

    /// Bits passed to SYS_SANDBOX. A sandboxed app is also refused the right
    /// to spawn children or signal other tasks.
    pub fn kernel_flags(&self) -> u32 {
        let mut f = SANDBOX_DENY_EXEC;
        if self.deny_file_write {
            f |= SANDBOX_DENY_WRITE;
        }
        if self.deny_net {
            f |= SANDBOX_DENY_NET;
        }
        f
    }
}

#[derive(Clone, Copy)]
pub struct Session {
    pub id: u32,
    pub pid: u32,
    pub name: [u8; 16],
    pub name_len: usize,
    pub deadline: u64,
    pub active: bool,
}

impl Default for Session {
    fn default() -> Self {
        Self {
            id: 0,
            pid: 0,
            name: [0u8; 16],
            name_len: 0,
            deadline: 0,
            active: false,
        }
    }
}

impl Session {
    pub fn name(&self) -> &[u8] {
        &self.name[..self.name_len.min(self.name.len())]
    }
}
