//! Kernel service calls (kernel/svc.h).
//!
//! Two kinds of operation reach the kernel:
//!
//! * The transport: hand over the CPU, sleep, leave, and the IPC calls
//!   that carry everything else. These use the trap directly.
//! * The services: files, memory, mounts, the session, the installer, the
//!   graphics objects. These travel to the "svc" port, where the kernel
//!   knows who is asking and checks what that program may do.
//!
//! `call()` picks the right one, so the code above this line does not care
//! which kind of operation it is making.

use core::arch::asm;

/* ---- svc ABI error codes (mirror of kernel/errno.h) -------------------
 * A refused request carries one of these instead of a bare -1, so a caller
 * can distinguish a bad pointer from a missing capability. All codes are
 * negative, so the usual `result < 0` test still works. `make check-svc`
 * verifies this table against the C header.
 */
pub const SVC_OK: i64 = 0;
pub const SVC_EGENERIC: i64 = -1;
pub const SVC_EINVAL: i64 = -2;
pub const SVC_EFAULT: i64 = -3;
pub const SVC_EBADF: i64 = -4;
pub const SVC_EACCES: i64 = -5;
pub const SVC_EPERM: i64 = -6;
pub const SVC_ENOMEM: i64 = -7;
pub const SVC_ENOSPC: i64 = -8;
pub const SVC_EBUSY: i64 = -9;
pub const SVC_ENOSYS: i64 = -10;
pub const SVC_ERANGE: i64 = -11;
pub const SVC_EEXIST: i64 = -12;
pub const SVC_ENOENT: i64 = -13;
pub const SVC_EINTR: i64 = -14;
pub const SVC_EAGAIN: i64 = -15;
pub const SVC_EFBIG: i64 = -16;
pub const SVC_ESPIPE: i64 = -17;
pub const SVC_ENOTSUP: i64 = -18;
pub const SVC_EOVERFLOW: i64 = -19;
pub const SVC_ETIMEDOUT: i64 = -20;

pub const SVC_ECHILD: i64 = -21;
pub const SVC_ELOOP: i64 = -22;
pub const SVC_ENAMETOOLONG: i64 = -23;
pub const SVC_ENOTDIR: i64 = -24;
pub const SVC_EISDIR: i64 = -25;
pub const SVC_EXDEV: i64 = -26;
pub const SVC_ENOTEMPTY: i64 = -27;
pub const SVC_EREMOTEIO: i64 = -28;
pub const SVC_EIO: i64 = -29;
pub const SVC_ENOEXEC: i64 = -30;
pub const SVC_EMFILE: i64 = -31;
pub const SVC_EROFS: i64 = -32;
pub const SVC_ENOTTY: i64 = -33;

/// Human-readable name for an svc result, for diagnostics and the shell.
pub fn svc_error_name(code: i64) -> &'static str {
    match code {
        SVC_OK => "ok",
        SVC_EGENERIC => "failed",
        SVC_EINVAL => "invalid argument",
        SVC_EFAULT => "bad user pointer",
        SVC_EBADF => "bad handle",
        SVC_EACCES => "denied by ABI",
        SVC_EPERM => "missing capability",
        SVC_ENOMEM => "out of memory",
        SVC_ENOSPC => "no space",
        SVC_EBUSY => "busy",
        SVC_ENOSYS => "unknown operation",
        SVC_ERANGE => "length out of range",
        SVC_EEXIST => "already exists",
        SVC_ENOENT => "not found",
        SVC_EINTR => "interrupted",
        SVC_EAGAIN => "try again",
        SVC_EFBIG => "file too large",
        SVC_ESPIPE => "not seekable",
        SVC_ENOTSUP => "not supported",
        SVC_EOVERFLOW => "integer overflow",
        SVC_ETIMEDOUT => "timed out",
        SVC_ECHILD => "no such child",
        SVC_ELOOP => "symbolic link loop",
        SVC_ENAMETOOLONG => "name too long",
        SVC_ENOTDIR => "not a directory",
        SVC_EISDIR => "is a directory",
        SVC_EXDEV => "different volume",
        SVC_ENOTEMPTY => "directory not empty",
        SVC_EREMOTEIO => "device error",
        SVC_EIO => "I/O error",
        SVC_ENOEXEC => "not a runnable image",
        SVC_EMFILE => "too many open files",
        SVC_EROFS => "read-only filesystem",
        SVC_ENOTTY => "unsupported ioctl for this descriptor",
        _ => "unknown error",
    }
}

