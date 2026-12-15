//! NovusFS syscall client (kernel/trap.c, calls 8-15).

use crate::sys;

const PATH_MAX: usize = 255;
pub const MODE_FILE: u16 = 1;
pub const MODE_DIR: u16 = 2;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Stat {
    pub size: u64,
    pub mode: u16,
    pad: [u8; 6],
}

#[repr(C)]
#[derive(Clone, Copy)]
struct RawDirEntry {
    pub ino: u32,
    pub mode: u16,
    pub name_len: u16,
    pub name: [u8; 57],
}

const _: [(); 68] = [(); core::mem::size_of::<RawDirEntry>()];
const _: [(); 16] = [(); core::mem::size_of::<Stat>()];

#[derive(Clone, Copy)]
pub struct DirEntry {
    pub ino: u32,
    pub mode: u16,
    pub name: [u8; 57],
    pub name_len: usize,
}

impl DirEntry {
    pub fn name(&self) -> &str {
        core::str::from_utf8(&self.name[..self.name_len]).unwrap_or("")
    }
}

/* The syscall numbers here are the filesystem slice of trap.c's shared ABI
 * (8 through 15); keep these wrappers paired with that table when extending
 * the API, since applications call numbers directly without a generated stub. */
fn path_arg(path: &str) -> Option<[u8; PATH_MAX]> {
    if path.is_empty() || path.len() >= PATH_MAX || path.as_bytes().contains(&0) {
        return None;
    }
    let mut bytes = [0u8; PATH_MAX];
    bytes[..path.len()].copy_from_slice(path.as_bytes());
    Some(bytes)
}

pub fn open(path: &str, create: bool) -> Option<u64> {
    open_flags(path, if create { CREATE } else { 0 })
}

/// Bit 0 is not O_CREAT's POSIX value: the kernel's open() takes "create when
/// missing" in the lowest bit, O_TRUNC at 0x200 and O_APPEND at 0x400 (see
/// FS_OPEN_CREATE / FS_OPEN_TRUNC / FS_OPEN_APPEND in kernel/trap.c). Keeping
/// the numbers named here stops a caller from passing O_CREAT (0x40) and
/// silently getting a read-only open.
pub const CREATE: u32 = 1;
pub const TRUNC: u32 = 0x200;

/// Every write on this descriptor lands at the file's end, resolved by the
/// kernel on each call rather than cached in the descriptor. That difference
/// matters: a caller that seeked to the end itself and then wrote would keep
/// writing at the remembered offset, and if anything else grew or emptied the
/// file in between, the bytes would land in the middle of it (or at 0).
/// `>>` uses this instead of its own seek.
pub const APPEND: u32 = 0x400;

/// Open `path` with explicit flags. `CREATE | TRUNC` is what a rewrite wants:
/// the file is emptied in place, so a shorter document does not keep the tail
/// of the longer one, and the entry survives if the open then fails.
/// `CREATE | APPEND` is what "add a line to the end" wants.
pub fn open_flags(path: &str, flags: u32) -> Option<u64> {
    let bytes = path_arg(path)?;
    let fd = sys::call(8, bytes.as_ptr() as u64, flags as u64, 0, 0);
    let _keep_alive = bytes;
    if fd < 3 { None } else { Some(fd as u64) }
}

/* Returned descriptors index the current task's kernel table, so they are
 * valid only in the process that opened them. Close each handle when done;
 * the table disappears with that task if it exits first. */
pub fn read(fd: u64, buf: &mut [u8]) -> i64 {
    sys::call(9, fd, buf.as_mut_ptr() as u64, buf.len() as u64, 0)
}

pub fn write(fd: u64, buf: &[u8]) -> i64 {
    sys::call(10, fd, buf.as_ptr() as u64, buf.len() as u64, 0)
}

/// One file call moves at most this many bytes: the kernel copies every
/// payload through a fixed 4 KiB staging buffer (FS_IO_MAX in kernel/trap.c)
/// and returns the short count. A caller that passes a larger slice in one go
/// and only tests the result for "not negative" silently loses the tail - the
/// shell did exactly that with `cp` and `>>`, which dropped everything past
/// the first block of any file bigger than 4 KiB.
pub const IO_MAX: usize = 4096;

