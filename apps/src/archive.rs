//! Built-in archive readers (ZIP, tar/tar.gz, 7z and RAR).
//!
//! The kernel ships no heap allocator for ring-3 apps, so everything in this
//! module works from caller-provided buffers: a random-access [`Source`], a
//! streaming [`ExtractSink`] and (for the LZ-based codecs) one dictionary
//! slice.  No `alloc`, no `std`, no panics on malformed input.
//!
//! The parsers never write outside `dest`: every archive path is normalised
//! here (backslashes folded to `/`, drive letters and `..` components dropped)
//! before it reaches the sink, so a hostile archive cannot escape the chosen
//! directory.

#![allow(dead_code)]

use core::cmp::min;

#[path = "archive/deflate.rs"]
pub mod deflate;
#[path = "archive/lzma.rs"]
pub mod lzma;
#[path = "archive/rar.rs"]
pub mod rar;
#[path = "archive/sevenz.rs"]
pub mod sevenz;

/// Errors shared by the archive front ends.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ArchiveError {
    BadFormat,
    Truncated,
    BadData,
    Unsupported,
    Encrypted,
    Io,
    TooLarge,
    NoSpace,
}

/// Random-access byte source. `read_at` returns the number of bytes copied
/// (short only at EOF) and 0 on an I/O failure.
pub trait Source {
    fn len(&self) -> u64;
    fn read_at(&self, off: u64, buf: &mut [u8]) -> usize;
}

impl Source for [u8] {
    fn len(&self) -> u64 { self.len() as u64 }
    fn read_at(&self, off: u64, buf: &mut [u8]) -> usize {
        if off >= self.len() as u64 { return 0; }
        let n = min(buf.len(), self.len() - off as usize);
        buf[..n].copy_from_slice(&self[off as usize..off as usize + n]);
        n
    }
}

impl<'a> Source for &'a [u8] {
    fn len(&self) -> u64 { (*self).len() as u64 }
    fn read_at(&self, off: u64, buf: &mut [u8]) -> usize {
        (**self).read_at(off, buf)
    }
}

/// A bounded view of another source, used for a single member stream.
pub struct Window<'a> {
    pub src: &'a dyn Source,
    pub base: u64,
    pub len: u64,
}

impl<'a> Source for Window<'a> {
    fn len(&self) -> u64 { self.len }
    fn read_at(&self, off: u64, buf: &mut [u8]) -> usize {
        if off >= self.len { return 0; }
        let want = min(buf.len() as u64, self.len - off) as usize;
        self.src.read_at(self.base + off, &mut buf[..want])
    }
}

/// Streaming byte output for decompressors.
pub trait Out {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError>;
}

impl Out for &mut [u8] {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        if data.len() > self.len() { return Err(ArchiveError::NoSpace); }
        let (a, b) = core::mem::take(self).split_at_mut(data.len());
        a.copy_from_slice(data);
        *self = b;
        Ok(())
    }
}

/// Plain listing callback.
pub trait ListSink {
    fn entry(&mut self, path: &[u8], size: u64, packed: u64, is_dir: bool);
    fn note(&mut self, _msg: &str) {}
}

/// Extraction callback.  `begin` returning `Ok(false)` skips an entry while
/// still letting the decoder consume its data (needed by solid streams).
pub trait ExtractSink {
    fn begin(&mut self, path: &[u8], size: u64, is_dir: bool) -> Result<bool, ArchiveError>;
    fn data(&mut self, data: &[u8]) -> Result<(), ArchiveError>;
    fn end(&mut self, ok: bool);
    fn note(&mut self, _msg: &str) {}
}

/// Count bytes flowing through an `ExtractSink` and optionally verify CRC.
pub struct MeterOut<'a> {
    pub sink: &'a mut dyn ExtractSink,
    pub total: u64,
    pub limit: u64,
    pub crc: u32,
    pub check_crc: bool,
}

impl<'a> MeterOut<'a> {
    pub fn new(sink: &'a mut dyn ExtractSink, limit: u64, check_crc: bool) -> MeterOut<'a> {
        MeterOut { sink, total: 0, limit, crc: 0, check_crc }
    }
}

impl<'a> Out for MeterOut<'a> {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        if data.len() as u64 > self.limit.saturating_sub(self.total) {
            return Err(ArchiveError::TooLarge);
        }
        self.sink.data(data)?;
        self.total += data.len() as u64;
        if self.check_crc {
            self.crc = crc32_update(self.crc, data);
        }
        Ok(())
    }
}

/// Byte-oriented sink adapter used when a `ListSink`/`ExtractSink` is handy
/// as an `Out`.
pub struct SinkOut<'a>(pub &'a mut dyn ExtractSink);

impl<'a> Out for SinkOut<'a> {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        self.0.data(data)
    }
}

pub fn crc32_update(mut crc: u32, data: &[u8]) -> u32 {
    crc = !crc;
    for &b in data {
        crc ^= b as u32;
        for _ in 0..8 {
            let m = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (0xEDB8_8320 & m);
        }
    }
    !crc
}

pub fn crc32(data: &[u8]) -> u32 { crc32_update(0, data) }

pub fn rd16le(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}
pub fn rd32le(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}
pub fn rd64le(b: &[u8], o: usize) -> u64 {
    let mut a = [0u8; 8];
    a.copy_from_slice(&b[o..o + 8]);
    u64::from_le_bytes(a)
}