/// Issue one operation. Argument order matches the kernel's convention:
/// rax = number, rdi/rsi/rdx/r10 = arguments, rax = result.
#[inline]
pub fn transport_call(nr: u64, a: u64, b: u64, c: u64, d: u64) -> i64 {
    let ret: i64;

    unsafe {
        asm!("syscall",
             inlateout("rax") nr as i64 => ret,
             in("rdi") a, in("rsi") b, in("rdx") c, in("r10") d,
             out("rcx") _, out("r11") _);
    }
    ret
}

/// The operations that travel over the trap. This set mirrors the kernel's
/// svc_is_transport(); a number that is not here is a service. `make
/// check-svc` fails if it drifts from the kernel registry or svc.c, so
/// adding an operation updates all three.
#[inline]
pub fn is_transport(nr: u64) -> bool {
    matches!(nr, 1 | 2 | 4 | 5 | 6 | 7 | 27 | 38 | 40 |
                 44 | 45 | 46 | 47 | 48 | 49 | 50 | 51 | 52 | 53 | 59 |
                 60 | 66 | 67 | 83 | 84 | 85 | 86 | 87 | 88 | 90)
}

/// One operation, by whichever path it travels on.
#[inline]
pub fn call(nr: u64, a: u64, b: u64, c: u64, d: u64) -> i64 {
    if is_transport(nr) {
        transport_call(nr, a, b, c, d)
    } else {
        crate::svc::call(nr, a, b, c, d)
    }
}

/* ---- kernel-enforced sandbox policy (SYS_SANDBOX) ---- */
pub const SANDBOX_DENY_WRITE: u32 = 0x01;
pub const SANDBOX_DENY_NET: u32 = 0x02;
pub const SANDBOX_DENY_EXEC: u32 = 0x04;

/// Add restrictive policy bits to the calling task. Bits cannot be cleared;
/// children inherit them across fork/clone and execve preserves them.
pub fn sandbox_enter(flags: u32) -> i64 {
    call(85, flags as u64, 0, 0, 0)
}

/* ---- generic application-protocol transport (SYS_NETPROTO) ---- */
pub const NETPROTO_MODE_TCP: u32 = 0;
pub const NETPROTO_MODE_UDP: u32 = 1;
pub const NETPROTO_TX_MAX: usize = 512;
pub const NETPROTO_HOST_MAX: usize = 64;
pub const NETPROTO_RX_MAX: usize = 8192;

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct NetprotoReq {
    pub mode: u32,
    pub port: u16,
    pub reserved0: u16,
    pub timeout_ms: u32,
    pub tx_len: u32,
    pub host: [u8; NETPROTO_HOST_MAX],
    pub tx: [u8; NETPROTO_TX_MAX],
}

impl NetprotoReq {
    pub fn zeroed() -> Self {
        Self {
            mode: 0,
            port: 0,
            reserved0: 0,
            timeout_ms: 0,
            tx_len: 0,
            host: [0u8; NETPROTO_HOST_MAX],
            tx: [0u8; NETPROTO_TX_MAX],
        }
    }
}

/// One bounded TCP or UDP request/reply. Returns received byte count or a
/// negative error (-1 bad request, -2 connect/send failed, -3 timeout/DNS).
pub fn netproto(req: &NetprotoReq, out: &mut [u8]) -> i64 {
    call(
        86,
        req as *const NetprotoReq as u64,
        out.as_mut_ptr() as u64,
        out.len().min(NETPROTO_RX_MAX) as u64,
        0,
    )
}

/* ---- built-in FTP server (SYS_FTPD) ---- */
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct FtpdStatus {
    pub active: u32,
    pub port: u32,
    pub data_connected: u32,
    pub commands: u32,
    pub files_sent: u32,
    pub files_recv: u32,
}

const _: [(); 24] = [(); core::mem::size_of::<FtpdStatus>()];

pub fn ftpd_start(port: u16) -> i64 {
    call(87, 0, port as u64, 0, 0)
}

pub fn ftpd_stop() -> i64 {
    call(87, 1, 0, 0, 0)
}

pub fn ftpd_status(status: &mut FtpdStatus) -> i64 {
    call(
        87,
        2,
        0,
        status as *mut FtpdStatus as u64,
        core::mem::size_of::<FtpdStatus>() as u64,
    )
}

/* ---- built-in SMB2 server (SYS_SMBD) ---- */
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SmbdStatus {
    pub active: u32,
    pub port: u32,
    pub connected: u32,
    pub connections: u32,
    pub requests: u32,
    pub reads: u32,
    pub writes: u32,
    pub dialect: u32,
}

const _: [(); 32] = [(); core::mem::size_of::<SmbdStatus>()];

pub fn smbd_start(port: u16) -> i64 {
    call(88, 0, port as u64, 0, 0)
}

pub fn smbd_stop() -> i64 {
    call(88, 1, 0, 0, 0)
}

