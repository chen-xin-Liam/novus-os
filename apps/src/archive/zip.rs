//! ZIP reader: central-directory listing and extraction for stored/deflated
//! members, including ZIP64 sizes and data descriptors (the sizes always come
//! from the central directory).

use super::{
    ArchiveError, ExtractSink, ListSink, MeterOut, Out, Source, Window,
    copy_range, deflate, read_exact_at, rd16le, rd32le, rd64le, sanitize_path,
};

struct Eocd {
    entries: u64,
    cd_size: u64,
    cd_off: u64,
}

fn find_eocd(src: &dyn Source) -> Result<Eocd, ArchiveError> {
    let len = src.len();
    if len < 22 { return Err(ArchiveError::BadFormat); }
    let tail_len = core::cmp::min(len, 65557) as usize;
    let base = len - tail_len as u64;
    let mut buf = [0u8; 65557];
    if !read_exact_at(src, base, &mut buf[..tail_len]) {
        return Err(ArchiveError::Truncated);
    }
    let mut i = tail_len - 22;
    let mut found = None;
    loop {
        if buf[i] == 0x50 && buf[i + 1] == 0x4b && buf[i + 2] == 0x05 && buf[i + 3] == 0x06 {
            let comment = rd16le(&buf, i + 20) as usize;
            if i + 22 + comment == tail_len {
                found = Some(i);
                break;
            }
        }
        if i == 0 { break; }
        i -= 1;
    }
    let e = found.ok_or(ArchiveError::BadFormat)?;
    let disk = rd16le(&buf, e + 4);
    let cd_disk = rd16le(&buf, e + 6);
    let mut entries = rd16le(&buf, e + 10) as u64;
    let mut cd_size = rd32le(&buf, e + 12) as u64;
    let mut cd_off = rd32le(&buf, e + 16) as u64;
    if disk != 0 || cd_disk != 0 { return Err(ArchiveError::Unsupported); }
    if entries == 0xFFFF || cd_size == 0xFFFF_FFFF || cd_off == 0xFFFF_FFFF {
        let eocd_abs = base + e as u64;
        if eocd_abs < 20 { return Err(ArchiveError::BadData); }
        let mut loc = [0u8; 20];
        if !read_exact_at(src, eocd_abs - 20, &mut loc)
            || &loc[..4] != b"PK\x06\x07"
        {
            return Err(ArchiveError::BadData);
        }
        let zoff = rd64le(&loc, 8);
        let mut z = [0u8; 56];
        if !read_exact_at(src, zoff, &mut z) || &z[..4] != b"PK\x06\x06" {
            return Err(ArchiveError::BadData);
        }
        entries = rd64le(&z, 32);
        cd_size = rd64le(&z, 40);
        cd_off = rd64le(&z, 48);
    }
    Ok(Eocd { entries, cd_size, cd_off })
}

struct ZipEntry {
    raw_name: [u8; 1024],
    name_len: usize,
    flags: u16,
    method: u16,
    crc: u32,
    csize: u64,
    usize: u64,
    local_off: u64,
    ext_attr: u32,
    is_dir: bool,
}

impl ZipEntry {
    fn new() -> ZipEntry {
        ZipEntry {
            raw_name: [0; 1024], name_len: 0, flags: 0, method: 0, crc: 0,
            csize: 0, usize: 0, local_off: 0, ext_attr: 0, is_dir: false,
        }
    }
}

