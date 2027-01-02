//! Streaming RFC 1951 deflate and RFC 1952 gzip decoder.
//!
//! `apps/src/inflate.rs` (used by the browser) decodes one flat slice into
//! another.  Archives need the opposite shape: compressed bytes come from a
//! file through [`Source`] and unpacked bytes go straight to disk, so this
//! module keeps the 32 KiB sliding window and a small bit-reader buffer and
//! emits output in chunks.  It also gives the gzip/tar path a CRC check and
//! the ZIP path an exact unpacked-size check.

use super::{ArchiveError, Out, Source, crc32_update};

pub struct BitReader<'a> {
    src: &'a dyn Source,
    pos: u64,
    end: u64,
    buf: [u8; 1024],
    buf_len: usize,
    buf_pos: usize,
    bitbuf: u32,
    bitcnt: u32,
}

impl<'a> BitReader<'a> {
    pub fn new(src: &'a dyn Source, start: u64, end: u64) -> BitReader<'a> {
        BitReader {
            src, pos: start, end, buf: [0; 1024], buf_len: 0, buf_pos: 0,
            bitbuf: 0, bitcnt: 0,
        }
    }

    fn fill(&mut self) -> bool {
        if self.buf_pos < self.buf_len { return true; }
        if self.pos >= self.end { return false; }
        let want = core::cmp::min(self.buf.len() as u64, self.end - self.pos) as usize;
        let n = self.src.read_at(self.pos, &mut self.buf[..want]);
        if n == 0 { return false; }
        self.pos += n as u64;
        self.buf_pos = 0;
        self.buf_len = n;
        true
    }

    fn source_byte(&mut self) -> Option<u8> {
        if !self.fill() { return None; }
        let b = self.buf[self.buf_pos];
        self.buf_pos += 1;
        Some(b)
    }

    /// Byte access after aligning to a byte boundary: first drain whole bytes
    /// already sitting in the bit buffer, then pull fresh source bytes.
    pub fn raw_byte(&mut self) -> Option<u8> {
        if self.bitcnt >= 8 {
            let b = (self.bitbuf & 0xFF) as u8;
            self.bitbuf >>= 8;
            self.bitcnt -= 8;
            return Some(b);
        }
        self.source_byte()
    }

    pub fn bits(&mut self, n: u32) -> Result<u32, ArchiveError> {
        while self.bitcnt < n {
            let Some(b) = self.source_byte() else { return Err(ArchiveError::Truncated); };
            self.bitbuf |= (b as u32) << self.bitcnt;
            self.bitcnt += 8;
        }
        let v = self.bitbuf & ((1u32 << n) - 1);
        self.bitbuf >>= n;
        self.bitcnt -= n;
        Ok(v)
    }

    /// Discard bits up to the next byte boundary; bytes already pulled into
    /// `bitbuf` remain readable via `raw_byte`.
    pub fn align(&mut self) {
        let drop = self.bitcnt & 7;
        self.bitbuf >>= drop;
        self.bitcnt -= drop;
    }

    /// Absolute source offset of the next whole byte (valid after the bit
    /// buffer has been aligned).
    pub fn abs_pos(&self) -> u64 {
        self.pos - (self.buf_len - self.buf_pos) as u64 - (self.bitcnt / 8) as u64
    }
}

struct Huff {
    count: [u16; 16],
    sym: [u16; 288],
}

impl Huff {
    fn build(lengths: &[u8], out: &mut Huff) -> Result<(), ArchiveError> {
        out.count = [0; 16];
        for &l in lengths {
            if l as usize >= 16 { return Err(ArchiveError::BadData); }
            if l != 0 { out.count[l as usize] += 1; }
        }
        // Check for over-subscribed code.
        let mut left: i32 = 1;
        for len in 1..16 {
            left <<= 1;
            left -= out.count[len] as i32;
            if left < 0 { return Err(ArchiveError::BadData); }
        }
        let mut offs = [0u16; 16];
        let mut sum = 0u16;
        for len in 1..16 {
            offs[len] = sum;
            sum += out.count[len];
        }
        for (sym, &l) in lengths.iter().enumerate() {
            if l != 0 {
                let idx = offs[l as usize] as usize;
                if idx >= out.sym.len() { return Err(ArchiveError::BadData); }
                out.sym[idx] = sym as u16;
                offs[l as usize] += 1;
            }
        }
        Ok(())
    }