pub fn smbd_status(status: &mut SmbdStatus) -> i64 {
    call(
        88,
        2,
        0,
        status as *mut SmbdStatus as u64,
        core::mem::size_of::<SmbdStatus>() as u64,
    )
}

/* ---- self-hosted service manager (SYS_SVCMGR) ---- */
pub const SVCMGR_STATE_STOPPED: u32 = 0;
pub const SVCMGR_STATE_RUNNING: u32 = 1;
pub const SVCMGR_STATE_FAILED: u32 = 2;
pub const SVCMGR_OK: i64 = 0;
pub const SVCMGR_EFAIL: i64 = -1;
pub const SVCMGR_EINVAL: i64 = -2;
pub const SVCMGR_EBUSY: i64 = -9;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct SvcMgrStatus {
    pub index: u32,
    pub state: u32,
    pub autostart: u32,
    pub port: u32,
    pub pid: u32,
    pub starts: u32,
    pub stops: u32,
    pub failures: u32,
    pub last_error: i32,
    pub activity: u32,
    pub name: [u8; 16],
    pub desc: [u8; 48],
}

impl Default for SvcMgrStatus {
    fn default() -> Self {
        Self {
            index: 0,
            state: 0,
            autostart: 0,
            port: 0,
            pid: 0,
            starts: 0,
            stops: 0,
            failures: 0,
            last_error: 0,
            activity: 0,
            name: [0u8; 16],
            desc: [0u8; 48],
        }
    }
}

const _: [(); 104] = [(); core::mem::size_of::<SvcMgrStatus>()];

impl SvcMgrStatus {
    pub fn name_bytes(&self) -> &[u8] {
        let n = self.name.iter().position(|&b| b == 0).unwrap_or(self.name.len());
        &self.name[..n]
    }
    pub fn desc_bytes(&self) -> &[u8] {
        let n = self.desc.iter().position(|&b| b == 0).unwrap_or(self.desc.len());
        &self.desc[..n]
    }
}

pub fn svcmgr_count() -> i64 {
    call(90, 0, 0, 0, 0)
}

pub fn svcmgr_status(index: u32, status: &mut SvcMgrStatus) -> i64 {
    call(
        90,
        1,
        index as u64,
        status as *mut SvcMgrStatus as u64,
        core::mem::size_of::<SvcMgrStatus>() as u64,
    )
}

pub fn svcmgr_start(index: u32, port: u16) -> i64 {
    call(90, 2, index as u64, port as u64, 0)
}

pub fn svcmgr_stop(index: u32) -> i64 {
    call(90, 3, index as u64, 0, 0)
}

pub fn svcmgr_set_autostart(index: u32, on: bool) -> i64 {
    call(90, 4, index as u64, if on { 1 } else { 0 }, 0)
}

pub fn svcmgr_set_port(index: u32, port: u16) -> i64 {
    call(90, 5, index as u64, port as u64, 0)
}

pub fn svcmgr_restart(index: u32, port: u16) -> i64 {
    call(90, 6, index as u64, port as u64, 0)
}

pub fn write(bytes: &[u8]) -> i64 {
    call(2, 1, bytes.as_ptr() as u64, bytes.len() as u64, 0)
}

pub fn hwcap(buf: &mut [u8]) -> i64 {
    call(82, buf.as_mut_ptr() as u64, buf.len().min(24576) as u64, 0, 0)
}

/// Low-level tuning IDs and values shared with kernel/tune.h.
pub const TUNE_ID_PRIO: u64 = 1;
pub const TUNE_ID_SLICE: u64 = 2;
pub const TUNE_ID_MODE: u64 = 3;
pub const TUNE_ID_RESET: u64 = 4;
pub const TUNE_PRIO_IDLE: u64 = 0;
pub const TUNE_PRIO_LOW: u64 = 1;
pub const TUNE_PRIO_NORMAL: u64 = 2;
pub const TUNE_PRIO_HIGH: u64 = 3;
pub const TUNE_MODE_BALANCED: u64 = 0;
pub const TUNE_MODE_LATENCY: u64 = 1;
pub const TUNE_MODE_THROUGHPUT: u64 = 2;

/// SYS_TUNE(89): change this process's own scheduling priority or slice.
/// `set` = false queries (prio/slice return the current value, MODE returns
/// the global mode); `set` = true applies `value`.
pub fn tune(id: u64, set: bool, value: u64) -> i64 {
    call(89, id, set as u64, value, 0)
}

pub fn dmesg(buf: &mut [u8], previous: bool) -> i64 {
    call(61, buf.as_mut_ptr() as u64, buf.len() as u64, previous as u64, 0)
}

