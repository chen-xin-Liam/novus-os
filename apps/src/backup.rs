//! Novus OS system backup engine: full-machine snapshots, selective
//! directory backups, content verification and restore.
//!
//! The on-disk format (`NVBK1`) is a streaming container built for the
//! freestanding user space: no heap, fixed path limits and callback-driven
//! file I/O. Every file record carries its size, mode and SHA-256 of its
//! contents; a footer repeats the totals and covers every byte before it with
//! an archive-wide SHA-256. A backup is written in two passes per file: the
//! first hashes the source, the second copies the bytes while hashing them
//! again, so a file that changes underneath the backup aborts the snapshot
//! instead of silently recording a torn image.
//!
//! The engine is generic over [`BackupFs`]; the kernel-facing adapter lives in
//! `backup_fs.rs`, while host tests drive it with an in-memory filesystem.

use core::cmp::min;

#[path = "../../lib/novuslib-rs/src/crypto/sha256.rs"]
mod sha256;
use sha256::Sha256;

pub const HEADER_LEN: usize = 32;
pub const REC_HDR_LEN: usize = 48;
pub const FOOTER_LEN: usize = 72;
pub const MAX_PATH: usize = 255;
const IO_CHUNK: usize = 4096;

const MAGIC_HEADER: &[u8; 8] = b"NVBK1\0\0\0";
const MAGIC_FOOTER: &[u8; 8] = b"NVBKFTR1";
const TAG_DIR: u8 = 1;
const TAG_FILE: u8 = 2;
const TAG_END: u8 = 3;
const KIND_FULL: u8 = 0;
const KIND_SELECTIVE: u8 = 1;

/// A backup kind stored in the archive header.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BackupKind {
    /// Whole persisted root tree.
    Full,
    /// Explicitly selected files/directories.
    Selective,
}

impl BackupKind {
    pub fn text(self) -> &'static str {
        match self {
            BackupKind::Full => "full",
            BackupKind::Selective => "selective",
        }
    }
}

/// Errors returned by the backup engine.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BackupError {
    BadMagic,
    Unsupported,
    BadFormat,
    Truncated,
    HashMismatch,
    Io,
    NotFound,
    InvalidPath,
    Changed,
}

impl BackupError {
    pub fn text(self) -> &'static str {
        match self {
            BackupError::BadMagic => "not a Novus backup archive",
            BackupError::Unsupported => "unsupported backup archive version",
            BackupError::BadFormat => "malformed backup archive",
            BackupError::Truncated => "unexpected end of backup archive",
            BackupError::HashMismatch => "backup content hash mismatch",
            BackupError::Io => "I/O error",
            BackupError::NotFound => "file not found",
            BackupError::InvalidPath => "invalid path or source list",
            BackupError::Changed => "source file changed during backup",
        }
    }
}

/// Metadata needed by the backup engine.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FsStat {
    pub size: u64,
    pub is_dir: bool,
    pub mode: u16,
}

