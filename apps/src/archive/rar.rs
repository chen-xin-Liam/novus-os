//! RAR archive reader (RAR 4.x and RAR 5.x).
//!
//! RAR5 unpacking uses the caller's dictionary slice as its circular window;
//! compressed blocks are read straight through an MSB-first bit reader, so a
//! block never has to fit in RAM.  RAR4 is handled at the bottom of the file
//! with the older three-tree Huffman/LZSS format.  Stored entries, solid
//! streams, CRC32 checks and multi-file archives are supported; encrypted
//! archives report `Encrypted`, unsupported filters report `Unsupported`.

use super::{
    ArchiveError, ExtractSink, ListSink, MeterOut, Source, copy_range, crc32_update,
    read_exact_at, rd32le, sanitize_path,
};

const ERR: ArchiveError = ArchiveError::BadData;

fn is_rar5(src: &dyn Source) -> bool {
    let mut h = [0u8; 8];
    read_exact_at(src, 0, &mut h) && &h[..8] == b"Rar!\x1a\x07\x01\x00"
}

fn is_rar4(src: &dyn Source) -> bool {
    let mut h = [0u8; 7];
    read_exact_at(src, 0, &mut h) && &h[..7] == b"Rar!\x1a\x07\x00"
}

// ---------------------------------------------------------------------------
// Shared little helpers

struct Cur<'a> {
    src: &'a dyn Source,
    pos: u64,
    end: u64,
}