fn read_central(src: &dyn Source, off: u64, e: &mut ZipEntry) -> Result<u64, ArchiveError> {
    let mut h = [0u8; 46];
    if !read_exact_at(src, off, &mut h) { return Err(ArchiveError::Truncated); }
    if &h[..4] != b"PK\x01\x02" { return Err(ArchiveError::BadData); }
    e.flags = rd16le(&h, 8);
    e.method = rd16le(&h, 10);
    e.crc = rd32le(&h, 16);
    let mut csize = rd32le(&h, 20) as u64;
    let mut usize_ = rd32le(&h, 24) as u64;
    let nlen = rd16le(&h, 28) as usize;
    let elen = rd16le(&h, 30) as usize;
    let clen = rd16le(&h, 32) as usize;
    e.ext_attr = rd32le(&h, 38);
    let mut local_off = rd32le(&h, 42) as u64;
    if nlen > e.raw_name.len() || nlen == 0 { return Err(ArchiveError::BadData); }
    if !read_exact_at(src, off + 46, &mut e.raw_name[..nlen]) {
        return Err(ArchiveError::Truncated);
    }
    e.name_len = nlen;
    let mut extra = [0u8; 512];
    let ex_off = off + 46 + nlen as u64;
    let mut remaining = elen;
    // Extra fields are a sequence of (id:u16, len:u16, data).  We only need
    // the ZIP64 block; scan in bounded pieces so a huge comment/extra cannot
    // overflow a stack buffer.
    while remaining >= 4 {
        let want = core::cmp::min(remaining, extra.len());
        if !read_exact_at(src, ex_off, &mut extra[..want]) { return Err(ArchiveError::Truncated); }
        let mut p = 0usize;
        while p + 4 <= want {
            let id = rd16le(&extra, p);
            let sz = rd16le(&extra, p + 2) as usize;
            if id == 0x0001 {
                let d = &extra[p + 4..core::cmp::min(want, p + 4 + sz)];
                let mut q = 0usize;
                if usize_ == 0xFFFF_FFFF && q + 8 <= d.len() {
                    usize_ = rd64le(d, q); q += 8;
                }
                if csize == 0xFFFF_FFFF && q + 8 <= d.len() {
                    csize = rd64le(d, q); q += 8;
                }
                if local_off == 0xFFFF_FFFF && q + 8 <= d.len() {
                    local_off = rd64le(d, q);
                }
            }
            p += 4 + sz;
        }
        // We only scan the first chunk for ZIP64; central-directory extras are
        // tiny in practice, and reading every extra would require carrying
        // partial fields across chunks for no gain.
        if remaining > want { break; }
        remaining = 0;
    }
    let _ = clen;
    e.csize = csize;
    e.usize = usize_;
    e.local_off = local_off;
    let name = &e.raw_name[..nlen];
    e.is_dir = name.ends_with(b"/") || (e.ext_attr & 0x10) != 0;
    Ok(off + 46 + nlen as u64 + elen as u64 + clen as u64)
}

fn data_offset(src: &dyn Source, e: &ZipEntry) -> Result<u64, ArchiveError> {
    let mut lh = [0u8; 30];
    if !read_exact_at(src, e.local_off, &mut lh) { return Err(ArchiveError::Truncated); }
    if &lh[..4] != b"PK\x03\x04" { return Err(ArchiveError::BadData); }
    let nlen = rd16le(&lh, 26) as u64;
    let elen = rd16le(&lh, 28) as u64;
    Ok(e.local_off + 30 + nlen + elen)
}

fn for_each(
    src: &dyn Source,
    mut f: impl FnMut(&ZipEntry) -> Result<bool, ArchiveError>,
) -> Result<(), ArchiveError> {
    let eocd = find_eocd(src)?;
    let mut off = eocd.cd_off;
    let end = eocd.cd_off.checked_add(eocd.cd_size).ok_or(ArchiveError::BadData)?;
    if end > src.len() { return Err(ArchiveError::Truncated); }
    let mut e = ZipEntry::new();
    let mut i = 0u64;
    while i < eocd.entries {
        if off >= end { return Err(ArchiveError::BadData); }
        off = read_central(src, off, &mut e)?;
        if !f(&e)? { break; }
        i += 1;
    }
    Ok(())
}