pub const PROCESS_MAX: usize = 10;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ProcessInfo {
    pub pid: u64,
    pub ppid: u64,
    pub state: u64,
    pub name: [u8; 16],
}

const _: [(); 40] = [(); core::mem::size_of::<ProcessInfo>()];

pub fn process_list(records: &mut [ProcessInfo]) -> i64 {
    call(63, records.as_mut_ptr() as u64, records.len() as u64, 0, 0)
}

/// `SYS_KILL`: raise signal `sig` (1..=31) at process `pid`. The kernel
/// rejects signal 0 and out-of-range numbers; a missing target yields -1.
pub fn kill(pid: u64, sig: u32) -> i64 {
    call(44, pid, sig as u64, 0, 0)
}

pub const PROT_READ: u64 = 1;
pub const PROT_WRITE: u64 = 2;

pub fn mmap(len: usize, prot: u64) -> i64 {
    call(64, len as u64, prot, 0, 0)
}

pub fn munmap(addr: u64, len: usize) -> i64 {
    call(65, addr, len as u64, 0, 0)
}

pub fn fork() -> i64 {
    call(66, 0, 0, 0, 0)
}

pub fn wait(pid: u64) -> Result<i32, i64> {
    let status = call(67, pid, 0, 0, 0);
    if status < 0 { Err(status) } else { Ok(status as i32) }
}

/// Replace the current task image with a NUC executable from the VFS.
/// Only returns on failure (negative errno); on success this task restarts
/// at the new image's entry point with the same pid.
pub fn execve(path: &str) -> i64 {
    let mut buf = [0u8; 256];
    let b = path.as_bytes();
    if b.len() >= buf.len() { return -22; }
    buf[..b.len()].copy_from_slice(b);
    call(50, buf.as_ptr() as u64, 0, 0, 0)
}

/// Read the advances of codepoints 0..255 from the renderer's active face.
/// Returns 0 on success; a kernel without this operation leaves the table
/// untouched and the caller keeps its built-in metrics.
pub fn font_table(out: &mut [u16; 256]) -> i64 {
    call(70, out.as_ptr() as u64, 0, 0, 0)
}

#[repr(C)]
#[derive(Default)]
pub struct LocalTime {
    pub year: u16,
    pub month: u8,
    pub day: u8,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
    pub weekday: u8,
}

const _: [(); 8] = [(); core::mem::size_of::<LocalTime>()];

pub fn localtime() -> Option<LocalTime> {
    let mut now = LocalTime::default();
    let result = call(69, &mut now as *mut LocalTime as u64, 8, 0, 0);
    if result == 0 { Some(now) } else { None }
}

/// The clock's zone offset in hours, or `None` when the kernel did not answer
/// with an offset.
///
/// A refused request comes back as a negative errno (-6 = SVC_EPERM), not as
/// zero, so the raw value must never be used as an offset: the settings page
/// printed "UTC-06:00" on a machine whose kernel was at +8, because the
/// service layer refused SYS_TZ for a caller without the clock capability and
/// the -6 was formatted like any other zone. Anything outside the range the
/// kernel accepts is a failure, not a zone.
pub fn tz_hours() -> Option<i64> {
    let hours = call(68, 0, 0, 0, 0);
    let max = crate::tzfmt::TZ_MAX;

    if hours >= -max && hours <= max {
        Some(hours)
    } else {
        None
    }
}

/// `hours` is signed: the kernel shifts the clock display by `hours * 3600` and
/// accepts -14..+14. The argument used to be `u64`, so every west-of-UTC zone
/// arrived as a two's-complement number near 2^64, the kernel's range check
/// rejected it, and userland had no way to ask for one at all.
pub fn tz_set(hours: i64) -> bool {
    call(68, 1, hours as u64, 0, 0) == 0
}

pub fn getpid() -> u64 {
    call(3, 0, 0, 0, 0) as u64
}

pub fn yield_now() {
    call(1, 0, 0, 0, 0);
}

/// Park the task for `ticks` timer ticks (10 ms each). Window applications
/// pace their periodic refresh with this; `yield_now()` only gives up the
/// slice, so a loop that counted yields was counting microseconds and
/// repainted far faster than any clock the app meant to follow (B-36).
pub fn sleep_ticks(ticks: u64) -> i64 {
    call(38, ticks, 0, 0, 0)
}

pub fn exit(code: u64) -> ! {
    call(60, code, 0, 0, 0);
    loop {
        yield_now();
    }
}

pub fn power_off() -> i64 {
    call(16, 0, 0, 0, 0)
}

pub fn reboot() -> i64 {
    call(17, 0, 0, 0, 0)
}

#[repr(C)]
struct SessionRequest {
    op: u8,
    name_len: u8,
    pass_len: u8,
    pad: u8,
    username: [u8; 32],
    password: [u8; 64],
}

