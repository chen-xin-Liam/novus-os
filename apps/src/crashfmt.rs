//! User-space mirror of the kernel crash ABI (kernel/crash.h) plus pure
//! formatting helpers shared by the nsh `crash` command and the crash dialog.
//!
//! Keeping the layout in one no_std module means the shell host test can
//! compile the exact same definitions without pulling in the raw syscall
//! module, and size assertions catch drift from the C header.

pub const CRASH_RECORD_MAGIC: u32 = 0x4E43_5243;
pub const CRASH_RECORD_VERSION: u16 = 1;
pub const CRASH_RING_MAX: u32 = 8;
pub const CRASH_NAME_MAX: usize = 16;
pub const CRASH_PATH_MAX: usize = 48;

pub const CRASH_KIND_EXCEPTION: u16 = 1;
pub const CRASH_KIND_SIGNAL: u16 = 2;

pub const CRASH_LOG_PENDING: u32 = 0;
pub const CRASH_LOG_WRITTEN: u32 = 1;
pub const CRASH_LOG_FAILED: u32 = 2;

pub const CRASH_OP_STATS: u64 = 0;
pub const CRASH_OP_LAST: u64 = 1;
pub const CRASH_OP_GET: u64 = 2;
pub const CRASH_OP_FAULT: u64 = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CrashRecord {
    pub seq: u64,
    pub uptime_ms: u64,
    pub pid: u64,
    pub tid: u64,
    pub ppid: u64,
    pub errcode: u64,
    pub cr2: u64,
    pub rip: u64,
    pub rsp: u64,
    pub rflags: u64,
    pub rax: u64,
    pub rbx: u64,
    pub rcx: u64,
    pub rdx: u64,
    pub rsi: u64,
    pub rdi: u64,
    pub rbp: u64,
    pub r8: u64,
    pub r9: u64,
    pub r10: u64,
    pub r11: u64,
    pub r12: u64,
    pub r13: u64,
    pub r14: u64,
    pub r15: u64,
    pub magic: u32,
    pub version: u16,
    pub kind: u16,
    pub signal: u32,
    pub vector: u32,
    pub uid: u32,
    pub log_state: u32,
    pub log_bytes: u32,
    pub reserved: u32,
    pub name: [u8; CRASH_NAME_MAX],
    pub log_path: [u8; CRASH_PATH_MAX],
}

impl Default for CrashRecord {
    fn default() -> Self {
        Self {
            seq: 0, uptime_ms: 0, pid: 0, tid: 0, ppid: 0, errcode: 0,
            cr2: 0, rip: 0, rsp: 0, rflags: 0, rax: 0, rbx: 0, rcx: 0,
            rdx: 0, rsi: 0, rdi: 0, rbp: 0, r8: 0, r9: 0, r10: 0,
            r11: 0, r12: 0, r13: 0, r14: 0, r15: 0, magic: 0,
            version: 0, kind: 0, signal: 0, vector: 0, uid: 0,
            log_state: 0, log_bytes: 0, reserved: 0,
            name: [0; CRASH_NAME_MAX],
            log_path: [0; CRASH_PATH_MAX],
        }
    }
}

impl CrashRecord {
    pub const fn zero() -> Self {
        Self {
            seq: 0, uptime_ms: 0, pid: 0, tid: 0, ppid: 0, errcode: 0,
            cr2: 0, rip: 0, rsp: 0, rflags: 0, rax: 0, rbx: 0, rcx: 0,
            rdx: 0, rsi: 0, rdi: 0, rbp: 0, r8: 0, r9: 0, r10: 0,
            r11: 0, r12: 0, r13: 0, r14: 0, r15: 0, magic: 0,
            version: 0, kind: 0, signal: 0, vector: 0, uid: 0,
            log_state: 0, log_bytes: 0, reserved: 0,
            name: [0; CRASH_NAME_MAX],
            log_path: [0; CRASH_PATH_MAX],
        }
    }

    pub fn name_str(&self) -> &str {
        let mut n = 0usize;
        while n < self.name.len() && self.name[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.name[..n]).unwrap_or("?")
    }

    pub fn log_path_str(&self) -> &str {
        let mut n = 0usize;
        while n < self.log_path.len() && self.log_path[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.log_path[..n]).unwrap_or("")
    }