/// Read exactly `buf.len()` bytes at `off` (false on short read/error).
pub fn read_exact_at(src: &dyn Source, off: u64, buf: &mut [u8]) -> bool {
    let mut got = 0usize;
    while got < buf.len() {
        let n = src.read_at(off + got as u64, &mut buf[got..]);
        if n == 0 { return false; }
        got += n;
    }
    true
}

/// Copy `len` bytes from `src[off..]` to `out`, in chunks.
pub fn copy_range(src: &dyn Source, off: u64, len: u64, out: &mut dyn Out) -> Result<(), ArchiveError> {
    let mut buf = [0u8; 4096];
    let mut done = 0u64;
    while done < len {
        let want = min(buf.len() as u64, len - done) as usize;
        if !read_exact_at(src, off + done, &mut buf[..want]) {
            return Err(ArchiveError::Truncated);
        }
        out.write(&buf[..want])?;
        done += want as u64;
    }
    Ok(())
}

/// Normalise an archive member name into `out` and return its length.
///
/// Rules: `\` becomes `/`, leading slashes are removed, empty/`.` components
/// collapse, and any `..` component (or a colon, which denotes a drive or
/// NTFS stream on Windows) rejects the whole name.  A trailing `/` is kept
/// only when `keep_trailing_slash` is set.  Returns `None` for a path that
/// must not be extracted.
pub fn sanitize_path(raw: &[u8], out: &mut [u8], keep_trailing_slash: bool) -> Option<usize> {
    let mut n = 0usize;
    let mut need_sep = false;
    let mut i = 0usize;
    let trailing = raw.last() == Some(&b'/') || raw.last() == Some(&b'\\');
    while i < raw.len() {
        let c = raw[i];
        if c == b'/' || c == b'\\' {
            if n > 0 { need_sep = true; }
            i += 1;
            continue;
        }
        // Collect component.
        let start = i;
        while i < raw.len() && raw[i] != b'/' && raw[i] != b'\\' {
            if raw[i] == b':' { return None; }
            i += 1;
        }
        let comp = &raw[start..i];
        if comp.is_empty() || comp == b"." { continue; }
        if comp == b".." { return None; }
        if need_sep {
            if n >= out.len() { return None; }
            out[n] = b'/';
            n += 1;
            need_sep = false;
        }
        if n + comp.len() > out.len() { return None; }
        out[n..n + comp.len()].copy_from_slice(comp);
        n += comp.len();
    }
    if n == 0 { return None; }
    if keep_trailing_slash && trailing {
        if n >= out.len() { return None; }
        out[n] = b'/';
        n += 1;
    }
    Some(n)
}

/// Archive container kind.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind { Zip, TarGz, SevenZ, Rar }

/// Choose a reader by magic first, then by extension for bare tar files.
pub fn detect(src: &dyn Source, name: Option<&str>) -> Option<Kind> {
    let mut h = [0u8; 8];
    let n = src.read_at(0, &mut h);
    if n >= 4 && &h[..4] == b"PK\x03\x04" || n >= 4 && &h[..4] == b"PK\x05\x06" {
        return Some(Kind::Zip);
    }
    if n >= 2 && h[0] == 0x1f && h[1] == 0x8b { return Some(Kind::TarGz); }
    if n >= 6 && &h[..6] == b"7z\xBC\xAF\x27\x1C" { return Some(Kind::SevenZ); }
    if n >= 7 && &h[..7] == b"Rar!\x1a\x07\x00" || n >= 8 && &h[..8] == b"Rar!\x1a\x07\x01\x00" {
        return Some(Kind::Rar);
    }
    if let Some(nm) = name {
        let low = nm.as_bytes();
        if low.ends_with(b".tar") { return Some(Kind::TarGz); }
        if low.ends_with(b".tgz") || low.ends_with(b".tar.gz") { return Some(Kind::TarGz); }
        if low.ends_with(b".zip") { return Some(Kind::Zip); }
        if low.ends_with(b".7z") { return Some(Kind::SevenZ); }
        if low.ends_with(b".rar") { return Some(Kind::Rar); }
    }
    None
}

/// List an archive.
pub fn list(src: &dyn Source, kind: Kind, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    match kind {
        Kind::Zip => zip::list(src, sink),
        Kind::TarGz => tar::list(src, sink),
        Kind::SevenZ => sevenz::list(src, sink),
        Kind::Rar => rar::list(src, sink),
    }
}

/// Extract an archive into `sink`.  `dict` is a caller-owned scratch buffer
/// for LZMA/LZSS dictionaries (the shell reuses one static 16 MiB arena).
pub fn extract(
    src: &dyn Source, kind: Kind, dict: &mut [u8], sink: &mut dyn ExtractSink,
) -> Result<(), ArchiveError> {
    match kind {
        Kind::Zip => zip::extract(src, sink),
        Kind::TarGz => tar::extract(src, sink),
        Kind::SevenZ => sevenz::extract(src, dict, sink),
        Kind::Rar => rar::extract(src, dict, sink),
    }
}

#[path = "archive/zip.rs"]
pub mod zip;
#[path = "archive/tar.rs"]
pub mod tar;

/// Simple formatted output helper for no_std diagnostics.
pub fn fmt_u64(mut v: u64, out: &mut [u8; 20]) -> usize {
    if v == 0 { out[0] = b'0'; return 1; }
    let mut tmp = [0u8; 20];
    let mut n = 0usize;
    while v > 0 { tmp[n] = b'0' + (v % 10) as u8; v /= 10; n += 1; }
    for i in 0..n { out[i] = tmp[n - 1 - i]; }
    n
}