const _: [(); 100] = [(); core::mem::size_of::<SessionRequest>()];

pub fn session(op: u8, username: &[u8; 32], name_len: usize,
               password: &[u8; 64], pass_len: usize) -> i64 {
    if name_len > 31 || pass_len > 63 { return -1; }
    let mut request = SessionRequest {
        op,
        name_len: name_len as u8,
        pass_len: pass_len as u8,
        pad: 0,
        username: *username,
        password: *password,
    };
    let result = call(18, &request as *const SessionRequest as u64, 0, 0, 0);
    request.password.fill(0);
    result
}

/// SESSION_OP_STATE: bit0 live, bit1 logged in, bit2 account record ready.
pub fn session_state() -> i64 {
    let username = [0u8; 32];
    let password = [0u8; 64];
    session(4, &username, 0, &password, 0)
}

/// SESSION_OP_WHOAMI: the current account name ("root" on a live medium),
/// or None when the session has no name yet.
pub fn session_whoami() -> Option<([u8; 32], usize)> {
    let mut request = SessionRequest {
        op: 5,
        name_len: 0,
        pass_len: 0,
        pad: 0,
        username: [0u8; 32],
        password: [0u8; 64],
    };
    let rc = call(18, &request as *const SessionRequest as u64, 0, 0, 0);
    if rc <= 0 || rc > 31 {
        return None;
    }
    let n = rc as usize;
    let mut out = [0u8; 32];
    out[..n].copy_from_slice(&request.username[..n]);
    Some((out, n))
}

/// SESSION_OP_ACCEPT_TERMS: record Terms of Use acceptance from the text
/// console shell (text-only editions have no sysinfo IPC service).
pub fn session_accept_terms() -> i64 {
    let username = [0u8; 32];
    let password = [0u8; 64];
    session(6, &username, 0, &password, 0)
}

/// `type | flags << 16`, matching SYS_IPC_SEND's packing.
pub fn ipc_send(port: u64, ty: u16, flags: u16, payload: &[u8]) -> i64 {
    let packed = (ty as u64) | ((flags as u64) << 16);
    call(4, port, packed, payload.as_ptr() as u64, payload.len() as u64)
}

/// Writes header + payload into `buf`; returns the payload length.
pub fn ipc_recv(port: u64, buf: &mut [u8], flags: u64) -> i64 {
    call(5, port, buf.as_mut_ptr() as u64, buf.len() as u64, flags)
}

/* ---- SYS_UPDATE control ABI (mirrors security/novu/novu_format.h) ---- */

pub const UPDATE_OP_STATUS: u32 = 0;
pub const UPDATE_OP_LIST: u32 = 1;
pub const UPDATE_OP_CHECK: u32 = 2;
pub const UPDATE_OP_INSTALL: u32 = 3;
pub const UPDATE_OP_DEFER: u32 = 4;
pub const UPDATE_OP_IGNORE: u32 = 5;
pub const UPDATE_INFO_REMOTE: u8 = 0x80;
pub const UPDATE_OP_ROLLBACK: u32 = 6;
pub const UPDATE_OP_APPLY_LOCAL: u32 = 9;

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct UpdateReq {
    pub op: u32,
    pub uuid: [u8; 8],
    pub path: [u8; 128],
    pub url: [u8; 192],
    pub level: u8,
    pub flags: u8,
    pub reserved: [u8; 2],
}
const _: [(); 336] = [(); core::mem::size_of::<UpdateReq>()];

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct UpdateInfo {
    pub uuid: [u8; 8],
    pub ty: u8,
    pub level: u8,
    pub state: u8,
    pub lock: u8,
    pub installed_at: u32,
    pub expires_at: u32,
    pub before_ver: u64,
    pub after_ver: u64,
    pub name: [u8; 48],
}
const _: [(); 84] = [(); core::mem::size_of::<UpdateInfo>()];

impl UpdateInfo {
    pub fn zeroed() -> Self {
        UpdateInfo {
            uuid: [0; 8], ty: 0, level: 0, state: 0, lock: 0,
            installed_at: 0, expires_at: 0, before_ver: 0, after_ver: 0,
            name: [0; 48],
        }
    }
}

fn update_req(op: u32, uuid: [u8; 8]) -> UpdateReq {
    UpdateReq {
        op, uuid,
        path: [0; 128], url: [0; 192],
        level: 0, flags: 0, reserved: [0; 2],
    }
}

pub fn update_status() -> i64 {
    let req = update_req(UPDATE_OP_STATUS, [0; 8]);
    call(25, &req as *const UpdateReq as u64, 0, 0, 0)
}