/// Filesystem operations the backup engine needs. Paths are absolute for
/// source/destination operations (`/Novus/...`); archive member paths are
/// handled by the engine itself.
pub trait BackupFs {
    fn stat(&mut self, path: &str) -> Option<FsStat>;
    fn open_read(&mut self, path: &str) -> Option<u64>;
    /// `0` = EOF, negative = error, positive = bytes read.
    fn read(&mut self, handle: u64, buf: &mut [u8]) -> i64;
    fn open_dir(&mut self, path: &str) -> Option<u64>;
    /// `0` = end of directory, negative = error, positive = name bytes copied.
    fn read_dir(&mut self, handle: u64, name: &mut [u8]) -> i32;
    fn open_write(&mut self, path: &str) -> Option<u64>;
    fn write(&mut self, handle: u64, data: &[u8]) -> bool;
    fn sync(&mut self, handle: u64);
    fn close(&mut self, handle: u64);
    fn mkdir(&mut self, path: &str) -> bool;
    fn unlink(&mut self, path: &str) -> bool;
    fn rename(&mut self, from: &str, to: &str) -> bool;
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BackupInfo {
    pub kind: BackupKind,
    pub entries: u64,
    pub files: u64,
    pub dirs: u64,
    pub data_bytes: u64,
    pub archive_bytes: u64,
    pub digest: [u8; 32],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CreateStats {
    pub files: u64,
    pub dirs: u64,
    pub data_bytes: u64,
    pub archive_bytes: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RestoreStats {
    pub files: u64,
    pub dirs: u64,
    pub bytes: u64,
}

/// A normalized absolute path (no trailing slash except root, no `.`/`..`).
#[derive(Clone, Copy)]
struct P {
    b: [u8; 256],
    len: usize,
}

impl P {
    fn empty() -> P {
        P { b: [0; 256], len: 0 }
    }

    fn root() -> P {
        let mut p = P::empty();
        p.b[0] = b'/';
        p.len = 1;
        p
    }

    fn as_str(&self) -> &str {
        core::str::from_utf8(&self.b[..self.len]).unwrap_or("")
    }

    fn is_root(&self) -> bool {
        self.len == 1 && self.b[0] == b'/'
    }

    fn push(&mut self, name: &str) -> bool {
        let nb = name.as_bytes();
        if nb.is_empty() {
            return true;
        }
        let need_slash = self.len > 0 && self.b[self.len - 1] != b'/';
        if self.len + (if need_slash { 1 } else { 0 }) + nb.len() > MAX_PATH {
            return false;
        }
        if need_slash {
            self.b[self.len] = b'/';
            self.len += 1;
        }
        self.b[self.len..self.len + nb.len()].copy_from_slice(nb);
        self.len += nb.len();
        true
    }

    fn parent(&self) -> Option<P> {
        if self.len <= 1 {
            return None;
        }
        let mut cut = self.len;
        while cut > 0 && self.b[cut - 1] != b'/' {
            cut -= 1;
        }
        if cut == 0 {
            return None;
        }
        let plen = if cut == 1 { 1 } else { cut - 1 };
        let mut p = P::empty();
        p.b[..plen].copy_from_slice(&self.b[..plen]);
        p.len = plen;
        Some(p)
    }
}

fn normalize_abs(input: &str) -> Result<P, BackupError> {
    let bytes = input.as_bytes();
    if bytes.is_empty() || bytes.contains(&0) || bytes[0] != b'/' {
        return Err(BackupError::InvalidPath);
    }
    if input.len() > MAX_PATH {
        return Err(BackupError::InvalidPath);
    }
    let mut p = P::root();
    for comp in input.split('/') {
        if comp.is_empty() || comp == "." {
            continue;
        }
        if comp == ".." {
            return Err(BackupError::InvalidPath);
        }
        if !p.push(comp) {
            return Err(BackupError::InvalidPath);
        }
    }
    Ok(p)
}

fn validate_archive_path(path: &str) -> bool {
    if path.is_empty() || path.len() > MAX_PATH || path.starts_with('/')
        || path.ends_with('/') || path.as_bytes().contains(&0)
    {
        return false;
    }
    for comp in path.split('/') {
        if comp.is_empty() || comp == "." || comp == ".." {
            return false;
        }
    }
    true
}

fn archive_name_of(p: &P) -> &str {
    let s = p.as_str();
    if s.starts_with('/') { &s[1..] } else { s }
}

fn path_under(path: &str, prefix: &str) -> bool {
    path == prefix
        || (path.len() > prefix.len()
            && path.as_bytes().starts_with(prefix.as_bytes())
            && path.as_bytes()[prefix.len()] == b'/')
}

fn full_path(root: &P, rel: &str) -> Result<P, BackupError> {
    if !validate_archive_path(rel) {
        return Err(BackupError::InvalidPath);
    }
    let mut p = *root;
    if p.is_root() {
        p.len = 1;
    }
    if !p.push(rel) {
        return Err(BackupError::InvalidPath);
    }
    Ok(p)
}

/// Default exclusions for a whole-machine snapshot: virtual/pseudo mounts,
/// volatile trees, removable media and the default backup store (so snapshots
/// do not recursively capture older snapshots).
fn excluded_from_full(arch: &str) -> bool {
    const SKIP: &[&str] = &[
        "proc", "dev", "sys", "tmp", "run", "media", "Novus/backups",
    ];
    for s in SKIP {
        if path_under(arch, s) {
            return true;
        }
    }
    false
}

fn put_u16(dst: &mut [u8], off: usize, v: u16) {
    dst[off..off + 2].copy_from_slice(&v.to_le_bytes());
}

fn put_u32(dst: &mut [u8], off: usize, v: u32) {
    dst[off..off + 4].copy_from_slice(&v.to_le_bytes());
}

fn put_u64(dst: &mut [u8], off: usize, v: u64) {
    dst[off..off + 8].copy_from_slice(&v.to_le_bytes());
}

fn get_u16(src: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([src[off], src[off + 1]])
}

fn get_u32(src: &[u8], off: usize) -> u32 {
    let mut b = [0u8; 4];
    b.copy_from_slice(&src[off..off + 4]);
    u32::from_le_bytes(b)
}

fn get_u64(src: &[u8], off: usize) -> u64 {
    let mut b = [0u8; 8];
    b.copy_from_slice(&src[off..off + 8]);
    u64::from_le_bytes(b)
}

fn make_record_header(tag: u8, path_len: usize, mode: u16, size: u64,
                      hash: &[u8; 32]) -> [u8; REC_HDR_LEN] {
    let mut h = [0u8; REC_HDR_LEN];
    h[0] = tag;
    put_u16(&mut h, 1, path_len as u16);
    put_u16(&mut h, 3, mode);
    put_u64(&mut h, 5, size);
    h[13..45].copy_from_slice(hash);
    /* bytes 45..48 stay reserved zero */
    h
}

fn read_meta_header(hdr: &[u8; REC_HDR_LEN]) -> Result<(u8, usize, u16, u64, [u8; 32]), BackupError> {
    let tag = hdr[0];
    let path_len = get_u16(hdr, 1) as usize;
    let mode = get_u16(hdr, 3);
    let size = get_u64(hdr, 5);
    let mut hash = [0u8; 32];
    hash.copy_from_slice(&hdr[13..45]);
    if hdr[45] != 0 || hdr[46] != 0 || hdr[47] != 0 {
        return Err(BackupError::BadFormat);
    }
    Ok((tag, path_len, mode, size, hash))
}

struct Creator<'a> {
    io: &'a mut dyn BackupFs,
    handle: Option<u64>,
    hasher: Sha256,
    bytes: u64,
    dest: P,
    kind: BackupKind,
    stats: CreateStats,
}

impl<'a> Creator<'a> {
    fn raw_hashed(&mut self, data: &[u8]) -> Result<(), BackupError> {
        let Some(h) = self.handle else { return Err(BackupError::Io); };
        if !self.io.write(h, data) {
            return Err(BackupError::Io);
        }
        self.hasher.update(data);
        self.bytes += data.len() as u64;
        Ok(())
    }

    fn raw_direct(&mut self, data: &[u8]) -> Result<(), BackupError> {
        let Some(h) = self.handle else { return Err(BackupError::Io); };
        if !self.io.write(h, data) {
            return Err(BackupError::Io);
        }
        self.bytes += data.len() as u64;
        Ok(())
    }

    fn abort(&mut self, dest: &str) {
        if let Some(h) = self.handle.take() {
            self.io.close(h);
        }
        let _ = self.io.unlink(dest);
    }

    fn emit_dir(&mut self, arch: &str, mode: u16) -> Result<(), BackupError> {
        if !validate_archive_path(arch) {
            return Err(BackupError::InvalidPath);
        }
        let hdr = make_record_header(TAG_DIR, arch.len(), mode, 0, &[0u8; 32]);
        self.raw_hashed(&hdr)?;
        self.raw_hashed(arch.as_bytes())?;
        self.stats.dirs += 1;
        Ok(())
    }

    fn hash_file(&mut self, src: &str) -> Result<(u64, [u8; 32]), BackupError> {
        let Some(fd) = self.io.open_read(src) else { return Err(BackupError::NotFound); };
        let mut h = Sha256::new();
        let mut size = 0u64;
        let mut buf = [0u8; IO_CHUNK];
        let res = loop {
            let n = self.io.read(fd, &mut buf);
            if n < 0 {
                break Err(BackupError::Io);
            }
            if n == 0 {
                break Ok((size, h.finish()));
            }
            let n = min(n as usize, IO_CHUNK);
            h.update(&buf[..n]);
            size += n as u64;
        };
        self.io.close(fd);
        res
    }

    fn emit_file(&mut self, src: &str, arch: &str, mode: u16) -> Result<(), BackupError> {
        if !validate_archive_path(arch) {
            return Err(BackupError::InvalidPath);
        }
        /* Pass 1: size and content digest. */
        let (size, digest) = self.hash_file(src)?;
        let hdr = make_record_header(TAG_FILE, arch.len(), mode, size, &digest);
        self.raw_hashed(&hdr)?;
        self.raw_hashed(arch.as_bytes())?;

        /* Pass 2: copy while hashing again; any drift aborts the archive. */
        let Some(fd) = self.io.open_read(src) else { return Err(BackupError::NotFound); };
        let mut h = Sha256::new();
        let mut copied = 0u64;
        let mut buf = [0u8; IO_CHUNK];
        let res = loop {
            let n = self.io.read(fd, &mut buf);
            if n < 0 {
                break Err(BackupError::Io);
            }
            if n == 0 {
                if copied != size || h.finish() != digest {
                    break Err(BackupError::Changed);
                }
                break Ok(());
            }
            let n = min(n as usize, IO_CHUNK);
            copied += n as u64;
            if copied > size {
                break Err(BackupError::Changed);
            }
            h.update(&buf[..n]);
            if let Err(e) = self.raw_hashed(&buf[..n]) {
                break Err(e);
            }
        };
        self.io.close(fd);
        res?;
        self.stats.files += 1;
        self.stats.data_bytes += size;
        Ok(())
    }

    fn walk_children(&mut self, dir_full: &P, depth: usize) -> Result<(), BackupError> {
        if depth > 40 {
            return Err(BackupError::InvalidPath);
        }
        let dir_s = dir_full.as_str();
        let Some(handle) = self.io.open_dir(dir_s) else {
            return Err(BackupError::Io);
        };
        let mut name_buf = [0u8; 256];
        let mut failed: Option<BackupError> = None;
        loop {
            let n = self.io.read_dir(handle, &mut name_buf);
            if n < 0 {
                failed = Some(BackupError::Io);
                break;
            }
            if n == 0 {
                break;
            }
            let n = min(n as usize, name_buf.len());
            let Ok(name) = core::str::from_utf8(&name_buf[..n]) else {
                failed = Some(BackupError::InvalidPath);
                break;
            };
            if name == "." || name == ".." || name.is_empty() || name.as_bytes().contains(&0) {
                continue;
            }
            if name.contains('/') {
                failed = Some(BackupError::InvalidPath);
                break;
            }
            let mut child = *dir_full;
            if !child.push(name) {
                failed = Some(BackupError::InvalidPath);
                break;
            }
            let arch = archive_name_of(&child);
            if self.kind == BackupKind::Full && excluded_from_full(arch) {
                continue;
            }
            if child.len == self.dest.len && child.b[..child.len] == self.dest.b[..self.dest.len] {
                continue;
            }
            let Some(st) = self.io.stat(child.as_str()) else {
                failed = Some(BackupError::NotFound);
                break;
            };
            let r = if st.is_dir {
                self.emit_dir(arch, st.mode)
                    .and_then(|_| self.walk_children(&child, depth + 1))
            } else {
                self.emit_file(child.as_str(), arch, st.mode)
            };
            if let Err(e) = r {
                failed = Some(e);
                break;
            }
        }
        self.io.close(handle);
        if let Some(e) = failed {
            return Err(e);
        }
        Ok(())
    }

    fn finish(mut self) -> Result<CreateStats, BackupError> {
        /* End record + footer. */
        let end = make_record_header(TAG_END, 0, 0, 0, &[0u8; 32]);
        self.raw_hashed(&end)?;
        let digest = core::mem::replace(&mut self.hasher, Sha256::new()).finish();
        let mut footer = [0u8; FOOTER_LEN];
        footer[..8].copy_from_slice(MAGIC_FOOTER);
        put_u64(&mut footer, 8, self.stats.files + self.stats.dirs);
        put_u64(&mut footer, 16, self.stats.files);
        put_u64(&mut footer, 24, self.stats.dirs);
        put_u64(&mut footer, 32, self.stats.data_bytes);
        footer[40..72].copy_from_slice(&digest);
        self.raw_direct(&footer)?;
        if let Some(h) = self.handle.take() {
            self.io.sync(h);
            self.io.close(h);
        }
        self.stats.archive_bytes = self.bytes;
        Ok(self.stats)
    }
}

/// Create a whole-machine snapshot (`BackupKind::Full`) or a selective
/// directory/file backup (`BackupKind::Selective`, `sources` must be absolute
/// paths). The destination archive is overwritten; on failure a partial
/// destination is removed.
pub fn create_snapshot(io: &mut dyn BackupFs, dest: &str, kind: BackupKind,
                       sources: &[&str]) -> Result<CreateStats, BackupError> {
    let dest_p = normalize_abs(dest)?;
    if dest_p.is_root() {
        return Err(BackupError::InvalidPath);
    }
    let mut src_paths = [P::root(); 32];
    let mut src_count = 0usize;
    if kind == BackupKind::Selective {
        if sources.is_empty() || sources.len() > src_paths.len() {
            return Err(BackupError::InvalidPath);
        }
        for s in sources {
            let p = normalize_abs(s)?;
            if p.len == dest_p.len && p.b[..p.len] == dest_p.b[..dest_p.len] {
                return Err(BackupError::InvalidPath);
            }
            if io.stat(p.as_str()).is_none() {
                return Err(BackupError::NotFound);
            }
            src_paths[src_count] = p;
            src_count += 1;
        }
    }
    if let Some(parent) = dest_p.parent() {
        ensure_dir_path(io, &parent)?;
    }
    let Some(handle) = io.open_write(dest_p.as_str()) else {
        return Err(BackupError::Io);
    };
    let mut c = Creator {
        io,
        handle: Some(handle),
        hasher: Sha256::new(),
        bytes: 0,
        dest: dest_p,
        kind,
        stats: CreateStats { files: 0, dirs: 0, data_bytes: 0, archive_bytes: 0 },
    };
    /* Header. */
    let mut header = [0u8; HEADER_LEN];
    header[..8].copy_from_slice(MAGIC_HEADER);
    put_u16(&mut header, 8, 1);
    header[10] = if kind == BackupKind::Full { KIND_FULL } else { KIND_SELECTIVE };
    header[11] = 0;
    put_u32(&mut header, 12, HEADER_LEN as u32);
    put_u64(&mut header, 16, 0);
    put_u64(&mut header, 24, 0);
    let mut result: Result<(), BackupError> = c.raw_hashed(&header);
    if result.is_ok() {
        if kind == BackupKind::Full {
            let root = P::root();
            result = c.walk_children(&root, 0);
        } else {
            for i in 0..src_count {
                let p = src_paths[i];
                let arch = archive_name_of(&p);
                if p.is_root() {
                    result = c.walk_children(&p, 0);
                } else {
                    let Some(st) = c.io.stat(p.as_str()) else {
                        result = Err(BackupError::NotFound);
                        break;
                    };
                    if st.is_dir {
                        result = c.emit_dir(arch, st.mode)
                            .and_then(|_| c.walk_children(&p, 0));
                    } else {
                        result = c.emit_file(p.as_str(), arch, st.mode);
                    }
                }
                if result.is_err() {
                    break;
                }
            }
        }
    }
    if let Err(e) = result {
        c.abort(dest);
        return Err(e);
    }
    c.finish()
}

struct Reader {
    handle: u64,
    hasher: Option<Sha256>,
    consumed: u64,
}

impl Reader {
    fn read_hashed(&mut self, io: &mut dyn BackupFs, buf: &mut [u8]) -> Result<(), BackupError> {
        let mut done = 0usize;
        while done < buf.len() {
            let n = io.read(self.handle, &mut buf[done..]);
            if n < 0 {
                return Err(BackupError::Io);
            }
            if n == 0 {
                return Err(BackupError::Truncated);
            }
            let take = min(n as usize, buf.len() - done);
            if let Some(h) = &mut self.hasher {
                h.update(&buf[done..done + take]);
            }
            done += take;
            self.consumed += take as u64;
        }
        Ok(())
    }

    fn read_raw(&mut self, io: &mut dyn BackupFs, buf: &mut [u8]) -> Result<(), BackupError> {
        let mut done = 0usize;
        while done < buf.len() {
            let n = io.read(self.handle, &mut buf[done..]);
            if n < 0 {
                return Err(BackupError::Io);
            }
            if n == 0 {
                return Err(BackupError::Truncated);
            }
            let take = min(n as usize, buf.len() - done);
            done += take;
            self.consumed += take as u64;
        }
        Ok(())
    }

    fn take_digest(&mut self) -> [u8; 32] {
        core::mem::replace(&mut self.hasher, None)
            .unwrap_or_else(Sha256::new)
            .finish()
    }
}

/// Observer used by [`scan_inner`]. Directories call `entry`; files call
/// `entry`, then zero or more `data`, then `end_file` (even on hash failure,
/// so the visitor can discard a temporary file).
pub struct EntryMeta<'a> {
    pub path: &'a str,
    pub mode: u16,
    pub size: u64,
    pub is_dir: bool,
}

pub trait ArchiveVisitor {
    fn entry(&mut self, io: &mut dyn BackupFs, meta: &EntryMeta,
             hash: &[u8; 32]) -> Result<(), BackupError>;
    fn data(&mut self, io: &mut dyn BackupFs, meta: &EntryMeta,
            chunk: &[u8]) -> Result<(), BackupError>;
    fn end_file(&mut self, io: &mut dyn BackupFs, meta: &EntryMeta,
                ok: bool) -> Result<(), BackupError>;
}

pub struct NullVisitor;

impl ArchiveVisitor for NullVisitor {
    fn entry(&mut self, _io: &mut dyn BackupFs, _meta: &EntryMeta,
             _hash: &[u8; 32]) -> Result<(), BackupError> {
        Ok(())
    }
    fn data(&mut self, _io: &mut dyn BackupFs, _meta: &EntryMeta,
            _chunk: &[u8]) -> Result<(), BackupError> {
        Ok(())
    }
    fn end_file(&mut self, _io: &mut dyn BackupFs, _meta: &EntryMeta,
                _ok: bool) -> Result<(), BackupError> {
        Ok(())
    }
}

fn parse_header(io: &mut dyn BackupFs, r: &mut Reader) -> Result<BackupKind, BackupError> {
    let mut h = [0u8; HEADER_LEN];
    r.read_hashed(io, &mut h)?;
    if &h[..8] != MAGIC_HEADER {
        return Err(BackupError::BadMagic);
    }
    if get_u16(&h, 8) != 1 {
        return Err(BackupError::Unsupported);
    }
    if get_u32(&h, 12) as usize != HEADER_LEN {
        return Err(BackupError::BadFormat);
    }
    match h[10] {
        KIND_FULL => Ok(BackupKind::Full),
        KIND_SELECTIVE => Ok(BackupKind::Selective),
        _ => Err(BackupError::BadFormat),
    }
}

fn scan_body(io: &mut dyn BackupFs, r: &mut Reader, visitor: &mut dyn ArchiveVisitor,
             info_out: &mut BackupInfo) -> Result<(), BackupError> {
    let kind = parse_header(io, r)?;
    info_out.kind = kind;
    let mut entries = 0u64;
    let mut files = 0u64;
    let mut dirs = 0u64;
    let mut data_bytes = 0u64;
    let mut path_buf = [0u8; 256];
    loop {
        let mut hdr = [0u8; REC_HDR_LEN];
        r.read_hashed(io, &mut hdr)?;
        let (tag, path_len, mode, size, hash) = read_meta_header(&hdr)?;
        if tag == TAG_END {
            if path_len != 0 || mode != 0 || size != 0 || hash != [0u8; 32] {
                return Err(BackupError::BadFormat);
            }
            break;
        }
        if tag != TAG_DIR && tag != TAG_FILE {
            return Err(BackupError::BadFormat);
        }
        if path_len == 0 || path_len > MAX_PATH {
            return Err(BackupError::BadFormat);
        }
        if tag == TAG_DIR && (size != 0u64 || hash != [0u8; 32]) {
            return Err(BackupError::BadFormat);
        }
        r.read_hashed(io, &mut path_buf[..path_len])?;
        let Ok(path) = core::str::from_utf8(&path_buf[..path_len]) else {
            return Err(BackupError::InvalidPath);
        };
        if !validate_archive_path(path) {
            return Err(BackupError::InvalidPath);
        }
        let is_dir = tag == TAG_DIR;
        let meta = EntryMeta { path, mode, size, is_dir };
        visitor.entry(io, &meta, &hash)?;
        entries += 1;
        if is_dir {
            dirs += 1;
        } else {
            files += 1;
            data_bytes += size;
            let mut fh = Sha256::new();
            let mut left = size;
            let mut buf = [0u8; IO_CHUNK];
            let mut io_fail: Option<BackupError> = None;
            while left > 0 {
                let take = min(left, IO_CHUNK as u64) as usize;
                if let Err(e) = r.read_hashed(io, &mut buf[..take]) {
                    io_fail = Some(e);
                    break;
                }
                fh.update(&buf[..take]);
                if let Err(e) = visitor.data(io, &meta, &buf[..take]) {
                    io_fail = Some(e);
                    break;
                }
                left -= take as u64;
            }
            let ok = io_fail.is_none() && fh.finish() == hash;
            let end_res = visitor.end_file(io, &meta, ok);
            if let Some(e) = io_fail {
                let _ = end_res;
                return Err(e);
            }
            end_res?;
            if !ok {
                return Err(BackupError::HashMismatch);
            }
        }
    }
    let archive_digest = r.take_digest();
    let mut footer = [0u8; FOOTER_LEN];
    r.read_raw(io, &mut footer)?;
    if &footer[..8] != MAGIC_FOOTER {
        return Err(BackupError::BadFormat);
    }
    let want_entries = get_u64(&footer, 8);
    let want_files = get_u64(&footer, 16);
    let want_dirs = get_u64(&footer, 24);
    let want_data = get_u64(&footer, 32);
    if want_entries != entries || want_files != files || want_dirs != dirs
        || want_data != data_bytes
    {
        return Err(BackupError::BadFormat);
    }
    if footer[40..72] != archive_digest {
        return Err(BackupError::HashMismatch);
    }
    let mut extra = [0u8; 1];
    let n = io.read(r.handle, &mut extra);
    if n < 0 {
        return Err(BackupError::Io);
    }
    if n > 0 {
        return Err(BackupError::BadFormat);
    }
    info_out.entries = entries;
    info_out.files = files;
    info_out.dirs = dirs;
    info_out.data_bytes = data_bytes;
    info_out.archive_bytes = r.consumed;
    info_out.digest = archive_digest;
    Ok(())
}

fn scan_inner(io: &mut dyn BackupFs, archive: &str, visitor: &mut dyn ArchiveVisitor,
              info_out: &mut BackupInfo) -> Result<(), BackupError> {
    let Some(handle) = io.open_read(archive) else { return Err(BackupError::NotFound); };
    let mut r = Reader { handle, hasher: Some(Sha256::new()), consumed: 0 };
    let res = scan_body(io, &mut r, visitor, info_out);
    io.close(handle);
    res
}

/// Verify every record, file digest and the archive-wide footer digest.
pub fn verify_backup(io: &mut dyn BackupFs, archive: &str) -> Result<BackupInfo, BackupError> {
    let mut info = BackupInfo {
        kind: BackupKind::Selective,
        entries: 0,
        files: 0,
        dirs: 0,
        data_bytes: 0,
        archive_bytes: 0,
        digest: [0u8; 32],
    };
    let mut v = NullVisitor;
    scan_inner(io, archive, &mut v, &mut info)?;
    Ok(info)
}

/// Walk a verified archive and report every entry to `sink`. Returns the
/// archive info. The whole archive is still verified while listing.
pub fn list_backup(io: &mut dyn BackupFs, archive: &str,
                   sink: &mut dyn FnMut(bool, u16, u64, &str)) -> Result<BackupInfo, BackupError> {
    struct ListV<'a> {
        sink: &'a mut dyn FnMut(bool, u16, u64, &str),
    }
    impl<'a> ArchiveVisitor for ListV<'a> {
        fn entry(&mut self, _io: &mut dyn BackupFs, meta: &EntryMeta,
                 _hash: &[u8; 32]) -> Result<(), BackupError> {
            (self.sink)(meta.is_dir, meta.mode, meta.size, meta.path);
            Ok(())
        }
        fn data(&mut self, _io: &mut dyn BackupFs, _meta: &EntryMeta,
                _chunk: &[u8]) -> Result<(), BackupError> {
            Ok(())
        }
        fn end_file(&mut self, _io: &mut dyn BackupFs, _meta: &EntryMeta,
                    _ok: bool) -> Result<(), BackupError> {
            Ok(())
        }
    }
    let mut info = BackupInfo {
        kind: BackupKind::Selective,
        entries: 0,
        files: 0,
        dirs: 0,
        data_bytes: 0,
        archive_bytes: 0,
        digest: [0u8; 32],
    };
    let mut v = ListV { sink };
    scan_inner(io, archive, &mut v, &mut info)?;
    Ok(info)
}

