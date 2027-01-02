//! Streaming tar reader with transparent gzip decoding (`tar.gz` / `.tgz`).
//!
//! tar is a 512-byte-block stream, so the parser is a small state machine fed
//! arbitrary chunks from either the plain file or the gzip inflater.  It
//! understands ustar prefix, GNU long names and pax `path=` records.

use super::{
    ArchiveError, ExtractSink, ListSink, Out, Source, deflate, read_exact_at,
    sanitize_path,
};

enum Target<'a> {
    List(&'a mut dyn ListSink),
    Extract(&'a mut dyn ExtractSink),
}

enum St {
    Header,
    Data { rem: u64, active: bool },
    Skip { rem: u64 },
    LongName { rem: u64, got: usize },
    Pax { rem: u64, got: usize },
    Extra { rem: u64 }, // padding bytes after a special/read entry
    Done,
}

pub struct TarParser<'a> {
    target: Target<'a>,
    state: St,
    blk: [u8; 512],
    blk_fill: usize,
    long_buf: [u8; 512],
    long_len: usize,
    pax_buf: [u8; 1024],
    pax_len: usize,
    entry_count: u64,
    pending_pad: u64,
}

impl<'a> TarParser<'a> {
    fn new(target: Target<'a>) -> TarParser<'a> {
        TarParser {
            target, state: St::Header, blk: [0; 512], blk_fill: 0,
            long_buf: [0; 512], long_len: 0, pax_buf: [0; 1024], pax_len: 0,
            entry_count: 0, pending_pad: 0,
        }
    }

    pub fn feed(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        let mut i = 0usize;
        while i < data.len() {
            match self.state {
                St::Done => return Ok(()),
                St::Header => {
                    let want = 512 - self.blk_fill;
                    let take = core::cmp::min(want, data.len() - i);
                    self.blk[self.blk_fill..self.blk_fill + take]
                        .copy_from_slice(&data[i..i + take]);
                    self.blk_fill += take;
                    i += take;
                    if self.blk_fill == 512 {
                        self.blk_fill = 0;
                        self.handle_header()?;
                    }
                }
                St::Data { ref mut rem, active } => {
                    let take = core::cmp::min(*rem, (data.len() - i) as u64) as usize;
                    if take > 0 {
                        if active {
                            if let Target::Extract(s) = &mut self.target {
                                if let Err(e) = s.data(&data[i..i + take]) {
                                    s.end(false);
                                    return Err(e);
                                }
                            }
                        }
                        i += take;
                        *rem -= take as u64;
                    }
                    if *rem == 0 {
                        if active {
                            if let Target::Extract(s) = &mut self.target {
                                s.end(true);
                            }
                        }
                        // The member's data is complete; consume its 512-byte
                        // padding (if any) before the next header block.
                        self.state = St::Skip { rem: self.pending_pad };
                        self.pending_pad = 0;
                    }
                }
                St::Extra { ref mut rem } | St::Skip { ref mut rem } => {
                    let take = core::cmp::min(*rem, (data.len() - i) as u64) as usize;
                    i += take;
                    *rem -= take as u64;
                    if *rem == 0 { self.state = St::Header; }
                }
                St::LongName { ref mut rem, ref mut got } => {
                    let take = core::cmp::min(*rem, (data.len() - i) as u64) as usize;
                    if *got < self.long_buf.len() {
                        let cp = core::cmp::min(take, self.long_buf.len() - *got);
                        self.long_buf[*got..*got + cp].copy_from_slice(&data[i..i + cp]);
                    }
                    *got += take;
                    *rem -= take as u64;
                    i += take;
                    if *rem == 0 {
                        self.long_len = core::cmp::min(*got, self.long_buf.len());
                        while self.long_len > 0 && self.long_buf[self.long_len - 1] == 0 {
                            self.long_len -= 1;
                        }
                        self.state = St::Extra { rem: (512 - (*got as u64 & 511)) & 511 };
                    }
                }
                St::Pax { ref mut rem, ref mut got } => {
                    let take = core::cmp::min(*rem, (data.len() - i) as u64) as usize;
                    if *got < self.pax_buf.len() {
                        let cp = core::cmp::min(take, self.pax_buf.len() - *got);
                        self.pax_buf[*got..*got + cp].copy_from_slice(&data[i..i + cp]);
                    }
                    *got += take;
                    *rem -= take as u64;
                    i += take;
                    if *rem == 0 {
                        self.pax_len = core::cmp::min(*got, self.pax_buf.len());
                        self.state = St::Extra { rem: (512 - (*got as u64 & 511)) & 511 };
                    }
                }
            }
        }
        Ok(())
    }

    fn finish(&mut self) -> Result<(), ArchiveError> {
        match self.state {
            St::Header | St::Done => Ok(()),
            St::Extra { rem: 0 } | St::Skip { rem: 0 } => Ok(()),
            _ => Err(ArchiveError::Truncated),
        }
    }

    fn handle_header(&mut self) -> Result<(), ArchiveError> {
        let h = &self.blk;
        if h.iter().all(|&b| b == 0) {
            self.state = St::Done;
            return Ok(());
        }
        // Verify the header checksum (unsigned sum preferred; accept old signed
        // sum too as some historic writers emitted it).
        let stored = parse_octal(&h[148..156]).ok_or(ArchiveError::BadData)?;
        let mut sum = 0u32;
        let mut ssum = 0i32;
        for (i, &b) in h.iter().enumerate() {
            let v = if i >= 148 && i < 156 { b' ' } else { b };
            sum += v as u32;
            ssum += (v as i8) as i32;
        }
        if stored != sum as u64 && stored as i64 != ssum as i64 {
            return Err(ArchiveError::BadData);
        }
        let size = parse_size(&h[124..136]).ok_or(ArchiveError::BadData)?;
        let typeflag = h[156];
        let pad = (512 - (size & 511)) & 511;

        if typeflag == b'L' {
            self.state = St::LongName { rem: size, got: 0 };
            return Ok(());
        }
        if typeflag == b'x' || typeflag == b'g' {
            self.pax_len = 0;
            self.state = St::Pax { rem: size, got: 0 };
            return Ok(());
        }

        // Assemble the member path.
        let mut raw = [0u8; 1024];
        let mut rn = 0usize;
        if self.long_len > 0 {
            rn = self.long_len;
            raw[..rn].copy_from_slice(&self.long_buf[..rn]);
            self.long_len = 0;
        } else if self.pax_len > 0 {
            // Parse "len key=value\n" records; pick `path`.
            let pb = &self.pax_buf[..self.pax_len];
            let mut p = 0usize;
            while p < pb.len() {
                let mut q = p;
                while q < pb.len() && pb[q].is_ascii_digit() { q += 1; }
                if q == p || q >= pb.len() || pb[q] != b' ' { break; }
                let mut rec_len = 0usize;
                for &d in &pb[p..q] { rec_len = rec_len.saturating_mul(10).saturating_add((d - b'0') as usize); }
                if rec_len == 0 || p + rec_len > pb.len() { break; }
                let rec = &pb[p..p + rec_len];
                if rec.len() > q - p + 1 {
                    let body = &rec[q - p + 1..];
                    if let Some(eq) = body.iter().position(|&c| c == b'=') {
                        if &body[..eq] == b"path" {
                            let mut v = &body[eq + 1..];
                            if v.last() == Some(&b'\n') { v = &v[..v.len() - 1]; }
                            let cp = core::cmp::min(v.len(), raw.len());
                            raw[..cp].copy_from_slice(&v[..cp]);
                            rn = cp;
                        }
                    }
                }
                p += rec_len;
            }
            self.pax_len = 0;
        }
        if rn == 0 {
            let name = trim_field(&h[0..100]);
            let prefix = trim_field(&h[345..500]);
            if !prefix.is_empty() {
                rn = core::cmp::min(prefix.len(), raw.len());
                raw[..rn].copy_from_slice(prefix);
                if rn < raw.len() { raw[rn] = b'/'; rn += 1; }
                let cp = core::cmp::min(name.len(), raw.len() - rn);
                raw[rn..rn + cp].copy_from_slice(&name[..cp]);
                rn += cp;
            } else {
                rn = core::cmp::min(name.len(), raw.len());
                raw[..rn].copy_from_slice(name);
            }
        }
        let mut norm = [0u8; 1024];
        let is_dir = typeflag == b'5' || raw[..rn].ends_with(b"/");
        let path = sanitize_path(&raw[..rn], &mut norm, is_dir);
        let is_reg = typeflag == b'0' || typeflag == 0 || typeflag == b'7';

        match &mut self.target {
            Target::List(l) => {
                if let Some(n) = path {
                    l.entry(&norm[..n], size, size, is_dir);
                }
                self.entry_count += 1;
                self.state = St::Skip { rem: size + pad };
            }
            Target::Extract(s) => {
                if path.is_none() {
                    s.note("tar: skipped unsafe path");
                    self.state = St::Skip { rem: size + pad };
                    return Ok(());
                }
                let n = path.unwrap();
                if is_dir {
                    let take = match s.begin(&norm[..n], 0, true) {
                        Ok(v) => v,
                        Err(e) => return Err(e),
                    };
                    if take { s.end(true); }
                    self.state = St::Skip { rem: size + pad };
                } else if is_reg {
                    let take = match s.begin(&norm[..n], size, false) {
                        Ok(v) => v,
                        Err(e) => return Err(e),
                    };
                    if size == 0 {
                        if take { s.end(true); }
                        self.state = St::Skip { rem: pad };
                    } else {
                        self.state = St::Data { rem: size, active: take };
                        // handle padding after data via `pending_pad`.
                        self.pending_pad = pad;
                    }
                } else {
                    if typeflag == b'2' || typeflag == b'1' {
                        s.note("tar: skipped link entry");
                    } else {
                        s.note("tar: skipped special entry");
                    }
                    self.state = St::Skip { rem: size + pad };
                }
            }
        }
        Ok(())
    }
}

fn trim_field(mut b: &[u8]) -> &[u8] {
    while let Some(&0) = b.last() { b = &b[..b.len() - 1]; }
    while let Some(&b' ') = b.last() { b = &b[..b.len() - 1]; }
    b
}

fn parse_octal(b: &[u8]) -> Option<u64> {
    let s = trim_field(b);
    if s.is_empty() { return Some(0); }
    let mut v = 0u64;
    let mut any = false;
    for &c in s {
        if c == b' ' || c == 0 { continue; }
        if !(b'0'..=b'7').contains(&c) { return None; }
        any = true;
        v = v.checked_mul(8)?.checked_add((c - b'0') as u64)?;
    }
    Some(if any { v } else { 0 })
}

fn parse_size(b: &[u8]) -> Option<u64> {
    if b[0] & 0x80 != 0 {
        // GNU base-256: first byte's high bit is the marker.
        let mut v = (b[0] & 0x7F) as u64;
        for &c in &b[1..] { v = v.checked_mul(256)?.checked_add(c as u64)?; }
        return Some(v);
    }
    parse_octal(b)
}

struct Feed<'a, 'b> {
    p: &'a mut TarParser<'b>,
}

impl<'a, 'b> Out for Feed<'a, 'b> {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        self.p.feed(data)
    }
}

fn is_gzip(src: &dyn Source) -> bool {
    let mut h = [0u8; 2];
    read_exact_at(src, 0, &mut h) && h == [0x1f, 0x8b]
}

pub fn list(src: &dyn Source, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    let mut p = TarParser::new(Target::List(sink));
    run(src, &mut p)
}

pub fn extract(src: &dyn Source, sink: &mut dyn ExtractSink) -> Result<(), ArchiveError> {
    let mut p = TarParser::new(Target::Extract(sink));
    run(src, &mut p)
}

fn run(src: &dyn Source, p: &mut TarParser) -> Result<(), ArchiveError> {
    if is_gzip(src) {
        let mut f = Feed { p };
        deflate::gunzip_to(src, 0, src.len(), &mut f)?;
    } else {
        let mut buf = [0u8; 8192];
        let mut off = 0u64;
        while off < src.len() {
            let want = core::cmp::min(buf.len() as u64, src.len() - off) as usize;
            if !read_exact_at(src, off, &mut buf[..want]) { return Err(ArchiveError::Truncated); }
            p.feed(&buf[..want])?;
            off += want as u64;
        }
    }
    p.finish()
}