pub fn update_check() -> i64 {
    let req = update_req(UPDATE_OP_CHECK, [0; 8]);
    call(25, &req as *const UpdateReq as u64, 0, 0, 0)
}

pub fn update_list(info: &mut [UpdateInfo]) -> i64 {
    let req = update_req(UPDATE_OP_LIST, [0; 8]);
    call(25, &req as *const UpdateReq as u64, info.as_mut_ptr() as u64,
         info.len() as u64, 0)
}

pub fn update_install(uuid: [u8; 8]) -> i64 {
    let req = update_req(UPDATE_OP_INSTALL, uuid);
    call(25, &req as *const UpdateReq as u64, 0, 0, 0)
}

pub fn update_apply_local(path: &[u8]) -> i64 {
    let mut req = update_req(UPDATE_OP_APPLY_LOCAL, [0; 8]);
    if path.is_empty() || path.len() >= req.path.len() || path.contains(&0) {
        return -1;
    }
    req.path[..path.len()].copy_from_slice(path);
    call(25, &req as *const UpdateReq as u64, 0, 0, 0)
}

pub fn update_rollback(uuid: [u8; 8]) -> i64 {
    let req = update_req(UPDATE_OP_ROLLBACK, uuid);
    call(25, &req as *const UpdateReq as u64, 0, 0, 0)
}

pub fn update_defer(uuid: [u8; 8]) -> i64 {
    let req = update_req(UPDATE_OP_DEFER, uuid);
    call(25, &req as *const UpdateReq as u64, 0, 0, 0)
}

/* ---- SYS_CONSOLE: serial console I/O for the no-graphics shell ---- */

/// Write raw bytes to the serial console (COM1). `SYS_WRITE` is a prefixed
/// kernel log line, so the shell uses this for its stdout instead.
pub fn console_write(bytes: &[u8]) -> i64 {
    call(27, 0, bytes.as_ptr() as u64, bytes.len() as u64, 0)
}

/// Drain pending serial input into `buf`, non-blocking. Returns the number
/// of bytes read (0 when the RX queue is empty).
pub fn console_read(buf: &mut [u8]) -> i64 {
    call(27, 1, buf.as_mut_ptr() as u64, buf.len() as u64, 0)
}

/* ---- Mini-DWM display ABI (kernel/dwmsys.h, syscalls 28-36) ------------ */

pub const SYS_VMEM_ALLOC: u64 = 28;
pub const SYS_VMEM_FREE: u64 = 29;
pub const SYS_VMEM_MAP: u64 = 30;
pub const SYS_VMEM_GRANT: u64 = 31;
pub const SYS_SURFACE_PRESENT: u64 = 32;
pub const SYS_WAIT_VSYNC: u64 = 33;
pub const SYS_SET_EXCLUSIVE: u64 = 34;
pub const SYS_SET_CURSOR: u64 = 35;
pub const SYS_DWM_QUERY: u64 = 36;
pub const SYS_SET_MODE: u64 = 37;

pub const VMEM_FLAG_WC: u32 = 0x1;
pub const VMEM_FLAG_SCANOUT: u32 = 0x2;
pub const VM_PROT_WRITE: u32 = 0x2;
pub const VM_PROT_USER: u32 = 0x4;
pub const VM_PROT_EXEC: u32 = 0x8;

pub const DWM_LAYER_FLIP: u32 = 0;
pub const DWM_LAYER_BLT: u32 = 1;
pub const DWM_MODE_CLONE: u32 = 0;
pub const DWM_MODE_EXTEND: u32 = 1;

/// One composited layer (mirrors kernel `dwm_layer_t`, 32 bytes).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct DwmLayer {
    pub handle: u32,
    pub flags: u32,
    pub x: i32,
    pub y: i32,
    pub w: u32,
    pub h: u32,
    /// Source row pitch in pixels. Must be >= `w`; the kernel clamps to `w`
    /// but otherwise reads each source row at `pitch` pixels apart.
    pub stride: u32,
    pub pad: u32,
}
const _: [(); 32] = [(); core::mem::size_of::<DwmLayer>()];

impl DwmLayer {
    pub const fn empty() -> Self {
        DwmLayer { handle: 0, flags: 0, x: 0, y: 0, w: 0, h: 0, stride: 0, pad: 0 }
    }
}