impl<'a> Cur<'a> {
    fn new(src: &'a dyn Source, pos: u64, end: u64) -> Cur<'a> {
        Cur { src, pos, end }
    }
    fn byte(&mut self) -> Result<u8, ArchiveError> {
        if self.pos >= self.end { return Err(ArchiveError::Truncated); }
        let mut b = [0u8; 1];
        if self.src.read_at(self.pos, &mut b) != 1 { return Err(ArchiveError::Truncated); }
        self.pos += 1;
        Ok(b[0])
    }
    fn u32le(&mut self) -> Result<u32, ArchiveError> {
        let mut a = [0u8; 4];
        self.take(&mut a)?;
        Ok(rd32le(&a, 0))
    }
    fn var(&mut self) -> Result<u64, ArchiveError> {
        let mut mult = 1u64;
        let mut val = 0u64;
        for _ in 0..10 {
            let b = self.byte()?;
            val = val.checked_add(((b & 0x7F) as u64).checked_mul(mult).ok_or(ERR)?).ok_or(ERR)?;
            if b & 0x80 == 0 { return Ok(val); }
            mult = mult.checked_mul(128).ok_or(ERR)?;
        }
        Err(ERR)
    }
    fn skip(&mut self, n: u64) -> Result<(), ArchiveError> {
        if n > self.end.saturating_sub(self.pos) { return Err(ArchiveError::Truncated); }
        self.pos += n;
        Ok(())
    }
    fn take(&mut self, buf: &mut [u8]) -> Result<(), ArchiveError> {
        if buf.len() as u64 > self.end.saturating_sub(self.pos) { return Err(ArchiveError::Truncated); }
        if !read_exact_at(self.src, self.pos, buf) { return Err(ArchiveError::Truncated); }
        self.pos += buf.len() as u64;
        Ok(())
    }
}

fn var_at(src: &dyn Source, pos: u64, end: u64) -> Result<(u64, u64), ArchiveError> {
    let mut c = Cur::new(src, pos, end);
    let start = c.pos;
    let v = c.var()?;
    Ok((v, c.pos - start))
}

fn crc_region(src: &dyn Source, start: u64, len: u64) -> Result<u32, ArchiveError> {
    let mut crc = 0u32;
    let mut tmp = [0u8; 4096];
    let mut off = 0u64;
    while off < len {
        let want = core::cmp::min(tmp.len() as u64, len - off) as usize;
        if !read_exact_at(src, start + off, &mut tmp[..want]) {
            return Err(ArchiveError::Truncated);
        }
        crc = crc32_update(crc, &tmp[..want]);
        off += want as u64;
    }
    Ok(crc)
}

// ---------------------------------------------------------------------------
// RAR5 headers

#[derive(Clone, Copy)]
struct R5File {
    name: [u8; 512],
    name_len: usize,
    is_dir: bool,
    unpacked: u64,
    crc_flag: bool,
    crc: u32,
    method: u8,
    window_size: u64,
    encrypted: bool,
    redir: bool,
}

impl R5File {
    fn empty() -> R5File {
        R5File {
            name: [0; 512], name_len: 0, is_dir: false, unpacked: 0,
            crc_flag: false, crc: 0, method: 0, window_size: 0,
            encrypted: false, redir: false,
        }
    }
}

struct R5Block {
    id: u64,
    main_solid: bool,
    main_volume: bool,
    file: R5File,
    data_size: u64,
    data_start: u64,
    next: u64,
    endarc: bool,
}

impl R5Block {
    fn empty() -> R5Block {
        R5Block {
            id: 0, main_solid: false, main_volume: false, file: R5File::empty(),
            data_size: 0, data_start: 0, next: 0, endarc: false,
        }
    }
}

fn r5_block(src: &dyn Source, pos: u64, out: &mut R5Block) -> Result<bool, ArchiveError> {
    *out = R5Block::empty();
    let len = src.len();
    if pos >= len { return Ok(false); }
    if len - pos < 4 { return Err(ArchiveError::Truncated); }
    let mut b4 = [0u8; 4];
    if !read_exact_at(src, pos, &mut b4) { return Err(ArchiveError::Truncated); }
    let want_crc = rd32le(&b4, 0);
    let hs = pos + 4;
    let (raw_size, hs_len) = var_at(src, hs, len)?;
    if raw_size == 0 || raw_size > 2 * 1024 * 1024 { return Err(ERR); }
    let hdr_total = raw_size.checked_add(hs_len).ok_or(ERR)?;
    let hdr_end = hs.checked_add(hdr_total).ok_or(ERR)?;
    if hdr_end > len { return Err(ArchiveError::Truncated); }
    if crc_region(src, hs, hdr_total)? != want_crc { return Err(ERR); }
    let mut c = Cur::new(src, hs + hs_len, hdr_end);
    let id = c.var()?;
    out.id = id;
    let flags = c.var()?;
    let extra_size = if flags & 0x01 != 0 { c.var()? } else { 0 };
    let data_size = if flags & 0x02 != 0 { c.var()? } else { 0 };
    out.data_size = data_size;
    out.data_start = hdr_end;
    out.next = hdr_end.checked_add(data_size).ok_or(ERR)?;
    match id {
        1 => {
            let af = c.var()?;
            out.main_volume = af & 0x01 != 0;
            out.main_solid = af & 0x04 != 0;
            if af & 0x02 != 0 { let _ = c.var()?; }
            // extra locator block, if any
            if extra_size > 0 {
                let _ = c.skip(extra_size);
            }
            c.pos = hdr_end;
        }
        2 => {
            let file_flags = c.var()?;
            let unpacked = c.var()?;
            if file_flags & 0x08 != 0 { return Err(ArchiveError::Unsupported); }
            let mut f = R5File::empty();
            f.unpacked = unpacked;
            f.is_dir = file_flags & 0x01 != 0;
            f.crc_flag = file_flags & 0x04 != 0;
            let _attr = c.var()?;
            if file_flags & 0x02 != 0 { let _mtime = c.u32le()?; }
            if file_flags & 0x04 != 0 { f.crc = c.u32le()?; }
            let ci = c.var()?;
            f.method = ((ci >> 7) & 0x7) as u8;
            f.window_size = if f.is_dir {
                0
            } else {
                0x20000u64 << ((ci >> 10) & 15)
            };
            let _host = c.var()?;
            let nsz = c.var()? as usize;
            if nsz == 0 || nsz > f.name.len() { return Err(ArchiveError::BadData); }
            c.take(&mut f.name[..nsz])?;
            f.name_len = nsz;
            if extra_size > 0 {
                let eend = c.pos.checked_add(extra_size).ok_or(ERR)?;
                if eend > hdr_end { return Err(ERR); }
                let mut ec = Cur::new(src, c.pos, eend);
                while ec.pos < eend {
                    let fs = ec.var()?;
                    if fs == 0 { return Err(ERR); }
                    let id_start = ec.pos;
                    let fid = ec.var()?;
                    let id_len = ec.pos - id_start;
                    if fs < id_len { return Err(ERR); }
                    let body = fs - id_len;
                    if fid == 0x01 { f.encrypted = true; }
                    if fid == 0x05 { f.redir = true; }
                    if body > eend.saturating_sub(ec.pos) { return Err(ERR); }
                    ec.skip(body)?;
                }
                c.pos = eend;
            }
            if f.method > 5 { return Err(ArchiveError::Unsupported); }
            if !f.is_dir && f.method != 0 && f.window_size == 0 {
                return Err(ArchiveError::Unsupported);
            }
            out.file = f;
            c.pos = hdr_end;
        }
        3 => {
            // Service header: skip its data area in the caller.
            c.pos = hdr_end;
        }
        4 => {
            return Err(ArchiveError::Encrypted);
        }
        5 => {
            out.endarc = true;
            c.pos = hdr_end;
        }
        _ => { c.pos = hdr_end; }
    }
    let _ = &mut c;
    Ok(true)
}

// ---------------------------------------------------------------------------
// RAR5 MSB-first bit stream over a source window

struct BitSrc<'a> {
    src: &'a dyn Source,
    pos: u64,
    end: u64,
    start: u64,
    cur: u8,
    left: u32,
    bits_read: u64,
}