    pub fn kind_name(&self) -> &'static str {
        if self.kind == CRASH_KIND_EXCEPTION { "exception" } else { "signal" }
    }

    pub fn log_state_name(&self) -> &'static str {
        match self.log_state {
            CRASH_LOG_PENDING => "pending",
            CRASH_LOG_WRITTEN => "written",
            CRASH_LOG_FAILED => "failed",
            _ => "unknown",
        }
    }

    pub fn is_exception(&self) -> bool {
        self.kind == CRASH_KIND_EXCEPTION
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CrashStats {
    pub version: u32,
    pub count: u32,
    pub ring_count: u32,
    pub log_ok_count: u32,
    pub last_seq: u64,
    pub last_signal: u32,
    pub last_pid: u32,
    pub last_log_state: u32,
    pub reserved: u32,
    pub last_log_bytes: u64,
    pub dropped: u64,
}

impl CrashStats {
    pub const fn zero() -> Self {
        Self {
            version: 0, count: 0, ring_count: 0, log_ok_count: 0,
            last_seq: 0, last_signal: 0, last_pid: 0, last_log_state: 0,
            reserved: 0, last_log_bytes: 0, dropped: 0,
        }
    }
}

impl Default for CrashStats {
    fn default() -> Self {
        Self {
            version: 0, count: 0, ring_count: 0, log_ok_count: 0,
            last_seq: 0, last_signal: 0, last_pid: 0, last_log_state: 0,
            reserved: 0, last_log_bytes: 0, dropped: 0,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct FaultInfo {
    pub valid: u64,
    pub signo: u64,
    pub vector: u64,
    pub errcode: u64,
    pub cr2: u64,
    pub rip: u64,
}

impl Default for FaultInfo {
    fn default() -> Self {
        Self { valid: 0, signo: 0, vector: 0, errcode: 0, cr2: 0, rip: 0 }
    }
}

const _: [(); 296] = [(); core::mem::size_of::<CrashRecord>()];
const _: [(); 56] = [(); core::mem::size_of::<CrashStats>()];
const _: [(); 48] = [(); core::mem::size_of::<FaultInfo>()];

pub fn signal_name(sig: u32) -> &'static str {
    match sig {
        1 => "SIGHUP",
        2 => "SIGINT",
        3 => "SIGQUIT",
        4 => "SIGILL",
        5 => "SIGTRAP",
        6 => "SIGABRT",
        7 => "SIGBUS",
        8 => "SIGFPE",
        9 => "SIGKILL",
        10 => "SIGUSR1",
        11 => "SIGSEGV",
        12 => "SIGUSR2",
        13 => "SIGPIPE",
        14 => "SIGALRM",
        15 => "SIGTERM",
        17 => "SIGCHLD",
        18 => "SIGCONT",
        19 => "SIGSTOP",
        28 => "SIGWINCH",
        _ => "UNKNOWN",
    }
}

pub fn is_crash_signal(sig: u32) -> bool {
    matches!(sig, 3 | 4 | 5 | 6 | 7 | 8 | 11)
}

pub fn vector_name(vector: u32) -> &'static str {
    match vector {
        0 => "#DE divide error",
        1 => "#DB debug",
        3 => "#BP breakpoint",
        4 => "#OF overflow",
        6 => "#UD invalid opcode",
        7 => "#NM device not available",
        12 => "#SS stack-segment fault",
        13 => "#GP general protection",
        14 => "#PF page fault",
        16 => "#MF x87 floating-point",
        17 => "#AC alignment check",
        18 => "#MC machine check",
        19 => "#XM SIMD floating-point",
        21 => "#CP control protection",
        _ => "CPU exception",
    }
}

/// Small bounded text builder for protocol-style single-line output.
pub fn push_str(dst: &mut [u8], n: &mut usize, s: &str) -> bool {
    let bytes = s.as_bytes();
    if *n + bytes.len() > dst.len() {
        return false;
    }
    dst[*n..*n + bytes.len()].copy_from_slice(bytes);
    *n += bytes.len();
    true
}

pub fn push_u64(dst: &mut [u8], n: &mut usize, mut v: u64) -> bool {
    let mut tmp = [0u8; 20];
    let mut k = 0usize;
    loop {
        tmp[k] = b'0' + (v % 10) as u8;
        k += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    while k > 0 {
        k -= 1;
        if *n >= dst.len() {
            return false;
        }
        dst[*n] = tmp[k];
        *n += 1;
    }
    true
}

pub fn push_hex64(dst: &mut [u8], n: &mut usize, v: u64) -> bool {
    const HEX: &[u8; 16] = b"0123456789ABCDEF";
    if !push_str(dst, n, "0x") || *n + 16 > dst.len() {
        return false;
    }
    let mut i = 0usize;
    while i < 16 {
        let shift = 60 - i * 4;
        dst[*n] = HEX[((v >> shift) & 0xF) as usize];
        *n += 1;
        i += 1;
    }
    true
}