/// Output/geometry snapshot (mirrors kernel `dwm_query_t`).
#[repr(C)]
pub struct DwmQuery {
    pub mode: u32,
    pub count: u32,
    pub desktop_width: u32,
    pub desktop_height: u32,
    pub out: [DwmOutput; 4],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DwmOutput {
    pub width: u32,
    pub height: u32,
    pub primary: u8,
    pub available: u8,
    pub pad: [u8; 2],
    pub refresh_mhz: u32,
    pub x: i32,
    pub y: i32,
    pub phys_width: u32,
    pub phys_height: u32,
    pub enabled: u8,
    pub pad2: [u8; 3],
}

/// Allocate a shared video-memory object; returns a non-zero handle or 0.
pub fn vmem_alloc(size: u32, flags: u32) -> u32 {
    call(SYS_VMEM_ALLOC, size as u64, flags as u64, 0, 0) as u32
}

pub fn vmem_free(handle: u32) -> i64 {
    call(SYS_VMEM_FREE, handle as u64, 0, 0, 0)
}

pub fn vmem_map(handle: u32, va: u64, prot: u32) -> i64 {
    call(SYS_VMEM_MAP, handle as u64, va, prot as u64, 0)
}

pub fn vmem_grant(handle: u32, pid: u64) -> i64 {
    call(SYS_VMEM_GRANT, handle as u64, pid, 0, 0)
}

pub fn surface_present(crtc: u32, layers: &[DwmLayer]) -> i64 {
    call(SYS_SURFACE_PRESENT, crtc as u64, layers.as_ptr() as u64,
         layers.len() as u64, 0)
}

pub fn wait_vsync(crtc: u32) -> i64 {
    call(SYS_WAIT_VSYNC, crtc as u64, 0, 0, 0)
}

pub fn set_exclusive(crtc: u32, handle: u32) -> i64 {
    call(SYS_SET_EXCLUSIVE, crtc as u64, handle as u64, 0, 0)
}

pub fn set_cursor(crtc: u32, x: i32, y: i32, visible: bool) -> i64 {
    call(SYS_SET_CURSOR, crtc as u64, x as u64, y as u64, visible as u64)
}

pub fn dwm_query(q: &mut DwmQuery) -> i64 {
    call(SYS_DWM_QUERY, q as *mut DwmQuery as u64,
         core::mem::size_of::<DwmQuery>() as u64, 0, 0)
}

/// Set the display topology: DWM_MODE_CLONE or DWM_MODE_EXTEND.
pub fn set_mode(mode: u32) -> i64 {
    call(SYS_SET_MODE, mode as u64, 0, 0, 0)
}

/* ---- Simple 3D engine (kernel/gfx3d.h, service operations 42-43) ------- */

pub const SYS_GFX3D_DRAW: u64 = 42;
pub const SYS_GFX3D_QUERY: u64 = 43;

pub const GFX3D_F_CLEAR: u32 = 0x01;
pub const GFX3D_F_DEPTH: u32 = 0x02;
pub const GFX3D_F_CULL: u32 = 0x04;
pub const GFX3D_F_SHADE: u32 = 0x08;

/// One 16.16 fixed-point vertex. Colours are 0xAARRGGBB.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Gfx3dVertex {
    pub x: i32,
    pub y: i32,
    pub z: i32,
    pub color: u32,
}

/// Triangle batch descriptor mirroring the kernel ABI.
#[repr(C)]
pub struct Gfx3dCmd {
    pub target: u32,
    pub flags: u32,
    pub x: u32,
    pub y: u32,
    pub w: u32,
    pub h: u32,
    pub vertices_va: u32,
    pub count: u32,
    pub matrix: [i32; 16],
    pub light: [i32; 3],
    pub clear: u32,
    pub pad: u32,
}

#[repr(C)]
pub struct Gfx3dQuery {
    pub available: u32,
    pub intel_ready: u32,
    pub intel_gen: u32,
    pub max_vertices: u32,
    pub max_pixels: u32,
    pub backend: u32,
    pub triangles: u32,
    pub reserved: u32,
}

/// Rasterise `cmd.count / 3` triangles into the vidmem object `cmd.target`.
/// Returns the number of triangles submitted, or a negative error code.
pub fn gfx3d_draw(cmd: &Gfx3dCmd) -> i64 {
    call(SYS_GFX3D_DRAW, cmd as *const Gfx3dCmd as u64, 0, 0, 0)
}

pub fn gfx3d_query(q: &mut Gfx3dQuery) -> i64 {
    call(SYS_GFX3D_QUERY, q as *mut Gfx3dQuery as u64,
         core::mem::size_of::<Gfx3dQuery>() as u64, 0, 0)
}

/* ---- microphone capture (SYS_AUDIO) ---- */