impl<'a> BitSrc<'a> {
    fn new(src: &'a dyn Source, start: u64, end: u64) -> BitSrc<'a> {
        BitSrc { src, pos: start, end, start, cur: 0, left: 0, bits_read: 0 }
    }
    fn bit(&mut self) -> Result<u32, ArchiveError> {
        if self.left == 0 {
            if self.pos >= self.end { return Err(ArchiveError::Truncated); }
            let mut b = [0u8; 1];
            if self.src.read_at(self.pos, &mut b) != 1 { return Err(ArchiveError::Truncated); }
            self.pos += 1;
            self.cur = b[0];
            self.left = 8;
        }
        self.left -= 1;
        self.bits_read += 1;
        Ok(((self.cur >> self.left) & 1) as u32)
    }
    fn read_bits(&mut self, n: u32) -> Result<u32, ArchiveError> {
        let mut v = 0u32;
        for _ in 0..n { v = (v << 1) | self.bit()?; }
        Ok(v)
    }
    fn byte_addr(&self) -> u64 { self.bits_read >> 3 }
    fn bit_addr(&self) -> u32 { (self.bits_read & 7) as u32 }
    fn skip(&mut self, n: u32) -> Result<(), ArchiveError> {
        for _ in 0..n { let _ = self.bit()?; }
        Ok(())
    }
    fn align_byte(&mut self) -> Result<(), ArchiveError> {
        while self.bits_read & 7 != 0 {
            let _ = self.bit()?;
        }
        Ok(())
    }
    /// Bit position relative to the start of the current block data byte 0.
    fn rel_bits(&mut self) {
        // `bits_read` already starts at 0 for each block reader.
    }
}

#[derive(Clone, Copy)]
struct Huff5 {
    count: [u16; 16],
    first: [u16; 16],
    offs: [u16; 16],
    sym: [u16; 312],
    valid: bool,
}

impl Huff5 {
    fn empty() -> Huff5 {
        Huff5 { count: [0; 16], first: [0; 16], offs: [0; 16], sym: [0; 312], valid: false }
    }
    fn build(&mut self, lengths: &[u8]) -> Result<(), ArchiveError> {
        self.count = [0; 16];
        self.first = [0; 16];
        self.offs = [0; 16];
        self.sym = [0; 312];
        for &l in lengths {
            if l >= 16 { return Err(ERR); }
            if l != 0 { self.count[l as usize] += 1; }
        }
        let mut left: i32 = 1;
        for len in 1..16 {
            left <<= 1;
            left -= self.count[len] as i32;
            if left < 0 { return Err(ERR); }
        }
        let mut code = 0u32;
        for len in 1..16 {
            self.first[len] = code as u16;
            code = (code + self.count[len] as u32) << 1;
        }
        let mut off = 0u16;
        for len in 1..16 {
            self.offs[len] = off;
            off += self.count[len];
        }
        let mut next = self.offs;
        for (sym, &l) in lengths.iter().enumerate() {
            if l != 0 && (sym as usize) < self.sym.len() {
                let idx = next[l as usize] as usize;
                if idx >= self.sym.len() { return Err(ERR); }
                self.sym[idx] = sym as u16;
                next[l as usize] += 1;
            }
        }
        self.valid = true;
        Ok(())
    }
    fn decode(&self, br: &mut BitSrc) -> Result<u16, ArchiveError> {
        if !self.valid { return Err(ERR); }
        let mut code = 0u32;
        for len in 1..16 {
            code = (code << 1) | br.bit()?;
            let cnt = self.count[len] as u32;
            if cnt > 0 && code >= self.first[len] as u32
                && code - (self.first[len] as u32) < cnt
            {
                let idx = self.offs[len] as usize + (code - self.first[len] as u32) as usize;
                if idx >= self.sym.len() { return Err(ERR); }
                return Ok(self.sym[idx]);
            }
        }
        Err(ERR)
    }
}

struct R5Tables {
    ld: Huff5,
    dd: Huff5,
    ldd: Huff5,
    rd: Huff5,
}

impl R5Tables {
    fn empty() -> R5Tables {
        R5Tables { ld: Huff5::empty(), dd: Huff5::empty(), ldd: Huff5::empty(), rd: Huff5::empty() }
    }
}

fn r5_parse_tables(br: &mut BitSrc, t: &mut R5Tables) -> Result<(), ArchiveError> {
    let mut bl = [0u8; 20];
    let mut w = 0usize;
    while w < 20 {
        let v = br.read_bits(4)? as u8;
        if v == 15 {
            let v2 = br.read_bits(4)? as u8;
            if v2 == 0 {
                bl[w] = 15;
                w += 1;
            } else {
                let n = v2 as usize + 2;
                let mut k = 0;
                while k < n && w < 20 { bl[w] = 0; w += 1; k += 1; }
            }
        } else {
            bl[w] = v;
            w += 1;
        }
    }
    let mut bd = Huff5::empty();
    bd.build(&bl)?;
    let mut table = [0u8; 430];
    let mut i = 0usize;
    while i < 430 {
        let num = bd.decode(br)? as u32;
        if num < 16 {
            table[i] = num as u8;
            i += 1;
        } else if num < 20 {
            // 16: repeat previous 3 bits (+3), 17: repeat previous 7 bits
            // (+11), 18: zeros 3 bits (+3), 19: zeros 7 bits (+11).
            let n = if num == 16 || num == 18 {
                br.read_bits(3)? + 3
            } else {
                br.read_bits(7)? + 11
            };
            if num == 16 || num == 17 {
                if i == 0 { return Err(ERR); }
                let prev = table[i - 1];
                let mut k = 0;
                while k < n && i < 430 { table[i] = prev; i += 1; k += 1; }
            } else {
                let mut k = 0;
                while k < n && i < 430 { table[i] = 0; i += 1; k += 1; }
            }
        } else {
            return Err(ERR);
        }
    }
    t.ld.build(&table[0..306])?;
    t.dd.build(&table[306..370])?;
    t.ldd.build(&table[370..386])?;
    t.rd.build(&table[386..430])?;
    Ok(())
}

// ---------------------------------------------------------------------------
// RAR5 unpacking

struct R5Out<'o> {
    sink: &'o mut dyn ExtractSink,
    take: bool,
    crc: u32,
    crc_flag: bool,
    obuf: [u8; 8192],
    on: usize,
    file_size: u64,
}