    fn decode(&self, br: &mut BitReader) -> Result<u16, ArchiveError> {
        let mut code = 0u32;
        let mut first = 0u32;
        let mut index = 0u32;
        for len in 1..16 {
            code |= br.bits(1)?;
            let count = self.count[len] as u32;
            if code >= first && code - first < count {
                let i = index + (code - first);
                if i as usize >= self.sym.len() { return Err(ArchiveError::BadData); }
                return Ok(self.sym[i as usize]);
            }
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        Err(ArchiveError::BadData)
    }
}

fn fixed_trees(lit: &mut Huff, dist: &mut Huff) -> Result<(), ArchiveError> {
    let mut ll = [0u8; 288];
    for i in 0..144 { ll[i] = 8; }
    for i in 144..256 { ll[i] = 9; }
    for i in 256..280 { ll[i] = 7; }
    for i in 280..288 { ll[i] = 8; }
    Huff::build(&ll, lit)?;
    let dl = [5u8; 32];
    Huff::build(&dl, dist)?;
    Ok(())
}

const LEN_BASE: [u16; 29] = [
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51,
    59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
];
const LEN_EXTRA: [u8; 29] = [
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
];
const DIST_BASE: [u16; 30] = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
    769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
];
const DIST_EXTRA: [u8; 30] = [
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10,
    11, 11, 12, 12, 13, 13,
];

struct Emitter<'a, O: Out + ?Sized> {
    out: &'a mut O,
    buf: [u8; 4096],
    n: usize,
    total: u64,
    wpos: usize,
}

impl<'a, O: Out + ?Sized> Emitter<'a, O> {
    fn push(&mut self, b: u8) -> Result<(), ArchiveError> {
        self.buf[self.n] = b;
        self.n += 1;
        if self.n == self.buf.len() {
            self.out.write(&self.buf)?;
            self.n = 0;
        }
        self.total += 1;
        Ok(())
    }
    fn flush(&mut self) -> Result<(), ArchiveError> {
        if self.n > 0 {
            self.out.write(&self.buf[..self.n])?;
            self.n = 0;
        }
        Ok(())
    }
}

