//! Client of the kernel installer service (SYS_SETUP, number 19).
//!
//! The kernel does the writes; this module is only the wire format. Every
//! call returns the raw syscall result so the wizard can show a real
//! error instead of "failed".

use crate::{lang::l, sys};

pub const OP_COUNT: u64 = 0;
pub const OP_GET: u64 = 1;
pub const OP_BEGIN: u64 = 2;
pub const OP_STEP: u64 = 3;
pub const OP_ABORT: u64 = 4;
pub const OP_STAT: u64 = 5;
pub const OP_RESET: u64 = 6;
pub const OP_LANG: u64 = 7;
pub const OP_SET_PLAN: u64 = 8;
pub const OP_TERMS: u64 = 9;

pub const PART_ESP: u8 = 0;
pub const PART_SYSTEM: u8 = 1;
pub const PART_DATA: u8 = 2;
pub const MAX_PARTS: usize = 8;

/// One partition in the layout the wizard sends to the kernel. Sectors are
/// 512-byte units, the same units `Disk::sectors` uses.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Part {
    pub first_sector: u64,
    pub sectors: u64,
    pub role: u8,
    pub fs: u8,
    pub flags: u16,
    pub pad: u32,
    pub name: [u8; 16],
}

impl Part {
    pub fn new(first_sector: u64, sectors: u64, role: u8, fs: u8, label: &str) -> Part {
        let mut name = [0u8; 16];
        let mut i = 0;
        let bytes = label.as_bytes();
        while i < bytes.len() && i < name.len() - 1 {
            name[i] = bytes[i];
            i += 1;
        }
        Part {
            first_sector,
            sectors,
            role,
            fs,
            flags: 0,
            pad: 0,
            name,
        }
    }

    pub fn mib(&self) -> u32 {
        (self.sectors / 2048) as u32
    }
}

const _: [(); 40] = [(); core::mem::size_of::<Part>()];

pub fn set_plan(parts: &[Part]) -> bool {
    sys::call(
        19,
        OP_SET_PLAN,
        parts.len() as u64,
        parts.as_ptr() as u64,
        0,
    ) == 0
}

pub const PHASE_IDLE: u8 = 0;
pub const PHASE_TABLE: u8 = 1;
pub const PHASE_ESP: u8 = 2;
pub const PHASE_SYSTEM: u8 = 3;
pub const PHASE_VERIFY: u8 = 4;
pub const PHASE_DONE: u8 = 5;
pub const PHASE_FAIL: u8 = 6;

pub const E_PARTITION: u8 = 1;
pub const E_READONLY: u8 = 2;
pub const E_REMOVABLE: u8 = 3;
pub const E_SMALL: u8 = 4;
pub const E_FOREIGN: u8 = 5;
pub const E_BUSY: u8 = 6;
pub const E_ARG: u8 = 7;
pub const E_BOOT_MEDIUM: u8 = 8;

// Progress.err is an INSTALL_ERR_* code, distinct from Disk.reason.
pub const ERR_ARG: u8 = 6;

/// Block device flags, as reported by the kernel.
pub const FLAG_REMOVABLE: u8 = 0x04;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Disk {
    pub name: [u8; 12],
    pub sectors: u64,
    pub block_size: u32,
    pub flags: u8,
    pub eligible: u8,
    pub reason: u8,
    pub pad: u8,
}

const _: [(); 32] = [(); core::mem::size_of::<Disk>()];

impl Disk {
    pub fn label(&self) -> &str {
        let mut n = 0;

        while n < self.name.len() && self.name[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.name[..n]).unwrap_or("")
    }

    /// Capacity in whole MiB, rounded down.
    pub fn mib(&self) -> u32 {
        (self.sectors / 2048) as u32
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Progress {
    pub phase: u8,
    pub err: u8,
    pub permille: u16,
    pub done_kb: u32,
    pub total_kb: u32,
}

const _: [(); 12] = [(); core::mem::size_of::<Progress>()];

impl Progress {
    pub fn new() -> Progress {
        Progress {
            phase: PHASE_IDLE,
            err: 0,
            permille: 0,
            done_kb: 0,
            total_kb: 0,
        }
    }
}

pub fn count() -> i64 {
    sys::call(19, OP_COUNT, 0, 0, 0)
}

pub fn disk(index: u8) -> Option<Disk> {
    let mut d = Disk {
        name: [0; 12],
        sectors: 0,
        block_size: 0,
        flags: 0,
        eligible: 0,
        reason: 0,
        pad: 0,
    };
    let rc = sys::call(19, OP_GET, index as u64, &mut d as *mut Disk as u64, 0);

    if rc == 0 { Some(d) } else { None }
}

/// The install-service argument selects the system root file system.
/// Boot-time discovery requires NovusFS (0). NTFS is available for data
/// volumes in the partition plan.
pub fn begin(index: u8, fs: u8) -> bool {
    sys::call(19, OP_BEGIN, index as u64, fs as u64, 0) == 0
}

/// Remember the installer language so the new system partition can be
/// given /language.cfg during the verification phase.
pub fn set_language(lang: u32) -> bool {
    sys::call(19, OP_LANG, lang as u64, 0, 0) == 0
}

/// Remember that the user accepted the Terms so the new system partition
/// gets /terms.cfg during the verification phase.
pub fn set_terms_accepted(accepted: bool) -> bool {
    sys::call(19, OP_TERMS, if accepted { 1 } else { 0 }, 0, 0) == 0
}

/// One bounded step. Returns (phase, progress).
pub fn step() -> (i64, Progress) {
    let mut p = Progress::new();
    let rc = sys::call(19, OP_STEP, 0, &mut p as *mut Progress as u64, 0);

    (rc, p)
}

pub fn stat() -> Option<Progress> {
    let mut p = Progress::new();
    let rc = sys::call(19, OP_STAT, 0, &mut p as *mut Progress as u64, 0);

    if rc == 0 { Some(p) } else { None }
}

pub fn abort() -> bool {
    sys::call(19, OP_ABORT, 0, 0, 0) == 0
}

pub fn reset() -> bool {
    sys::call(19, OP_RESET, 0, 0, 0) == 0
}

/// Human-readable reason for an ineligible disk.
pub fn reason_text(reason: u8) -> &'static str {
    match reason {
        E_PARTITION => l("分割區無法當成整顆磁碟使用", "Only whole disks can be selected"),
        E_READONLY => l("唯讀媒體", "Read-only medium"),
        E_REMOVABLE => l("可移除媒體", "Removable medium"),
        E_SMALL => l("容量不足，至少需要 64 MiB", "Requires at least 64 MiB"),
        E_FOREIGN => l("已有其他資料或無法確認分割表", "Existing data or uncertain partition layout"),
        E_BUSY => l("使用中", "Disk in use"),
        E_BOOT_MEDIUM => l("目前的開機磁碟", "Current boot medium"),
        _ => l("無法使用", "Unavailable"),
    }
}

/// Human-readable failure text.
pub fn error_text(err: u8) -> &'static str {
    match err {
        1 => l("無法寫入分割表", "Could not write the partition table"),
        2 => l("寫入安裝資料失敗", "Could not write installation data"),
        3 => l("無法掛載新系統區", "Could not mount the new system partition"),
        4 => l("完整性驗證失敗", "Integrity verification failed"),
        5 => l("記憶體不足", "Not enough memory"),
        ERR_ARG => l("請重新選擇磁碟並確認分割區容量", "Select the disk again and check partition sizes"),
        7 => l("無法建立指定的檔案系統", "Could not create the requested file system"),
        _ => l("安裝失敗", "Installation failed"),
    }
}