impl<'o> R5Out<'o> {
    fn push(&mut self, b: u8) -> Result<(), ArchiveError> {
        self.crc = crc32_update(self.crc, &[b]);
        self.file_size += 1;
        if self.take {
            self.obuf[self.on] = b;
            self.on += 1;
            if self.on == self.obuf.len() { self.flush()?; }
        }
        Ok(())
    }
    fn flush(&mut self) -> Result<(), ArchiveError> {
        if self.take && self.on > 0 {
            if let Err(e) = self.sink.data(&self.obuf[..self.on]) {
                self.on = 0;
                return Err(e);
            }
        }
        self.on = 0;
        Ok(())
    }
}

#[derive(Clone, Copy)]
struct R5Filter {
    start: u64,
    len: u64,
    kind: u8,
    channels: u8,
}

const R5_MAX_FILTERS: usize = 16;

// The actual decoder keeps the source separately so BitSrc borrows it.
struct R5Dec<'d, 'o, 's> {
    win: &'d mut [u8],
    mask: u64,
    out: R5Out<'o>,
    tables: R5Tables,
    dist_cache: [u32; 4],
    last_len: u32,
    solid: bool,
    solid_offset: u64,
    write_ptr: u64,
    unpacked_size: u64,
    window_size: u64,
    filters: [R5Filter; R5_MAX_FILTERS],
    nfilters: usize,
    src: &'s dyn Source,
}