fn inflate_into<O: Out + ?Sized>(
    br: &mut BitReader, out: &mut O, window: &mut [u8; 32768],
) -> Result<u64, ArchiveError> {
    let mut em = Emitter { out, buf: [0; 4096], n: 0, total: 0, wpos: 0 };
    let mut lit = Huff { count: [0; 16], sym: [0; 288] };
    let mut dist = Huff { count: [0; 16], sym: [0; 288] };
    loop {
        let bfinal = br.bits(1)?;
        let btype = br.bits(2)?;
        if btype == 0 {
            br.align();
            let lo = br.raw_byte().ok_or(ArchiveError::Truncated)? as u16;
            let hi = br.raw_byte().ok_or(ArchiveError::Truncated)? as u16;
            let len = lo | (hi << 8);
            let nlo = br.raw_byte().ok_or(ArchiveError::Truncated)? as u16;
            let nhi = br.raw_byte().ok_or(ArchiveError::Truncated)? as u16;
            let nlen = nlo | (nhi << 8);
            if len != !nlen { return Err(ArchiveError::BadData); }
            for _ in 0..len {
                let b = br.raw_byte().ok_or(ArchiveError::Truncated)?;
                window[em.wpos] = b;
                em.wpos = (em.wpos + 1) & 32767;
                em.push(b)?;
            }
        } else if btype == 1 || btype == 2 {
            if btype == 1 {
                fixed_trees(&mut lit, &mut dist)?;
            } else {
                let hlit = br.bits(5)? as usize + 257;
                let hdist = br.bits(5)? as usize + 1;
                let hclen = br.bits(4)? as usize + 4;
                if hlit > 286 || hdist > 30 { return Err(ArchiveError::BadData); }
                const ORDER: [usize; 19] = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];
                let mut cl = [0u8; 19];
                for i in 0..hclen { cl[ORDER[i]] = br.bits(3)? as u8; }
                let mut clh = Huff { count: [0; 16], sym: [0; 288] };
                Huff::build(&cl, &mut clh)?;
                let mut lens = [0u8; 320];
                let total = hlit + hdist;
                let mut i = 0usize;
                while i < total {
                    let s = clh.decode(br)?;
                    if s < 16 {
                        lens[i] = s as u8;
                        i += 1;
                    } else {
                        let (prev, rep) = match s {
                            16 => {
                                if i == 0 { return Err(ArchiveError::BadData); }
                                let n = br.bits(2)? as usize + 3;
                                (lens[i - 1], n)
                            }
                            17 => (0u8, br.bits(3)? as usize + 3),
                            18 => (0u8, br.bits(7)? as usize + 11),
                            _ => return Err(ArchiveError::BadData),
                        };
                        if i + rep > total { return Err(ArchiveError::BadData); }
                        for _ in 0..rep { lens[i] = prev; i += 1; }
                    }
                }
                Huff::build(&lens[..hlit], &mut lit)?;
                // A single zero-length distance tree is legal for literals-only
                // blocks; every real match then fails at decode.
                Huff::build(&lens[hlit..hlit + hdist], &mut dist)?;
            }
            loop {
                let sym = lit.decode(br)?;
                if sym < 256 {
                    let b = sym as u8;
                    window[em.wpos] = b;
                    em.wpos = (em.wpos + 1) & 32767;
                    em.push(b)?;
                } else if sym == 256 {
                    break;
                } else {
                    let li = (sym - 257) as usize;
                    if li >= 29 { return Err(ArchiveError::BadData); }
                    let len = LEN_BASE[li] as usize
                        + br.bits(LEN_EXTRA[li] as u32)? as usize;
                    let ds = dist.decode(br)? as usize;
                    if ds >= 30 { return Err(ArchiveError::BadData); }
                    let d = DIST_BASE[ds] as usize
                        + br.bits(DIST_EXTRA[ds] as u32)? as usize;
                    if d > 32768 || d as u64 > em.total {
                        return Err(ArchiveError::BadData);
                    }
                    for _ in 0..len {
                        let src = (em.wpos + 32768 - d) & 32767;
                        let b = window[src];
                        window[em.wpos] = b;
                        em.wpos = (em.wpos + 1) & 32767;
                        em.push(b)?;
                    }
                }
            }
        } else {
            return Err(ArchiveError::BadData);
        }
        if bfinal != 0 { break; }
    }
    em.flush()?;
    Ok(em.total)
}

/// Inflate a raw deflate stream from `src[start..end]`.
pub fn inflate_raw_to<O: Out + ?Sized>(
    src: &dyn Source, start: u64, end: u64, out: &mut O,
) -> Result<u64, ArchiveError> {
    let mut br = BitReader::new(src, start, end);
    let mut win = [0u8; 32768];
    inflate_into(&mut br, out, &mut win)
}