fn ensure_dir_path(io: &mut dyn BackupFs, path: &P) -> Result<(), BackupError> {
    if path.is_root() {
        return match io.stat("/") {
            Some(st) if st.is_dir => Ok(()),
            _ => Err(BackupError::Io),
        };
    }
    let mut prefix = P::root();
    for comp in path.as_str().split('/') {
        if comp.is_empty() {
            continue;
        }
        if !prefix.push(comp) {
            return Err(BackupError::InvalidPath);
        }
        match io.stat(prefix.as_str()) {
            Some(st) if st.is_dir => {}
            Some(_) => return Err(BackupError::Io),
            None => {
                if !io.mkdir(prefix.as_str()) {
                    return Err(BackupError::Io);
                }
            }
        }
    }
    Ok(())
}

struct RestoreV {
    root: P,
    only: Option<P>,
    stats: RestoreStats,
    active: bool,
    skip: bool,
    temp: P,
    target: P,
    handle: Option<u64>,
    file_bytes: u64,
}

impl RestoreV {
    fn wanted(&self, path: &str) -> bool {
        match &self.only {
            None => true,
            Some(p) => path_under(path, p.as_str()),
        }
    }
}

impl ArchiveVisitor for RestoreV {
    fn entry(&mut self, io: &mut dyn BackupFs, meta: &EntryMeta,
             _hash: &[u8; 32]) -> Result<(), BackupError> {
        self.active = false;
        self.skip = false;
        if !self.wanted(meta.path) {
            self.skip = true;
            return Ok(());
        }
        let tgt = full_path(&self.root, meta.path)?;
        if meta.is_dir {
            ensure_dir_path(io, &tgt)?;
            self.stats.dirs += 1;
            return Ok(());
        }
        if let Some(parent) = tgt.parent() {
            ensure_dir_path(io, &parent)?;
        }
        /* Stage into a sibling temporary file and rename after the content
         * hash checks out, so a corrupt/truncated read cannot replace a
         * previously good file. */
        let suffix = b".nvbk-tmp";
        if tgt.len + suffix.len() > MAX_PATH {
            return Err(BackupError::InvalidPath);
        }
        let mut tmp = tgt;
        tmp.b[tmp.len..tmp.len + suffix.len()].copy_from_slice(suffix);
        tmp.len += suffix.len();
        let Some(fd) = io.open_write(tmp.as_str()) else {
            return Err(BackupError::Io);
        };
        self.temp = tmp;
        self.target = tgt;
        self.handle = Some(fd);
        self.file_bytes = 0;
        self.active = true;
        Ok(())
    }