impl<'d, 'o, 's> R5Dec<'d, 'o, 's> {
    #[inline]
    fn win_at(&self, idx: u64) -> u8 {
        self.win[((self.solid_offset + idx) & self.mask) as usize]
    }
    fn raw_le32(&self, idx: u64) -> u32 {
        (self.win_at(idx) as u32)
            | ((self.win_at(idx + 1) as u32) << 8)
            | ((self.win_at(idx + 2) as u32) << 16)
            | ((self.win_at(idx + 3) as u32) << 24)
    }
    fn apply_front_filter(&mut self) -> Result<(), ArchiveError> {
        let f = self.filters[0];
        let len = f.len;
        match f.kind {
            0 => {
                // Delta: bytes are grouped by channel; each channel is a
                // running byte-wise difference.
                let c = f.channels as u64;
                if c == 0 || c > 32 { return Err(ERR); }
                let q = len / c;
                let r = len % c;
                let mut prefix = [0u64; 32];
                let mut acc = 0u64;
                for j in 0..c as usize {
                    prefix[j] = acc;
                    acc += q + if (j as u64) < r { 1 } else { 0 };
                }
                let mut prev = [0u8; 32];
                for dest in 0..len {
                    let ch = (dest % c) as usize;
                    let t = dest / c;
                    let src = prefix[ch] + t;
                    let b = self.win_at(f.start + src);
                    prev[ch] = prev[ch].wrapping_sub(b);
                    let v = prev[ch];
                    self.out.push(v)?;
                }
            }
            1 | 2 => {
                // x86 E8 (call) / E8E9 (call+jmp) address conversion.
                const FILE_SIZE: u32 = 0x1000000;
                let extended = f.kind == 2;
                let mut i = 0u64;
                while len >= 4 && i < len - 4 {
                    let b = self.win_at(f.start + i);
                    i += 1;
                    if b == 0xE8 || (extended && b == 0xE9) {
                        let offset = ((i + f.start) % FILE_SIZE as u64) as u32;
                        let addr = self.raw_le32(f.start + i - 1 + 1);
                        let mut out_addr = addr;
                        if addr & 0x8000_0000 != 0 {
                            if addr.wrapping_add(offset) & 0x8000_0000 == 0 {
                                out_addr = addr.wrapping_add(FILE_SIZE);
                            }
                        } else if addr.wrapping_sub(FILE_SIZE) & 0x8000_0000 != 0 {
                            out_addr = addr.wrapping_sub(offset);
                        }
                        self.out.push(b)?;
                        for k in 0..4 {
                            self.out.push((out_addr >> (8 * k)) as u8)?;
                        }
                        i += 4;
                    } else {
                        self.out.push(b)?;
                    }
                }
                while i < len {
                    let b = self.win_at(f.start + i);
                    self.out.push(b)?;
                    i += 1;
                }
            }
            3 => {
                // ARM BL instructions (little-endian, 0xEB in top byte).
                let mut i = 0u64;
                while i + 4 <= len {
                    let mut w = self.raw_le32(f.start + i);
                    if (w >> 24) == 0xEB {
                        let off = (w & 0x00FF_FFFF)
                            .wrapping_sub(((i + f.start) / 4) as u32);
                        w = (off & 0x00FF_FFFF) | 0xEB00_0000;
                    }
                    for k in 0..4 { self.out.push((w >> (8 * k)) as u8)?; }
                    i += 4;
                }
                while i < len {
                    let b = self.win_at(f.start + i);
                    self.out.push(b)?;
                    i += 1;
                }
            }
            _ => return Err(ArchiveError::Unsupported),
        }
        Ok(())
    }