fn gz_header(br: &mut BitReader, first: Option<u8>) -> Result<(), ArchiveError> {
    let b0 = match first { Some(b) => b, None => br.raw_byte().ok_or(ArchiveError::Truncated)? };
    let b1 = br.raw_byte().ok_or(ArchiveError::Truncated)?;
    if b0 != 0x1f || b1 != 0x8b { return Err(ArchiveError::BadFormat); }
    let cm = br.raw_byte().ok_or(ArchiveError::Truncated)?;
    if cm != 8 { return Err(ArchiveError::Unsupported); }
    let flg = br.raw_byte().ok_or(ArchiveError::Truncated)?;
    if flg & 0xE0 != 0 { return Err(ArchiveError::BadData); }
    for _ in 0..4 { br.raw_byte().ok_or(ArchiveError::Truncated)?; }
    br.raw_byte().ok_or(ArchiveError::Truncated)?; // XFL
    br.raw_byte().ok_or(ArchiveError::Truncated)?; // OS
    if flg & 0x04 != 0 {
        let lo = br.raw_byte().ok_or(ArchiveError::Truncated)? as u16;
        let hi = br.raw_byte().ok_or(ArchiveError::Truncated)? as u16;
        let n = lo | (hi << 8);
        for _ in 0..n { br.raw_byte().ok_or(ArchiveError::Truncated)?; }
    }
    if flg & 0x08 != 0 {
        loop {
            let b = br.raw_byte().ok_or(ArchiveError::Truncated)?;
            if b == 0 { break; }
        }
    }
    if flg & 0x10 != 0 {
        loop {
            let b = br.raw_byte().ok_or(ArchiveError::Truncated)?;
            if b == 0 { break; }
        }
    }
    if flg & 0x02 != 0 {
        // FHCRC covers the header bytes; consume the two-byte check.  Members
        // written by gzip/busybox set only FNAME/FEXTRA/FCOMMENT in practice.
        br.raw_byte().ok_or(ArchiveError::Truncated)?;
        br.raw_byte().ok_or(ArchiveError::Truncated)?;
    }
    Ok(())
}

/// Decode one or more concatenated gzip members into `out`; returns the
/// number of unpacked bytes after verifying CRC32 and ISIZE for each member.
pub fn gunzip_to<O: Out + ?Sized>(
    src: &dyn Source, start: u64, end: u64, out: &mut O,
) -> Result<u64, ArchiveError> {
    let mut pos = start;
    let mut total = 0u64;
    let mut first_member = true;
    while pos < end {
        // Check that this looks like a gzip member header; trailing garbage is
        // rejected rather than silently ignored.
        let mut hdr = [0u8; 2];
        if !super::read_exact_at(src, pos, &mut hdr) || hdr != [0x1f, 0x8b] {
            if first_member { return Err(ArchiveError::BadFormat); }
            return Err(ArchiveError::BadData);
        }
        let mut br = BitReader::new(src, pos, end);
        gz_header(&mut br, None)?;
        let mut win = [0u8; 32768];
        // Count bytes and CRC as they pass to the real sink.
        let mut meter = GzMeter { out, crc: 0, size: 0 };
        inflate_into(&mut br, &mut meter, &mut win)?;
        let crc = meter.crc;
        let size = meter.size;
        br.align();
        let mut tr = [0u8; 8];
        for b in tr.iter_mut() {
            *b = br.raw_byte().ok_or(ArchiveError::Truncated)?;
        }
        if u32::from_le_bytes([tr[0], tr[1], tr[2], tr[3]]) != crc {
            return Err(ArchiveError::BadData);
        }
        if u32::from_le_bytes([tr[4], tr[5], tr[6], tr[7]]) != (size & 0xFFFF_FFFF) as u32 {
            return Err(ArchiveError::BadData);
        }
        total = total.wrapping_add(size);
        // Compute how many source bytes the member occupied: the bit reader
        // may have buffered bytes past the trailer, so track logical consumed
        // position.  Easiest: a fresh source position is the count of raw bytes
        // taken from the bit reader buffer; expose via `consumed_pos` below.
        pos = br.abs_pos();
        first_member = false;
    }
    Ok(total)
}

struct GzMeter<'a, O: Out + ?Sized> {
    out: &'a mut O,
    crc: u32,
    size: u64,
}

impl<'a, O: Out + ?Sized> Out for GzMeter<'a, O> {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        self.crc = crc32_update(self.crc, data);
        self.size += data.len() as u64;
        self.out.write(data)
    }
}
