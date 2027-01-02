//! Filesystem service client (kernel/trap.c and kernel/svc.h).

use crate::sys;

const PATH_MAX: usize = 256;
pub const MODE_FILE: u16 = 1;
pub const MODE_DIR: u16 = 2;
pub const MODE_LINK: u16 = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Stat {
    pub size: u64,
    pub mode: u16,
    pad: [u8; 6],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct RawDirEntry {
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

fn checked_path(path: &str) -> Result<[u8; PATH_MAX], i64> {
    if path.is_empty() || path.as_bytes().contains(&0) {
        return Err(sys::SVC_EINVAL);
    }
    if path.len() >= PATH_MAX {
        return Err(sys::SVC_ENAMETOOLONG);
    }
    let mut bytes = [0u8; PATH_MAX];
    bytes[..path.len()].copy_from_slice(path.as_bytes());
    Ok(bytes)
}

fn path_arg(path: &str) -> Option<[u8; PATH_MAX]> {
    checked_path(path).ok()
}

pub const AT_FDCWD: i64 = -100;
pub const O_RDONLY: u32 = 0;
pub const O_WRONLY: u32 = 1;
pub const O_RDWR: u32 = 2;
pub const O_CREAT: u32 = 0x40;
pub const O_EXCL: u32 = 0x80;
pub const O_TRUNC: u32 = 0x200;
pub const O_APPEND: u32 = 0x400;
pub const O_NONBLOCK: u32 = 0x800;
pub const F_DUPFD: u64 = 0;
pub const F_GETFL: u64 = 3;
pub const F_SETFL: u64 = 4;

/// Open with explicit access and creation flags, preserving the kernel errno.
/// Relative paths resolve below `dirfd`, or below the global root for
/// `AT_FDCWD` (Novus does not have a kernel cwd). Absolute paths ignore `dirfd`.
pub fn openat(dirfd: i64, path: &str, flags: u32) -> Result<u64, i64> {
    let bytes = checked_path(path)?;
    let fd = sys::call(55, dirfd as u64, bytes.as_ptr() as u64,
                       flags as u64, (path.len() + 1) as u64);
    if fd < 0 { Err(fd) } else { Ok(fd as u64) }
}

/// Compatibility wrapper: false opens an existing file for reading only;
/// true requests a writable file and creates it if absent.
pub fn open(path: &str, create: bool) -> Option<u64> {
    openat(AT_FDCWD, path, if create { O_RDWR | O_CREAT } else { O_RDONLY }).ok()
}

/// Legacy helper flags (not Linux flags). New callers should use `openat`.
pub const CREATE: u32 = 1;
pub const TRUNC: u32 = O_TRUNC;

/// Translate the legacy rewrite flags to the strict ABI for existing callers.
pub fn open_flags(path: &str, flags: u32) -> Option<u64> {
    if flags & !(CREATE | TRUNC) != 0 {
        return None;
    }
    let mut strict = if flags != 0 { O_RDWR } else { O_RDONLY };
    if flags & CREATE != 0 { strict |= O_CREAT; }
    if flags & TRUNC != 0 { strict |= O_TRUNC; }
    openat(AT_FDCWD, path, strict).ok()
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
pub const IOV_MAX: usize = 16;

/// Read at an explicit byte offset without moving the descriptor cursor.
pub fn pread(fd: u64, buf: &mut [u8], offset: i64) -> i64 {
    sys::call(56, fd, buf.as_mut_ptr() as u64, buf.len() as u64, offset as u64)
}

/// Write at an explicit byte offset without moving the cursor or appending.
pub fn pwrite(fd: u64, buf: &[u8], offset: i64) -> i64 {
    sys::call(57, fd, buf.as_ptr() as u64, buf.len() as u64, offset as u64)
}

pub fn fsync(fd: u64, data_only: bool) -> i64 {
    sys::call(58, fd, data_only as u64, 0, 0)
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct RawIoVec {
    base: u64,
    len: u64,
}

const _: [(); 16] = [(); core::mem::size_of::<RawIoVec>()];

/// Read into the buffers in order, moving at most `IO_MAX` bytes in total.
pub fn readv(fd: u64, bufs: &mut [&mut [u8]]) -> i64 {
    if bufs.len() > IOV_MAX {
        return sys::SVC_EINVAL;
    }
    let mut raw = [RawIoVec::default(); IOV_MAX];
    for (io, buf) in raw.iter_mut().zip(bufs.iter_mut()) {
        *io = RawIoVec { base: buf.as_mut_ptr() as u64, len: buf.len() as u64 };
    }
    sys::call(72, fd, raw.as_ptr() as u64, bufs.len() as u64, 0)
}

/// Write the buffers in order, moving at most `IO_MAX` bytes in total.
pub fn writev(fd: u64, bufs: &[&[u8]]) -> i64 {
    if bufs.len() > IOV_MAX {
        return sys::SVC_EINVAL;
    }
    let mut raw = [RawIoVec::default(); IOV_MAX];
    for (io, buf) in raw.iter_mut().zip(bufs.iter()) {
        *io = RawIoVec { base: buf.as_ptr() as u64, len: buf.len() as u64 };
    }
    sys::call(73, fd, raw.as_ptr() as u64, bufs.len() as u64, 0)
}

pub fn ftruncate(fd: u64, size: u64) -> i64 {
    sys::call(74, fd, size, 0, 0)
}

pub fn rmdir(path: &str) -> i64 {
    let bytes = match checked_path(path) { Ok(bytes) => bytes, Err(code) => return code };
    sys::call(75, bytes.as_ptr() as u64, 0, 0, 0)
}

pub fn ioctl(fd: u64, cmd: u64, arg: u64) -> i64 {
    sys::call(76, fd, cmd, arg, 0)
}

pub fn fstat(fd: u64) -> Result<Stat, i64> {
    let mut out = Stat { size: 0, mode: 0, pad: [0; 6] };
    let rc = sys::call(77, fd, &mut out as *mut Stat as u64, 0, 0);
    if rc == 0 { Ok(out) } else { Err(rc) }
}

pub fn truncate(path: &str, size: u64) -> i64 {
    let bytes = match checked_path(path) { Ok(bytes) => bytes, Err(code) => return code };
    sys::call(78, bytes.as_ptr() as u64, size, 0, 0)
}

/// Duplicate a descriptor within the current task, sharing its cursor and status flags.
pub fn dup(fd: u64) -> i64 {
    sys::call(79, fd, 0, 0, 0)
}

pub fn dup2(fd: u64, newfd: u64) -> i64 {
    sys::call(80, fd, newfd, 0, 0)
}

pub fn fcntl(fd: u64, cmd: u64, arg: u64) -> i64 {
    sys::call(81, fd, cmd, arg, 0)
}

/// Write every byte of `buf`, in kernel-sized pieces.
pub fn write_all(fd: u64, buf: &[u8]) -> bool {
    write_all_result(fd, buf).is_ok()
}

pub fn write_all_result(fd: u64, buf: &[u8]) -> Result<(), i64> {
    let mut off = 0usize;

    while off < buf.len() {
        let end = (off + IO_MAX).min(buf.len());
        let n = write(fd, &buf[off..end]);
        if n <= 0 {
            return Err(if n < 0 { n } else { sys::SVC_EIO });
        }
        off += n as usize;
    }
    Ok(())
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
    stat_code_flags(path, 0)
}

/// Like `stat_code`, but inspects a final symbolic link itself instead of
/// following it (SYS_STAT rdx bit0).
pub fn lstat_code(path: &str) -> i64 {
    stat_code_flags(path, 1)
}

fn stat_code_flags(path: &str, flags: u64) -> i64 {
    let Some(bytes) = path_arg(path) else {
        return -1;
    };
    let mut out = Stat { size: 0, mode: 0, pad: [0; 6] };
    let rc = sys::call(12, bytes.as_ptr() as u64, &mut out as *mut Stat as u64, flags, 0);
    let _keep_alive = bytes;
    if rc == 0 { 0 } else { rc }
}

pub fn stat(path: &str) -> Option<Stat> {
    stat_flags(path, 0)
}

/// Metadata of the final path component without following a symbolic link.
/// `mode == MODE_LINK` and `size == len(target)` for a symlink; intermediate
/// symlinks are still followed.
pub fn lstat(path: &str) -> Option<Stat> {
    stat_flags(path, 1)
}

fn stat_flags(path: &str, flags: u64) -> Option<Stat> {
    let bytes = path_arg(path)?;
    let mut out = Stat { size: 0, mode: 0, pad: [0; 6] };
    let rc = sys::call(12, bytes.as_ptr() as u64, &mut out as *mut Stat as u64, flags, 0);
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
    mkdir_code(path) == 0
}

/// Raw answer of SYS_MKDIR: zero on success, otherwise a service errno or the
/// legacy -1. The kernel used to answer -1 for every kind of refusal, so the
/// file manager could not tell "that name is taken" from "this volume is
/// read-only" and printed one sentence covering both. It now answers
/// SVC_EEXIST / SVC_EROFS where the reason is certain, and this is where that
/// answer is read back (see `apps/src/fsmsg.rs` for the wording).
pub fn mkdir_code(path: &str) -> i64 {
    let bytes = match path_arg(path) { Some(value) => value, None => return -1 };
    let rc = sys::call(15, bytes.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = bytes;
    rc
}

/* Remove a file or an empty directory (kernel refuses a non-empty one, so
 * recursive delete is driven from the shell). */
pub fn unlink(path: &str) -> bool {
    unlink_code(path) == 0
}

/// Raw answer of SYS_UNLINK: zero on success, otherwise a service errno.
/// The mount layer already knew *why* a delete was refused — no such entry,
/// not a directory, directory not empty, read-only volume, the program tree,
/// still open, back end without unlink — but the syscall folded all of them
/// into -1, so the file manager could only say "删除失败：目录非空或文件系统
/// 不支持" and leave the user guessing which of four things to fix. The
/// wording lives in `apps/src/fsmsg.rs` (`delete_note`).
pub fn unlink_code(path: &str) -> i64 {
    let bytes = match path_arg(path) { Some(value) => value, None => return -1 };
    let rc = sys::call(20, bytes.as_ptr() as u64, 0, 0, 0);
    let _keep_alive = bytes;
    rc
}

/* Rename/move `from` to `to`. Returns false when the move did not happen:
 * the file system back end lacks rename support (FAT, ISO9660, exFAT), the two
 * paths are on different mounts, or either path is invalid. Use
 * `rename_code` when the difference matters. */
pub fn rename(from: &str, to: &str) -> bool {
    rename_code(from, to) == 0
}

/// Raw answer of SYS_RENAME: zero or a service errno such as EXDEV or ENOTSUP.
pub fn rename_code(from: &str, to: &str) -> i64 {
    let a = match checked_path(from) { Ok(bytes) => bytes, Err(code) => return code };
    let b = match checked_path(to) { Ok(bytes) => bytes, Err(code) => return code };
    sys::call(21, a.as_ptr() as u64, b.as_ptr() as u64, 0, 0)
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

pub fn link(from: &str, to: &str) -> i64 {
    let a = match checked_path(from) { Ok(bytes) => bytes, Err(code) => return code };
    let b = match checked_path(to) { Ok(bytes) => bytes, Err(code) => return code };
    sys::call(54, a.as_ptr() as u64, b.as_ptr() as u64, 0, 0)
}

/// Create a symbolic link at `link` holding `target` verbatim (SYS_SYMLINK).
/// `target` need not exist and may be relative to the link's parent.
pub fn symlink(target: &str, link: &str) -> i64 {
    let a = match checked_path(target) { Ok(bytes) => bytes, Err(code) => return code };
    let b = match checked_path(link) { Ok(bytes) => bytes, Err(code) => return code };
    sys::call(91, a.as_ptr() as u64, b.as_ptr() as u64, 0, 0)
}

/// Read the target bytes of a symbolic link without following it (SYS_READLINK).
/// Returns the copied byte count, or a negative service errno (EINVAL when the
/// path is not a symlink, ENOENT when it does not exist).
pub fn readlink(path: &str, buf: &mut [u8]) -> i64 {
    if buf.is_empty() {
        return sys::SVC_EINVAL;
    }
    let bytes = match checked_path(path) { Ok(bytes) => bytes, Err(code) => return code };
    let cap = buf.len().min(255);
    sys::call(92, bytes.as_ptr() as u64, buf.as_mut_ptr() as u64, cap as u64, 0)
}

pub fn umount(path: &str) -> bool {
    umount_result(path) == 0
}

pub fn umount_result(path: &str) -> i64 {
    let p = match path_arg(path) { Some(value) => value, None => return sys::SVC_EINVAL };
    sys::call(23, p.as_ptr() as u64, 0, 0, 0)
}

/// Snapshot the kernel mount table. Returns the number of active entries.
pub fn mounts(out: &mut [MountInfo]) -> i64 {
    if out.is_empty() || out.len() > MOUNT_MAX {
        return -1;
    }
    sys::call(24, out.as_mut_ptr() as u64, out.len() as u64, 0, 0)
}