    #[inline]
    fn put(&mut self, b: u8) -> Result<(), ArchiveError> {
        if self.write_ptr >= self.unpacked_size { return Err(ERR); }
        let pos = self.write_ptr;
        let idx = ((self.solid_offset + pos) & self.mask) as usize;
        self.win[idx] = b;
        self.write_ptr += 1;
        if self.nfilters > 0 {
            let f = self.filters[0];
            if pos < f.start {
                self.out.push(b)?;
            } else if pos < f.start + f.len {
                if self.write_ptr == f.start + f.len {
                    self.apply_front_filter()?;
                    for i in 1..self.nfilters {
                        self.filters[i - 1] = self.filters[i];
                    }
                    self.nfilters -= 1;
                }
            } else {
                return Err(ERR);
            }
        } else {
            self.out.push(b)?;
        }
        Ok(())
    }
    fn copy_match(&mut self, len: u32, dist: u32) -> Result<(), ArchiveError> {
        if len as u64 > self.unpacked_size - self.write_ptr { return Err(ERR); }
        if dist == 0 || dist as u64 > self.solid_offset + self.write_ptr {
            return Err(ERR);
        }
        for _ in 0..len {
            let rp = (self.solid_offset + self.write_ptr - dist as u64) & self.mask;
            let b = self.win[rp as usize];
            self.put(b)?;
        }
        Ok(())
    }
    fn decode_length(&mut self, br: &mut BitSrc, code: u32) -> Result<u32, ArchiveError> {
        let (lbits, mut len) = if code < 8 {
            (0u32, 2 + code)
        } else {
            let lb = code / 4 - 1;
            (lb, 2 + ((4 | (code & 3)) << lb))
        };
        if lbits > 0 { len += br.read_bits(lbits)?; }
        Ok(len)
    }
    fn decode_block(
        &mut self, block_start: u64, block_size: u64, flags: u8,
    ) -> Result<(), ArchiveError> {
        if block_size == 0 { return Err(ERR); }
        let bit_size = 1 + (flags & 7) as u64;
        let table_present = flags & 0x80 != 0;
        let last_bit_limit = block_size * 8 - (8 - bit_size);
        let _ = last_bit_limit;
        let mut br = BitSrc::new(self.src, block_start, block_start + block_size);
        if table_present {
            r5_parse_tables(&mut br, &mut self.tables)?;
        }
        if !self.tables.ld.valid { return Err(ERR); }
        loop {
            // libarchive stops when in_addr > size-1, or in_addr == size-1
            // with bit_addr >= bit_size.
            let ia = br.byte_addr();
            let ba = br.bit_addr();
            if ia > block_size - 1 || (ia == block_size - 1 && ba as u64 >= bit_size) {
                break;
            }
            if self.write_ptr >= self.unpacked_size {
                break;
            }
            let num = self.tables.ld.decode(&mut br)? as u32;
            if num < 256 {
                self.put(num as u8)?;
            } else if num == 256 {
                // Filter declaration (applied to the output block once its
                // last byte has been unpacked).
                let start_off = r5_filter_data(&mut br)?;
                let block_len = r5_filter_data(&mut br)?;
                let kind = br.read_bits(3)? as u8;
                let channels = if kind == 0 {
                    br.read_bits(5)? as u8 + 1
                } else {
                    1
                };
                let start = self.write_ptr.checked_add(start_off).ok_or(ERR)?;
                if block_len < 4 || block_len > 0x40_0000 {
                    return Err(ERR);
                }
                if self.window_size > 0 && block_len > self.window_size >> 1 {
                    return Err(ERR);
                }
                let end = start.checked_add(block_len).ok_or(ERR)?;
                if end > self.unpacked_size { return Err(ERR); }
                if kind > 3 { return Err(ArchiveError::Unsupported); }
                if self.nfilters > 0 {
                    let last = self.filters[self.nfilters - 1];
                    if start < last.start + last.len { return Err(ERR); }
                }
                if self.nfilters >= R5_MAX_FILTERS {
                    return Err(ArchiveError::Unsupported);
                }
                self.filters[self.nfilters] = R5Filter {
                    start, len: block_len, kind, channels,
                };
                self.nfilters += 1;
            } else if num == 257 {
                if self.last_len != 0 {
                    let dist = self.dist_cache[0];
                    let len = self.last_len;
                    self.copy_match(len, dist)?;
                }
            } else if num < 262 {
                let idx = (num - 258) as usize;
                let dist = self.dist_cache[idx];
                let mut k = idx;
                while k > 0 { self.dist_cache[k] = self.dist_cache[k - 1]; k -= 1; }
                self.dist_cache[0] = dist;
                let slot = self.tables.rd.decode(&mut br)? as u32;
                let len = self.decode_length(&mut br, slot)?;
                self.last_len = len;
                self.copy_match(len, dist)?;
            } else {
                let mut len = self.decode_length(&mut br, num - 262)?;
                let dist_slot = self.tables.dd.decode(&mut br)? as u32;
                let mut dist = 1u32;
                let dbits;
                if dist_slot < 4 {
                    dbits = 0;
                    dist += dist_slot;
                } else {
                    dbits = dist_slot / 2 - 1;
                    dist = dist.wrapping_add((2 | (dist_slot & 1)) << dbits);
                }
                if dbits > 0 {
                    if dbits >= 4 {
                        if dbits > 4 {
                            let add = br.read_bits(dbits - 4)?;
                            dist = dist.checked_add(add << 4).ok_or(ERR)?;
                        }
                        let low = self.tables.ldd.decode(&mut br)? as u32;
                        dist = dist.checked_add(low).ok_or(ERR)?;
                    } else {
                        dist = dist.checked_add(br.read_bits(dbits)?).ok_or(ERR)?;
                    }
                }
                if dist > 0x100 {
                    len += 1;
                    if dist > 0x2000 {
                        len += 1;
                        if dist > 0x40000 { len += 1; }
                    }
                }
                let d = dist;
                self.dist_cache[3] = self.dist_cache[2];
                self.dist_cache[2] = self.dist_cache[1];
                self.dist_cache[1] = self.dist_cache[0];
                self.dist_cache[0] = d;
                self.last_len = len;
                self.copy_match(len, d)?;
            }
        }
        Ok(())
    }
}

fn r5_filter_data(br: &mut BitSrc) -> Result<u64, ArchiveError> {
    let bytes = br.read_bits(2)? as u32 + 1;
    let mut v = 0u64;
    for i in 0..bytes {
        v |= (br.read_bits(8)? as u64) << (i * 8);
    }
    Ok(v)
}