/// Write every byte of `buf`, in kernel-sized pieces.
pub fn write_all(fd: u64, buf: &[u8]) -> bool {
    let mut off = 0usize;

    while off < buf.len() {
        let end = (off + IO_MAX).min(buf.len());
        let n = write(fd, &buf[off..end]);
        if n <= 0 {
            return false;
        }
        off += n as usize;
    }
    true
}

pub const SEEK_SET: u64 = 0;
pub const SEEK_CUR: u64 = 1;
pub const SEEK_END: u64 = 2;

pub fn lseek(fd: u64, offset: i64, whence: u64) -> i64 {
    sys::call(62, fd, offset as u64, whence, 0)
}

pub fn close(fd: u64) -> bool {
    sys::call(11, fd, 0, 0, 0) == 0
}

/// The kernel refuses a file call with -2 when the desktop has no session
/// (see the session gate in kernel/trap.c). -1 keeps its old meaning: the
/// path is not there. The shell needs the difference: a locked file system
/// is not an empty disk.
pub const ERR_DENIED: i64 = -2;

/// The raw result of a stat: 0 on success, ERR_DENIED when the session gate
/// refused the call, -1 when the path does not exist.
pub fn stat_code(path: &str) -> i64 {
    let Some(bytes) = path_arg(path) else {
        return -1;
    };
    let mut out = Stat { size: 0, mode: 0, pad: [0; 6] };
    let rc = sys::call(12, bytes.as_ptr() as u64, &mut out as *mut Stat as u64, 0, 0);
    let _keep_alive = bytes;
    if rc == 0 { 0 } else { rc }
}

pub fn stat(path: &str) -> Option<Stat> {
    let bytes = path_arg(path)?;
    let mut out = Stat { size: 0, mode: 0, pad: [0; 6] };
    let rc = sys::call(12, bytes.as_ptr() as u64, &mut out as *mut Stat as u64, 0, 0);
    let _keep_alive = bytes;
    if rc == 0 { Some(out) } else { None }
}

/// SYS_STATFS' answer. Mirrors user_space_t in fs/vfs_mount.h.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Space {
    pub total: u64,
    pub free: u64,
    fstype: [u8; 12],
    pad: u32,
}

const _: [(); 32] = [(); core::mem::size_of::<Space>()];

impl Space {
    pub fn zeroed() -> Space {
        Space { total: 0, free: 0, fstype: [0; 12], pad: 0 }
    }
    pub fn fstype(&self) -> &str { field(&self.fstype) }
}

/// Total and free bytes of the volume that holds `path` (SYS_STATFS). `None`
/// when the path is absent or the back end has no counter - the shell prints
/// "no space info" rather than a made-up zero.
pub fn space(path: &str) -> Option<Space> {
    let bytes = path_arg(path)?;
    let mut out = Space::zeroed();
    let rc = sys::call(71, bytes.as_ptr() as u64, &mut out as *mut Space as u64, 0, 0);
    let _keep_alive = bytes;
    if rc == 0 { Some(out) } else { None }
}