pub fn list(src: &dyn Source, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    let mut norm = [0u8; 1024];
    for_each(src, |e| {
        if let Some(n) = sanitize_path(&e.raw_name[..e.name_len], &mut norm, e.is_dir) {
            sink.entry(&norm[..n], e.usize, e.csize, e.is_dir);
        }
        Ok(true)
    })
}

pub fn extract(src: &dyn Source, sink: &mut dyn ExtractSink) -> Result<(), ArchiveError> {
    let mut norm = [0u8; 1024];
    for_each(src, |e| {
        if e.flags & 1 != 0 { return Err(ArchiveError::Encrypted); }
        let Some(n) = sanitize_path(&e.raw_name[..e.name_len], &mut norm, e.is_dir) else {
            sink.note("zip: skipped unsafe path");
            return Ok(true);
        };
        if e.is_dir {
            let take = sink.begin(&norm[..n], 0, true)?;
            if take { sink.end(true); }
            return Ok(true);
        }
        let take = sink.begin(&norm[..n], e.usize, false)?;
        if !take { return Ok(true); }
        let off = match data_offset(src, e) {
            Ok(v) => v,
            Err(err) => { sink.end(false); return Err(err); }
        };
        if e.csize > src.len().saturating_sub(off) {
            sink.end(false);
            return Err(ArchiveError::Truncated);
        }
        let res = (|| -> Result<(), ArchiveError> {
            match e.method {
                0 => {
                    if e.csize != e.usize { return Err(ArchiveError::BadData); }
                    let mut m = MeterOut::new(sink, e.usize, true);
                    copy_range(src, off, e.csize, &mut m)?;
                    if m.total != e.usize { return Err(ArchiveError::BadData); }
                    if m.crc != e.crc { return Err(ArchiveError::BadData); }
                }
                8 => {
                    let mut m = MeterOut::new(sink, e.usize, true);
                    let w = Window { src, base: off, len: e.csize };
                    let end = off + e.csize;
                    // Raw deflate inside a Window: use a tiny adapter so the
                    // decoder sees offsets relative to the member data.
                    struct WinSrc<'a> { w: Window<'a>, base: u64 }
                    impl<'a> Source for WinSrc<'a> {
                        fn len(&self) -> u64 { self.w.len }
                        fn read_at(&self, o: u64, b: &mut [u8]) -> usize { self.w.read_at(o, b) }
                    }
                    let ws = WinSrc { w, base: 0 };
                    let _ = (&ws, end);
                    let got = deflate::inflate_raw_to(&ws, 0, e.csize, &mut m)?;
                    if got != e.usize || m.total != e.usize { return Err(ArchiveError::TooLarge); }
                    if m.crc != e.crc { return Err(ArchiveError::BadData); }
                }
                _ => return Err(ArchiveError::Unsupported),
            }
            Ok(())
        })();
        match res {
            Ok(()) => { sink.end(true); Ok(true) }
            Err(err) => { sink.end(false); Err(err) }
        }
    })
}

/// Helper for callers that only need the list of names: returns the first
/// member name matching `wanted` (prefix or exact).
pub fn has_member(src: &dyn Source, wanted: &[u8]) -> Result<bool, ArchiveError> {
    struct Find { wanted: [u8; 256], len: usize, hit: bool }
    impl ListSink for Find {
        fn entry(&mut self, path: &[u8], _size: u64, _packed: u64, _is_dir: bool) {
            let w = &self.wanted[..self.len];
            if path == w || path.starts_with(w) { self.hit = true; }
        }
    }
    let mut f = Find { wanted: [0; 256], len: 0, hit: false };
    let n = core::cmp::min(wanted.len(), 256);
    f.wanted[..n].copy_from_slice(&wanted[..n]);
    f.len = n;
    list(src, &mut f)?;
    Ok(f.hit)
}

// Keep the `Out` import referenced on toolchains that warn about it after
// inlining; some feature builds only use the copy path.
trait _Unused: Out {}