    fn data(&mut self, io: &mut dyn BackupFs, _meta: &EntryMeta,
            chunk: &[u8]) -> Result<(), BackupError> {
        if self.skip || !self.active {
            return Ok(());
        }
        let Some(fd) = self.handle else { return Err(BackupError::Io); };
        if !io.write(fd, chunk) {
            return Err(BackupError::Io);
        }
        self.file_bytes += chunk.len() as u64;
        Ok(())
    }

    fn end_file(&mut self, io: &mut dyn BackupFs, _meta: &EntryMeta,
                ok: bool) -> Result<(), BackupError> {
        if self.skip {
            return Ok(());
        }
        let fd = self.handle.take();
        if let Some(fd) = fd {
            if ok {
                io.sync(fd);
            }
            io.close(fd);
        }
        if !self.active {
            return Ok(());
        }
        self.active = false;
        if !ok {
            let _ = io.unlink(self.temp.as_str());
            return Ok(());
        }
        if !io.rename(self.temp.as_str(), self.target.as_str()) {
            let _ = io.unlink(self.temp.as_str());
            return Err(BackupError::Io);
        }
        self.stats.files += 1;
        self.stats.bytes += self.file_bytes;
        Ok(())
    }
}

/// Verify the archive, then restore its entries below `target_root` (use
/// `"/"` for an in-place system restore). `only_prefix`, when non-empty,
/// limits restore to that archive-relative path and its descendants.
pub fn restore_backup(io: &mut dyn BackupFs, archive: &str, target_root: &str,
                      only_prefix: Option<&str>) -> Result<RestoreStats, BackupError> {
    let root = normalize_abs(target_root)?;
    let only = match only_prefix {
        None => None,
        Some(s) => {
            let t = s.trim_start_matches('/').trim_end_matches('/');
            if t.is_empty() {
                None
            } else {
                if !validate_archive_path(t) {
                    return Err(BackupError::InvalidPath);
                }
                let mut p = P::empty();
                if !p.push(t) {
                    return Err(BackupError::InvalidPath);
                }
                Some(p)
            }
        }
    };
    /* First pass: prove the archive is intact before touching any target. */
    let _ = verify_backup(io, archive)?;
    ensure_dir_path(io, &root)?;
    let mut v = RestoreV {
        root,
        only,
        stats: RestoreStats { files: 0, dirs: 0, bytes: 0 },
        active: false,
        skip: false,
        temp: P::empty(),
        target: P::empty(),
        handle: None,
        file_bytes: 0,
    };
    let mut info = BackupInfo {
        kind: BackupKind::Selective,
        entries: 0,
        files: 0,
        dirs: 0,
        data_bytes: 0,
        archive_bytes: 0,
        digest: [0u8; 32],
    };
    scan_inner(io, archive, &mut v, &mut info)?;
    Ok(v.stats)
}