pub fn opendir(path: &str) -> Option<u64> {
    let bytes = path_arg(path)?;
    let fd = sys::call(13, bytes.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = bytes;
    if fd < 3 { None } else { Some(fd as u64) }
}

pub fn readdir(fd: u64) -> Option<Option<DirEntry>> {
    let mut raw = RawDirEntry { ino: 0, mode: 0, name_len: 0, name: [0; 57] };
    match sys::call(14, fd, &mut raw as *mut RawDirEntry as u64, 0, 0) {
        1 => Some(Some(DirEntry {
            ino: raw.ino,
            mode: raw.mode,
            name: raw.name,
            name_len: (raw.name_len as usize).min(raw.name.len() - 1),
        })),
        0 => Some(None),
        _ => None,
    }
}

pub fn mkdir(path: &str) -> bool {
    let bytes = match path_arg(path) { Some(value) => value, None => return false };
    let rc = sys::call(15, bytes.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = bytes;
    rc == 0
}

/* Remove a file or an empty directory (kernel refuses a non-empty one, so
 * recursive delete is driven from the shell). */
pub fn unlink(path: &str) -> bool {
    let bytes = match path_arg(path) { Some(value) => value, None => return false };
    let rc = sys::call(20, bytes.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = bytes;
    rc == 0
}

/* Rename/move `from` to `to`. Returns false when the move did not happen:
 * the file system back end lacks rename support (FAT, ISO9660, exFAT), the two
 * paths are on different mounts, or either path is invalid. Use
 * `rename_code` when the difference matters. */
pub fn rename(from: &str, to: &str) -> bool {
    rename_code(from, to) == 0
}

/// The two paths are on different mounts. Nothing is wrong with either one:
/// the move needs copy + delete. (kernel/trap.c FS_EXDEV)
pub const ERR_EXDEV: i64 = -3;

/// Same mount, but the back end has no rename (FAT/ISO9660/exFAT) or the mount
/// is read-only. (kernel/trap.c FS_ENOTSUP)
pub const ERR_NOSYS: i64 = -4;

/// Raw answer of SYS_RENAME: 0, or one of the codes above / -1.
pub fn rename_code(from: &str, to: &str) -> i64 {
    let a = match path_arg(from) { Some(value) => value, None => return -1 };
    let b = match path_arg(to) { Some(value) => value, None => return -1 };
    let rc = sys::call(21, a.as_ptr() as u64, b.as_ptr() as u64, 0, 0);
    let _keep_alive = (a, b);
    rc
}

/* Run a PE32 (i386) image directly from the VFS through the WOW32 executor. */
pub fn pe32_exec(path: &str) -> bool {
    let bytes = match path_arg(path) { Some(value) => value, None => return false };
    let rc = sys::call(41, bytes.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = bytes;
    rc == 0
}

/* ---- mount points (calls 22-24, ABI mirrors kernel/mountcfg.h) -------- */

/* Mirrors VFS_MOUNT_MAX in fs/vfs_mount.h: the kernel refuses a buffer with
 * more rows than its own table, and a shell that asked for only 8 would stop
 * seeing mounts once the root layout publishes more than that. */
pub const MOUNT_MAX: usize = 16;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct MountInfo {
    pub path: [u8; 64],
    pub dev: [u8; 16],
    pub fstype: [u8; 12],
    pub active: u8,
    pub readonly: u8,
    pad: [u8; 2],
}

const _: [(); 96] = [(); core::mem::size_of::<MountInfo>()];

fn field(bytes: &[u8]) -> &str {
    let mut n = 0;
    while n < bytes.len() && bytes[n] != 0 {
        n += 1;
    }
    core::str::from_utf8(&bytes[..n]).unwrap_or("")
}

impl MountInfo {
    pub fn zeroed() -> MountInfo {
        MountInfo {
            path: [0; 64],
            dev: [0; 16],
            fstype: [0; 12],
            active: 0,
            readonly: 0,
            pad: [0; 2],
        }
    }
    pub fn path(&self) -> &str { field(&self.path) }
    pub fn dev(&self) -> &str { field(&self.dev) }
    pub fn fstype(&self) -> &str { field(&self.fstype) }
}

fn short_arg<const N: usize>(value: &str) -> Option<[u8; N]> {
    if value.is_empty() || value.len() >= N || value.as_bytes().contains(&0) {
        return None;
    }
    let mut bytes = [0u8; N];
    bytes[..value.len()].copy_from_slice(value.as_bytes());
    Some(bytes)
}

/// Mount `dev` (logical name or a block-device name) at `path`.
pub fn mount(path: &str, dev: &str, fstype: &str) -> bool {
    let p = match path_arg(path) { Some(value) => value, None => return false };
    let d = match short_arg::<16>(dev) { Some(value) => value, None => return false };
    let f = match short_arg::<12>(fstype) { Some(value) => value, None => return false };
    let rc = sys::call(22, p.as_ptr() as u64, d.as_ptr() as u64,
                       f.as_ptr() as u64, 0);
    let _keep_alive = (p, d, f);
    rc == 0
}

pub fn umount(path: &str) -> bool {
    let p = match path_arg(path) { Some(value) => value, None => return false };
    let rc = sys::call(23, p.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = p;
    rc == 0
}

/// Snapshot the kernel mount table. Returns the number of active entries.
pub fn mounts(out: &mut [MountInfo]) -> i64 {
    if out.is_empty() || out.len() > MOUNT_MAX {
        return -1;
    }
    sys::call(24, out.as_mut_ptr() as u64, out.len() as u64, 0, 0)
}