fn win_ring_len(dict_len: usize) -> usize {
    let mut r = 1usize;
    while r * 2 <= dict_len { r *= 2; }
    r
}

fn rar5_list(src: &dyn Source, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    let mut pos = 8u64;
    let mut main_solid = false;
    let mut main_volume = false;
    let mut blk = R5Block::empty();
    let mut norm = [0u8; 1024];
    while r5_block(src, pos, &mut blk)? {
        match blk.id {
            1 => { main_solid = blk.main_solid; main_volume = blk.main_volume; }
            2 => {
                let f = &blk.file;
                if let Some(n) = sanitize_path(&f.name[..f.name_len], &mut norm, f.is_dir) {
                    sink.entry(&norm[..n], f.unpacked, blk.data_size, f.is_dir);
                }
            }
            _ => {}
        }
        let _ = (main_solid, main_volume);
        if blk.endarc { break; }
        if blk.next <= pos { return Err(ERR); }
        pos = blk.next;
    }
    Ok(())
}

struct Rar5Extract<'d, 's> {
    src: &'s dyn Source,
    dict: &'d mut [u8],
    sink: &'s mut dyn ExtractSink,
    solid: bool,
    solid_offset: u64,
    tables: R5Tables,
    dist_cache: [u32; 4],
    last_len: u32,
    norm: [u8; 1024],
}

impl<'d, 's> Rar5Extract<'d, 's> {
    fn run(&mut self) -> Result<(), ArchiveError> {
        let mut pos = 8u64;
        let mut blk = R5Block::empty();
        while r5_block(self.src, pos, &mut blk)? {
            match blk.id {
                1 => {
                    if blk.main_volume { return Err(ArchiveError::Unsupported); }
                    self.solid = blk.main_solid;
                    self.solid_offset = 0;
                    self.tables = R5Tables::empty();
                    self.dist_cache = [0; 4];
                    self.last_len = 0;
                }
                2 => {
                    let f = blk.file;
                    if f.encrypted { return Err(ArchiveError::Encrypted); }
                    if let Some(n) = sanitize_path(&f.name[..f.name_len], &mut self.norm, f.is_dir) {
                        let path_len = n;
                        // Copy path out of self.norm while mutably borrowing self
                        // for extraction is awkward; use a local array.
                        let mut path = [0u8; 1024];
                        path[..path_len].copy_from_slice(&self.norm[..path_len]);
                        if f.is_dir {
                            let take = self.sink.begin(&path[..path_len], 0, true)?;
                            if take { self.sink.end(true); }
                        } else if f.redir {
                            self.sink.note("rar: skipped link entry");
                        } else {
                            self.extract_file(&blk, &f, &path[..path_len])?;
                        }
                    } else {
                        self.sink.note("rar: skipped unsafe path");
                    }
                }
                _ => {}
            }
            if blk.endarc { break; }
            if blk.next <= pos { return Err(ERR); }
            pos = blk.next;
        }
        Ok(())
    }