pub const SYS_AUDIO: u64 = 91;
pub const AUDIO_OP_INFO: u64 = 0;
pub const AUDIO_OP_START: u64 = 1;
pub const AUDIO_OP_STOP: u64 = 2;
pub const AUDIO_OP_READ: u64 = 3;
pub const AUDIO_BACKEND_NONE: u8 = 0;
pub const AUDIO_BACKEND_HDA: u8 = 1;
pub const AUDIO_BACKEND_SIM: u8 = 2;
pub const AUDIO_START_FORCE_SIM: u64 = 0x1;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AudioInfo {
    pub size: u32,
    pub ready: u8,
    pub running: u8,
    pub backend: u8,
    pub input_streams: u8,
    pub adc_nid: u8,
    pub mic_pin: u8,
    pub routed: u8,
    pub pad0: u8,
    pub sample_rate: u32,
    pub channels: u16,
    pub bits: u16,
    pub level: u32,
    pub bytes: u64,
    pub pad: [u8; 8],
}
const _: [(); 40] = [(); core::mem::size_of::<AudioInfo>()];

pub fn audio_info() -> Option<AudioInfo> {
    let mut info = AudioInfo {
        size: 0, ready: 0, running: 0, backend: 0, input_streams: 0,
        adc_nid: 0, mic_pin: 0, routed: 0, pad0: 0,
        sample_rate: 0, channels: 0, bits: 0, level: 0, bytes: 0, pad: [0; 8],
    };
    let rc = call(91, AUDIO_OP_INFO, &mut info as *mut AudioInfo as u64,
                  core::mem::size_of::<AudioInfo>() as u64, 0);
    if rc == 0 && info.size as usize == core::mem::size_of::<AudioInfo>() {
        Some(info)
    } else {
        None
    }
}

/// Start a capture session. `flags` bit 0 forces the simulated source.
pub fn audio_start(flags: u64) -> i64 {
    call(91, AUDIO_OP_START, flags, 0, 0)
}

pub fn audio_stop() -> i64 {
    call(91, AUDIO_OP_STOP, 0, 0, 0)
}

/// Pull PCM (mono 48 kHz / 16-bit LE) from the active session. The kernel
/// stages at most 8 KiB per call and returns an even byte count, 0 when no
/// samples are ready yet, or a negative error code.
pub fn audio_read(buf: &mut [u8]) -> i64 {
    call(91, AUDIO_OP_READ, buf.as_mut_ptr() as u64, buf.len() as u64, 0)
}

/* ---- Low-level filesystem shims (kernel/svc.h) ---- */

pub mod fs {
    pub use crate::fs::{O_APPEND, O_CREAT, O_EXCL, O_RDONLY, O_RDWR, O_TRUNC, O_WRONLY};
    use crate::sys::{call, SVC_EINVAL};

    pub const EOF: i32 = -1;

    /// The path length for strict open includes the trailing NUL.
    #[no_mangle]
    pub fn open(path: *const u8, path_len: u32, flags: u32, _mode: u32) -> i32 {
        call(55, crate::fs::AT_FDCWD as u64, path as u64, flags as u64, path_len as u64) as i32
    }

    #[no_mangle] pub fn read(fd: i32, buf: *mut u8, buf_len: u32) -> i32 { call(9, fd as u64, buf as u64, buf_len as u64, 0) as i32 }
    #[no_mangle] pub fn write(fd: i32, buf: *const u8, buf_len: u32) -> i32 { call(10, fd as u64, buf as u64, buf_len as u64, 0) as i32 }
    #[no_mangle] pub fn close(fd: i32) -> i32 { call(11, fd as u64, 0, 0, 0) as i32 }

    // The other legacy path calls expect C strings and have no length slots.
    #[no_mangle]
    pub fn stat(path: *const u8, _path_len: u32, out: *mut u8, out_len: u32) -> i32 {
        if out_len < core::mem::size_of::<crate::fs::Stat>() as u32 {
            return SVC_EINVAL as i32;
        }
        call(12, path as u64, out as u64, 0, 0) as i32
    }

    #[no_mangle] pub fn opendir(path: *const u8, _path_len: u32) -> i32 { call(13, path as u64, 0, 0, 0) as i32 }

    #[no_mangle]
    pub fn readdir(dir_fd: i32, buf: *mut u8, buf_len: u32) -> i32 {
        if buf_len < core::mem::size_of::<crate::fs::RawDirEntry>() as u32 {
            return SVC_EINVAL as i32;
        }
        call(14, dir_fd as u64, buf as u64, 0, 0) as i32
    }

    #[no_mangle] pub fn mkdir(path: *const u8, _path_len: u32, _mode: u32) -> i32 { call(15, path as u64, 0, 0, 0) as i32 }
    #[no_mangle] pub fn unlink(path: *const u8, _path_len: u32) -> i32 { call(20, path as u64, 0, 0, 0) as i32 }
    #[no_mangle] pub fn rename(old_path: *const u8, _old_len: u32, new_path: *const u8, _new_len: u32) -> i32 { call(21, old_path as u64, new_path as u64, 0, 0) as i32 }
}