    fn extract_file(
        &mut self, blk: &R5Block, f: &R5File, path: &[u8],
    ) -> Result<(), ArchiveError> {
        let take = self.sink.begin(path, f.unpacked, false)?;
        let mut ok = true;
        if blk.data_start.saturating_add(blk.data_size) > self.src.len() {
            self.sink.end(false);
            return Err(ArchiveError::Truncated);
        }
        if f.method == 0 {
            // Stored entry.
            let mut crc = 0u32;
            if take {
                let mut m = MeterOut::new(self.sink, f.unpacked, f.crc_flag);
                let res = copy_range(self.src, blk.data_start, blk.data_size, &mut m);
                if let Err(e) = res { self.sink.end(false); return Err(e); }
                if m.total != f.unpacked { ok = false; }
                if f.crc_flag && m.crc != f.crc { ok = false; }
                crc = m.crc;
            }
            let _ = crc;
            self.sink.end(ok);
            if !ok { return Err(ERR); }
            if self.solid { self.solid_offset = self.solid_offset.wrapping_add(f.unpacked); }
            return Ok(());
        }
        // Compressed entry.  Window ring is the whole dictionary buffer.
        let ring = win_ring_len(self.dict.len());
        if ring < 65536 { self.sink.end(false); return Err(ArchiveError::NoSpace); }
        let mask = (ring - 1) as u64;
        if f.window_size > ring as u64 {
            self.sink.end(false);
            return Err(ArchiveError::NoSpace);
        }
        if !self.solid {
            self.solid_offset = 0;
            self.tables = R5Tables::empty();
            self.dist_cache = [0; 4];
            self.last_len = 0;
        }
        let old_tables = core::mem::replace(&mut self.tables, R5Tables::empty());
        let old_dc = self.dist_cache;
        let old_ll = self.last_len;
        let solid_offset = self.solid_offset;
        let src = self.src;
        let solid = self.solid;
        let mut dec = R5Dec {
            win: &mut self.dict[..ring],
            mask,
            out: R5Out {
                sink: &mut *self.sink, take, crc: 0, crc_flag: f.crc_flag,
                obuf: [0; 8192], on: 0, file_size: 0,
            },
            tables: old_tables,
            dist_cache: old_dc,
            last_len: old_ll,
            solid,
            solid_offset,
            write_ptr: 0,
            unpacked_size: f.unpacked,
            window_size: f.window_size,
            filters: [R5Filter { start: 0, len: 0, kind: 0, channels: 1 }; R5_MAX_FILTERS],
            nfilters: 0,
            src,
        };
        let mut dpos = blk.data_start;
        let mut remaining = blk.data_size;
        let mut res: Result<(), ArchiveError> = Ok(());
        while remaining > 0 {
            if remaining < 3 { res = Err(ERR); break; }
            let mut h2 = [0u8; 2];
            if !read_exact_at(src, dpos, &mut h2) { res = Err(ArchiveError::Truncated); break; }
            let flags = h2[0];
            let cksum = h2[1];
            let byte_count = ((flags >> 3) & 7) as u32;
            if byte_count > 2 { res = Err(ArchiveError::Unsupported); break; }
            let size_bytes = byte_count + 1;
            let hdr_total = 2 + size_bytes as u64;
            if hdr_total > remaining { res = Err(ERR); break; }
            let mut szb = [0u8; 3];
            if !read_exact_at(src, dpos + 2, &mut szb[..size_bytes as usize]) {
                res = Err(ArchiveError::Truncated);
                break;
            }
            let mut block_size = 0u64;
            for i in 0..size_bytes as usize {
                block_size |= (szb[i] as u64) << (8 * i);
            }
            let calc = 0x5Au8 ^ flags ^ (block_size as u8)
                ^ ((block_size >> 8) as u8) ^ ((block_size >> 16) as u8);
            if calc != cksum { res = Err(ERR); break; }
            if block_size > remaining - hdr_total { res = Err(ArchiveError::Truncated); break; }
            let data_pos = dpos + hdr_total;
            if let Err(e) = dec.decode_block(data_pos, block_size, flags) {
                res = Err(e);
                break;
            }
            dpos += hdr_total + block_size;
            remaining -= hdr_total + block_size;
        }
        if res.is_ok() {
            if let Err(e) = dec.out.flush() { res = Err(e); }
        }
        if res.is_ok() && dec.write_ptr != f.unpacked { res = Err(ERR); }
        if res.is_ok() && dec.nfilters != 0 { res = Err(ERR); }
        if res.is_ok() && f.crc_flag && dec.out.crc != f.crc { res = Err(ERR); }
        let new_write = dec.write_ptr;
        let new_crc = dec.out.crc;
        let new_tables = core::mem::replace(&mut dec.tables, R5Tables::empty());
        let new_dc = dec.dist_cache;
        let new_ll = dec.last_len;
        drop(dec);
        self.tables = new_tables;
        self.dist_cache = new_dc;
        self.last_len = new_ll;
        let _ = new_crc;
        match res {
            Ok(()) => {
                if solid { self.solid_offset = self.solid_offset.wrapping_add(new_write); }
                self.sink.end(true);
                Ok(())
            }
            Err(e) => { self.sink.end(false); Err(e) }
        }
    }
}

pub fn list(src: &dyn Source, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    if is_rar5(src) { return rar5_list(src, sink); }
    if is_rar4(src) { return rar4::list(src, sink); }
    Err(ArchiveError::BadFormat)
}

pub fn extract(
    src: &dyn Source, dict: &mut [u8], sink: &mut dyn ExtractSink,
) -> Result<(), ArchiveError> {
    if is_rar5(src) { return rar5_extract(src, dict, sink); }
    if is_rar4(src) { return rar4::extract(src, dict, sink); }
    Err(ArchiveError::BadFormat)
}

fn rar5_extract(
    src: &dyn Source, dict: &mut [u8], sink: &mut dyn ExtractSink,
) -> Result<(), ArchiveError> {
    let mut ex = Rar5Extract {
        src, dict, sink, solid: false, solid_offset: 0, tables: R5Tables::empty(),
        dist_cache: [0; 4], last_len: 0, norm: [0; 1024],
    };
    ex.run()
}

#[path = "rar4.rs"]
mod rar4;
