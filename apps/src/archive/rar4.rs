//! RAR 4.x (RAR 1.5-4.x) archive reader.
//!
//! Supports stored entries and the classic RAR LZSS/Huffman compressed stream
//! (methods 0x31..0x35), including dynamic table changes and low-distance
//! repeat state.  PPMd blocks and RAR VM filters are reported as Unsupported.

use super::{BitSrc, Huff5, R5Out, crc_region};
use super::super::{
    ArchiveError, ExtractSink, ListSink, MeterOut, Source, copy_range,
    crc32_update, read_exact_at, sanitize_path,
};

const ERR: ArchiveError = ArchiveError::BadData;

const MAIN_HEAD: u8 = 0x73;
const FILE_HEAD: u8 = 0x74;
const COMM_HEAD: u8 = 0x75;
const AV_HEAD: u8 = 0x76;
const SUB_HEAD: u8 = 0x77;
const PROTECT_HEAD: u8 = 0x78;
const SIGN_HEAD: u8 = 0x79;
const NEWSUB_HEAD: u8 = 0x7a;
const ENDARC_HEAD: u8 = 0x7b;

const FHD_PASSWORD: u16 = 0x0004;
const FHD_SOLID: u16 = 0x0010;
const FHD_LARGE: u16 = 0x0100;
const FHD_UNICODE: u16 = 0x0200;
const MHD_PASSWORD: u16 = 0x0080;

const MAINCODE_SIZE: usize = 299;
const OFFSETCODE_SIZE: usize = 60;
const LOWOFFSETCODE_SIZE: usize = 17;
const LENGTHCODE_SIZE: usize = 28;
const R4_TABLE_SIZE: usize = MAINCODE_SIZE + OFFSETCODE_SIZE
    + LOWOFFSETCODE_SIZE + LENGTHCODE_SIZE;

fn rd16(b: &[u8], o: usize) -> u16 {
    (b[o] as u16) | ((b[o + 1] as u16) << 8)
}
fn rd32(b: &[u8], o: usize) -> u32 {
    (b[o] as u32)
        | ((b[o + 1] as u32) << 8)
        | ((b[o + 2] as u32) << 16)
        | ((b[o + 3] as u32) << 24)
}

#[derive(Clone)]
struct R4File {
    name: [u8; 1024],
    name_len: usize,
    unpacked: u64,
    packed: u64,
    crc: u32,
    method: u8,
    is_dir: bool,
    encrypted: bool,
    solid: bool,
}

impl R4File {
    fn empty() -> R4File {
        R4File {
            name: [0; 1024], name_len: 0, unpacked: 0, packed: 0, crc: 0,
            method: 0, is_dir: false, encrypted: false, solid: false,
        }
    }
}

struct R4Block {
    id: u8,
    header_start: u64,
    header_size: u64,
    data_start: u64,
    data_size: u64,
    next: u64,
    endarc: bool,
    main_encrypted: bool,
    file: R4File,
}

impl R4Block {
    fn empty() -> R4Block {
        R4Block {
            id: 0, header_start: 0, header_size: 0, data_start: 0,
            data_size: 0, next: 0, endarc: false, main_encrypted: false,
            file: R4File::empty(),
        }
    }
}

fn r4_block(src: &dyn Source, pos: u64, out: &mut R4Block) -> Result<bool, ArchiveError> {
    *out = R4Block::empty();
    let len = src.len();
    if pos >= len { return Ok(false); }
    if len - pos < 7 { return Err(ArchiveError::Truncated); }
    let mut h7 = [0u8; 7];
    if !read_exact_at(src, pos, &mut h7) { return Err(ArchiveError::Truncated); }
    let ty = h7[2];
    if ty == 0x72 {
        // Stray marker header (normally skipped after the signature).
        out.id = ty;
        out.next = pos + 7;
        return Ok(true);
    }
    let flags = rd16(&h7, 3);
    let mut hsize = rd16(&h7, 5) as u64;
    if hsize < 7 { return Err(ERR); }
    let mut header_end = pos.checked_add(hsize).ok_or(ERR)?;
    if header_end > len { return Err(ArchiveError::Truncated); }
    if flags & 0x8000 != 0 && matches!(ty, MAIN_HEAD | COMM_HEAD | AV_HEAD | SUB_HEAD
        | PROTECT_HEAD | SIGN_HEAD | ENDARC_HEAD)
    {
        if hsize < 11 { return Err(ERR); }
        let mut a = [0u8; 4];
        if !read_exact_at(src, pos + 7, &mut a) { return Err(ArchiveError::Truncated); }
        let add = rd32(&a, 0) as u64;
        hsize = hsize.checked_add(add).ok_or(ERR)?;
        header_end = pos.checked_add(hsize).ok_or(ERR)?;
        if header_end > len { return Err(ArchiveError::Truncated); }
    }
    let want = rd16(&h7, 0) as u32;
    let got = crc_region(src, pos + 2, hsize - 2)? & 0xffff;
    if got != want { return Err(ERR); }
    out.id = ty;
    out.header_start = pos;
    out.header_size = hsize;
    out.data_start = header_end;
    out.next = header_end;
    match ty {
        MAIN_HEAD => {
            if hsize < 13 { return Err(ERR); }
            out.main_encrypted = flags & MHD_PASSWORD != 0;
        }
        FILE_HEAD | NEWSUB_HEAD => {
            if hsize < 32 { return Err(ERR); }
            let mut fh = [0u8; 25];
            if !read_exact_at(src, pos + 7, &mut fh) {
                return Err(ArchiveError::Truncated);
            }
            let mut packed = rd32(&fh, 0) as u64;
            let mut unpacked = rd32(&fh, 4) as u64;
            let host_os = fh[8];
            let crc = rd32(&fh, 9);
            let unp_ver = fh[17];
            let method = fh[18];
            let name_size = rd16(&fh, 19) as usize;
            let attr = rd32(&fh, 21);
            let mut p = pos + 7 + 25;
            let mut boundary = header_end;
            if ty == FILE_HEAD && flags & FHD_LARGE != 0 {
                if p + 8 > header_end { return Err(ERR); }
                let mut hi = [0u8; 8];
                if !read_exact_at(src, p, &mut hi) { return Err(ArchiveError::Truncated); }
                packed |= (rd32(&hi, 0) as u64) << 32;
                unpacked |= (rd32(&hi, 4) as u64) << 32;
                p += 8;
            }
            if name_size > (header_end - p) as usize { return Err(ERR); }
            let mut f = R4File::empty();
            if ty == FILE_HEAD {
                // Raw filename bytes; for FHD_UNICODE the legacy name is the
                // NUL-terminated prefix and the remainder is encoded UTF-16.
                let mut raw = [0u8; 1024];
                let nsz = core::cmp::min(name_size, raw.len());
                if !read_exact_at(src, p, &mut raw[..nsz]) {
                    return Err(ArchiveError::Truncated);
                }
                let mut nlen = nsz;
                if let Some(z) = raw[..nlen].iter().position(|&c| c == 0) {
                    nlen = z;
                }
                f.name[..nlen].copy_from_slice(&raw[..nlen]);
                f.name_len = nlen;
                f.unpacked = unpacked;
                f.packed = packed;
                f.crc = crc;
                f.method = method;
                f.encrypted = flags & FHD_PASSWORD != 0;
                f.solid = flags & FHD_SOLID != 0;
                let trailing = nlen > 0
                    && (f.name[nlen - 1] == b'/' || f.name[nlen - 1] == b'\\');
                let attr_dir = match host_os {
                    0 | 1 | 2 => attr & 0x10 != 0,
                    3 | 4 | 5 => (attr & 0xF000) == 0x4000,
                    _ => false,
                };
                f.is_dir = attr_dir || trailing;
                let _ = (unp_ver, boundary);
                boundary = p + name_size as u64;
                if boundary > header_end { return Err(ERR); }
                out.data_start = header_end;
                out.data_size = packed;
                out.next = header_end.checked_add(packed).ok_or(ERR)?;
                out.file = f;
            } else {
                // NEWSUB metadata block: skip its payload.
                out.data_size = packed;
                out.next = header_end.checked_add(packed).ok_or(ERR)?;
            }
        }
        _ => {
            if out.next > len { return Err(ArchiveError::Truncated); }
        }
    }
    Ok(true)
}

pub fn list(src: &dyn Source, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    let mut pos = 7u64;
    let mut blk = R4Block::empty();
    let mut norm = [0u8; 1024];
    while r4_block(src, pos, &mut blk)? {
        if blk.main_encrypted { return Err(ArchiveError::Encrypted); }
        if blk.id == FILE_HEAD {
            if blk.file.encrypted {
                sink.note("rar4: encrypted entry metadata skipped");
            } else if let Some(n) = sanitize_path(
                &blk.file.name[..blk.file.name_len], &mut norm, blk.file.is_dir) {
                sink.entry(&norm[..n], blk.file.unpacked, blk.file.packed, blk.file.is_dir);
            }
        }
        if blk.endarc { break; }
        if blk.next <= pos { return Err(ERR); }
        pos = blk.next;
    }
    Ok(())
}

pub fn extract(
    src: &dyn Source, dict: &mut [u8], sink: &mut dyn ExtractSink,
) -> Result<(), ArchiveError> {
    let mut pos = 7u64;
    let mut blk = R4Block::empty();
    let mut norm = [0u8; 1024];
    while r4_block(src, pos, &mut blk)? {
        if blk.main_encrypted { return Err(ArchiveError::Encrypted); }
        if blk.id == FILE_HEAD {
            let f = blk.file.clone();
            if f.encrypted { return Err(ArchiveError::Encrypted); }
            if f.solid { return Err(ArchiveError::Unsupported); }
            if let Some(n) = sanitize_path(&f.name[..f.name_len], &mut norm, f.is_dir) {
                let mut path = [0u8; 1024];
                path[..n].copy_from_slice(&norm[..n]);
                if f.is_dir {
                    let take = sink.begin(&path[..n], 0, true)?;
                    if take { sink.end(true); }
                } else {
                    extract_file(src, dict, sink, &blk, &f, &path[..n])?;
                }
            } else {
                sink.note("rar4: skipped unsafe path");
            }
        }
        if blk.endarc { break; }
        if blk.next <= pos { return Err(ERR); }
        pos = blk.next;
    }
    Ok(())
}

fn extract_file(
    src: &dyn Source, dict: &mut [u8], sink: &mut dyn ExtractSink,
    blk: &R4Block, f: &R4File, path: &[u8],
) -> Result<(), ArchiveError> {
    let take = sink.begin(path, f.unpacked, false)?;
    if blk.data_start.saturating_add(blk.data_size) > src.len() {
        sink.end(false);
        return Err(ArchiveError::Truncated);
    }
    if f.method == 0x30 {
        let mut ok = true;
        {
            let mut m = MeterOut::new(sink, f.unpacked, true);
            if let Err(e) = copy_range(src, blk.data_start, blk.data_size, &mut m) {
                sink.end(false);
                return Err(e);
            }
            if m.total != f.unpacked || m.crc != f.crc { ok = false; }
        }
        sink.end(ok);
        if !ok { return Err(ERR); }
        return Ok(());
    }
    if f.method < 0x31 || f.method > 0x35 {
        sink.end(false);
        return Err(ArchiveError::Unsupported);
    }
    let ring = r4_ring_len(dict.len());
    if ring < 65536 {
        sink.end(false);
        return Err(ArchiveError::NoSpace);
    }
    for b in &mut dict[..ring] { *b = 0; }
    let mask = (ring - 1) as u64;
    let (win_part, rest) = dict.split_at_mut(ring);
    let maxf = 0x3c000usize;
    let (buf_a, buf_b): (&mut [u8], &mut [u8]) = if rest.len() >= maxf * 2 {
        let (a, b) = rest.split_at_mut(maxf);
        (&mut a[..maxf], &mut b[..maxf])
    } else {
        let (a, b) = rest.split_at_mut(0);
        (&mut a[..0], &mut b[..0])
    };
    let start = blk.data_start;
    let end = start + blk.data_size;
    let mut dec = R4Dec {
        br: BitSrc::new(src, start, end),
        win: win_part,
        mask,
        pos: 0,
        unp_size: f.unpacked,
        out: R5Out {
            sink: &mut *sink, take, crc: 0, crc_flag: true,
            obuf: [0; 8192], on: 0, file_size: 0,
        },
        lastlength: 0,
        lastoffset: 0,
        oldoffset: [0; 4],
        lastlowoffset: 0,
        numlowoffsetrepeats: 0,
        lengthtable: [0; R4_TABLE_SIZE],
        maincode: Huff5::empty(),
        offsetcode: Huff5::empty(),
        lowoffsetcode: Huff5::empty(),
        lengthcode: Huff5::empty(),
        need_tables: true,
        progs: [R4Prog::empty(); 8],
        nprogs: 0,
        last_filternum: 0,
        filters: [R4Filter::empty(); 16],
        nfilters: 0,
        buf_a,
        buf_b,
    };
    let res = dec.run();
    match res {
        Ok(()) => {
            let crc = dec.out.crc;
            let total = dec.out.file_size;
            let pending = dec.nfilters != 0;
            if let Err(e) = dec.out.flush() {
                sink.end(false);
                return Err(e);
            }
            let ok = total == f.unpacked && crc == f.crc && !pending;
            drop(dec);
            sink.end(ok);
            if ok { Ok(()) } else { Err(ERR) }
        }
        Err(e) => {
            drop(dec);
            sink.end(false);
            Err(e)
        }
    }
}

fn r4_ring_len(dict_len: usize) -> usize {
    let mut r = 1usize;
    while r * 2 <= dict_len && r < 0x400000 { r *= 2; }
    r
}

#[derive(Clone, Copy)]
struct R4Prog {
    present: bool,
    fp: u64,
    old_len: u32,
    usage: u32,
}
impl R4Prog {
    fn empty() -> R4Prog {
        R4Prog { present: false, fp: 0, old_len: 0, usage: 0 }
    }
}

#[derive(Clone, Copy)]
struct R4Filter {
    start: u64,
    len: u32,
    kind: u8, // 0 delta, 1 e8, 2 e8e9, 3 rgb, 4 audio
    regs: [u32; 8],
}
impl R4Filter {
    fn empty() -> R4Filter {
        R4Filter { start: 0, len: 0, kind: 0, regs: [0; 8] }
    }
}

const R4_MAX_FILTERS: usize = 16;

struct R4Mem<'a> {
    b: &'a [u8],
    bit: usize,
}
impl<'a> R4Mem<'a> {
    fn bits(&mut self, n: u32) -> Option<u32> {
        if n == 0 { return Some(0); }
        if self.bit + n as usize > self.b.len() * 8 { return None; }
        let mut v = 0u32;
        for _ in 0..n {
            let byte = self.b[self.bit >> 3];
            let b = (byte >> (7 - (self.bit & 7))) & 1;
            v = (v << 1) | b as u32;
            self.bit += 1;
        }
        Some(v)
    }
    fn num(&mut self) -> Option<u32> {
        let ty = self.bits(2)?;
        match ty {
            0 => self.bits(4),
            1 => {
                let v = self.bits(8)?;
                if v >= 16 { Some(v) } else {
                    let lo = self.bits(4)?;
                    Some(0xffff_ff00 | (v << 4) | lo)
                }
            }
            2 => self.bits(16),
            _ => self.bits(32),
        }
    }
}

struct R4Dec<'d, 'o, 's> {
    br: BitSrc<'s>,
    win: &'d mut [u8],
    mask: u64,
    pos: u64,
    unp_size: u64,
    out: R5Out<'o>,
    lastlength: u32,
    lastoffset: u32,
    oldoffset: [u32; 4],
    lastlowoffset: u32,
    numlowoffsetrepeats: u32,
    lengthtable: [u8; R4_TABLE_SIZE],
    maincode: Huff5,
    offsetcode: Huff5,
    lowoffsetcode: Huff5,
    lengthcode: Huff5,
    need_tables: bool,
    progs: [R4Prog; 8],
    nprogs: usize,
    last_filternum: usize,
    filters: [R4Filter; R4_MAX_FILTERS],
    nfilters: usize,
    buf_a: &'d mut [u8],
    buf_b: &'d mut [u8],
}

impl<'d, 'o, 's> R4Dec<'d, 'o, 's> {
    fn parse_codes(&mut self) -> Result<(), ArchiveError> {
        self.br.align_byte()?;
        if self.br.bit()? != 0 {
            return Err(ArchiveError::Unsupported); // PPMd block
        }
        // Low-distance repeat state is reset for each new LZ table.
        self.lastlowoffset = 0;
        self.numlowoffsetrepeats = 0;
        let keep = self.br.bit()? != 0;
        if !keep {
            self.lengthtable = [0; R4_TABLE_SIZE];
        }
        let mut bl = [0u8; 20];
        let mut i = 0usize;
        while i < 20 {
            let v = self.br.read_bits(4)? as u8;
            if v == 15 {
                let z = self.br.read_bits(4)? as u8;
                if z != 0 {
                    let mut j = 0u32;
                    while j < z as u32 + 2 && i < 20 {
                        bl[i] = 0;
                        i += 1;
                        j += 1;
                    }
                } else {
                    bl[i] = 15;
                    i += 1;
                }
            } else {
                bl[i] = v;
                i += 1;
            }
        }
        let mut precode = Huff5::empty();
        precode.build(&bl)?;
        let mut ti = 0usize;
        while ti < R4_TABLE_SIZE {
            let val = precode.decode(&mut self.br)? as u32;
            if val < 16 {
                self.lengthtable[ti] = self.lengthtable[ti].wrapping_add(val as u8) & 0x0f;
                ti += 1;
            } else if val < 18 {
                if ti == 0 { return Err(ERR); }
                let n = if val == 16 {
                    self.br.read_bits(3)? + 3
                } else {
                    self.br.read_bits(7)? + 11
                };
                let prev = self.lengthtable[ti - 1];
                let mut k = 0u32;
                while k < n && ti < R4_TABLE_SIZE {
                    self.lengthtable[ti] = prev;
                    ti += 1;
                    k += 1;
                }
            } else {
                let n = if val == 18 {
                    self.br.read_bits(3)? + 3
                } else {
                    self.br.read_bits(7)? + 11
                };
                let mut k = 0u32;
                while k < n && ti < R4_TABLE_SIZE {
                    self.lengthtable[ti] = 0;
                    ti += 1;
                    k += 1;
                }
            }
        }
        self.maincode.build(&self.lengthtable[0..MAINCODE_SIZE])?;
        let o = MAINCODE_SIZE;
        self.offsetcode.build(&self.lengthtable[o..o + OFFSETCODE_SIZE])?;
        let o2 = o + OFFSETCODE_SIZE;
        self.lowoffsetcode.build(&self.lengthtable[o2..o2 + LOWOFFSETCODE_SIZE])?;
        let o3 = o2 + LOWOFFSETCODE_SIZE;
        self.lengthcode.build(&self.lengthtable[o3..o3 + LENGTHCODE_SIZE])?;
        Ok(())
    }

    fn emit_literal(&mut self, b: u8) -> Result<(), ArchiveError> {
        let idx = (self.pos & self.mask) as usize;
        self.win[idx] = b;
        self.pos += 1;
        self.after_byte(b)
    }

    fn emit_match(&mut self, offs: u32, len: u32) -> Result<(), ArchiveError> {
        let mut n = len;
        while n > 0 && self.pos < self.unp_size {
            let srcpos = self.pos.wrapping_sub(offs as u64) & self.mask;
            let b = self.win[srcpos as usize];
            self.win[(self.pos & self.mask) as usize] = b;
            self.pos += 1;
            self.after_byte(b)?;
            n -= 1;
        }
        Ok(())
    }

    fn after_byte(&mut self, b: u8) -> Result<(), ArchiveError> {
        if self.nfilters == 0 {
            return self.out.push(b);
        }
        let f = self.filters[0];
        let end = f.start + f.len as u64;
        let bp = self.pos - 1;
        if bp < f.start {
            return self.out.push(b);
        }
        if bp < end {
            if self.pos == end {
                let mut nchain = 1usize;
                while nchain < self.nfilters
                    && self.filters[nchain].start == f.start
                    && self.filters[nchain].len == f.len
                {
                    nchain += 1;
                }
                self.run_filters(nchain)?;
                for i in nchain..self.nfilters {
                    self.filters[i - nchain] = self.filters[i];
                }
                self.nfilters -= nchain;
            }
            Ok(())
        } else {
            Err(ERR)
        }
    }

    fn run_filters(&mut self, nchain: usize) -> Result<(), ArchiveError> {
        let start = self.filters[0].start;
        let len = self.filters[0].len as usize;
        if len == 0 || len > self.buf_a.len() || len > self.buf_b.len() {
            return Err(ArchiveError::Unsupported);
        }
        {
            let win = &self.win;
            let ba = &mut self.buf_a;
            for k in 0..len {
                ba[k] = win[((start + k as u64) & self.mask) as usize];
            }
        }
        for idx in 0..nchain {
            let f = self.filters[idx];
            let ok = match f.kind {
                0 => {
                    let channels = f.regs[0];
                    if channels == 0 || channels > 128 || len > 0x1e000 {
                        false
                    } else {
                        let (src, dst) = (&self.buf_a[..len], &mut self.buf_b[..len]);
                        r4_filter_delta(src, dst, channels as usize)
                    }
                }
                1 | 2 => {
                    if len <= 4 || len > 0x3c000 {
                        false
                    } else {
                        let ba = &mut self.buf_a[..len];
                        r4_filter_e8(ba, start as u32, f.kind == 2)
                    }
                }
                3 => {
                    let stride = f.regs[0] as usize;
                    let byteoffset = f.regs[1] as usize;
                    if len > 0x1e000 || stride > len || len < 3 || byteoffset > 2 {
                        false
                    } else {
                        let (src, dst) = (&self.buf_a[..len], &mut self.buf_b[..len]);
                        r4_filter_rgb(src, dst, stride, byteoffset)
                    }
                }
                4 => {
                    let ch = f.regs[0];
                    if len > 0x1e000 || ch == 0 || ch > 128 {
                        false
                    } else {
                        let (src, dst) = (&self.buf_a[..len], &mut self.buf_b[..len]);
                        r4_filter_audio(src, dst, ch as usize)
                    }
                }
                _ => false,
            };
            if !ok { return Err(ERR); }
            if f.kind == 0 || f.kind == 3 || f.kind == 4 {
                core::mem::swap(&mut self.buf_a, &mut self.buf_b);
            }
        }
        {
            let ba = &self.buf_a;
            let out = &mut self.out;
            for k in 0..len {
                out.push(ba[k])?;
            }
        }
        Ok(())
    }

    fn parse_filter(&mut self) -> Result<(), ArchiveError> {
        let flags: u8;
        let clen: usize;
        {
            let br = &mut self.br;
            let ba = &mut *self.buf_a;
            flags = br.read_bits(8)? as u8;
            let mut l = ((flags & 7) + 1) as usize;
            if l == 7 {
                l = br.read_bits(8)? as usize + 7;
            } else if l == 8 {
                let hi = br.read_bits(8)? as usize;
                let lo = br.read_bits(8)? as usize;
                l = (hi << 8) | lo;
            }
            clen = l;
            if clen == 0 || clen > ba.len() || clen > 0x10000 {
                return Err(ArchiveError::Unsupported);
            }
            for i in 0..clen {
                ba[i] = br.read_bits(8)? as u8;
            }
        }
        let cur_pos = self.pos;
        let mut nprogs = self.nprogs;
        let mut sel = self.last_filternum;
        let mut new_prog = false;
        let sel_existing: bool;
        let fp: u64;
        let block_start: u64;
        let block_len: u32;
        let mut regs = [0u32; 8];
        let mut updated_usage = 0u32;
        {
            let mut mem = R4Mem { b: &self.buf_a[..clen], bit: 0 };
            if flags & 0x80 != 0 {
                let num = mem.num().ok_or(ERR)? as usize;
                if num == 0 {
                    if self.nfilters != 0 { return Err(ERR); }
                    nprogs = 0;
                    sel = 0;
                } else {
                    sel = num - 1;
                }
                if sel > nprogs { return Err(ERR); }
                sel_existing = sel < nprogs;
            } else {
                if sel > nprogs { return Err(ERR); }
                sel_existing = sel < nprogs;
            }
            let (usage, old_len) = if sel_existing {
                let p = self.progs[sel];
                updated_usage = p.usage.wrapping_add(1);
                (updated_usage, p.old_len)
            } else {
                (0u32, 0u32)
            };
            let off = mem.num().ok_or(ERR)? as u64;
            block_start = cur_pos.checked_add(off).ok_or(ERR)?
                .checked_add(if flags & 0x40 != 0 { 258 } else { 0 })
                .ok_or(ERR)?;
            block_len = if flags & 0x20 != 0 {
                mem.num().ok_or(ERR)?
            } else {
                old_len
            };
            regs[3] = 0x3c000;
            regs[4] = block_len;
            regs[5] = usage;
            regs[7] = 0x40000;
            if flags & 0x10 != 0 {
                let mask = mem.bits(7).ok_or(ERR)?;
                for i in 0..7 {
                    if mask & (1 << i) != 0 {
                        regs[i] = mem.num().ok_or(ERR)?;
                    }
                }
            }
            if !sel_existing {
                new_prog = true;
                let len = mem.num().ok_or(ERR)? as usize;
                if len == 0 || len > 0x10000 || len > self.buf_b.len() {
                    return Err(ArchiveError::Unsupported);
                }
                {
                    let bb = &mut self.buf_b;
                    for i in 0..len {
                        bb[i] = mem.bits(8).ok_or(ERR)? as u8;
                    }
                    let mut x = 0u8;
                    for i in 1..len { x ^= bb[i]; }
                    if x != bb[0] { return Err(ERR); }
                }
                fp = ((len as u64) << 32)
                    | (crc32_update(0, &self.buf_b[..len]) as u64);
            } else {
                fp = self.progs[sel].fp;
            }
            if flags & 0x08 != 0 {
                let glen = mem.num().ok_or(ERR)? as usize;
                if glen > 8128 { return Err(ERR); }
                for _ in 0..glen {
                    let _ = mem.bits(8).ok_or(ERR)?;
                }
            }
        }
        let kind = match fp {
            0x1d0e06077d => 0u8,
            0x35ad576887 => 1u8,
            0x393cd7e57e => 2u8,
            0x951c2c5dc8 => 3u8,
            0xd8bc85e701 => 4u8,
            _ => return Err(ArchiveError::Unsupported),
        };
        if block_len == 0 || block_len > 0x3c000 {
            return Err(ERR);
        }
        if block_start < cur_pos
            || block_start.checked_add(block_len as u64).ok_or(ERR)? > self.unp_size
        {
            return Err(ERR);
        }
        if self.buf_a.len() < block_len as usize || self.buf_b.len() < block_len as usize {
            return Err(ArchiveError::Unsupported);
        }
        if self.nfilters >= R4_MAX_FILTERS {
            return Err(ArchiveError::Unsupported);
        }
        if self.nfilters > 0 {
            let last = self.filters[self.nfilters - 1];
            let last_end = last.start + last.len as u64;
            if block_start < last_end
                && !(block_start == last.start && block_len == last.len)
            {
                return Err(ERR);
            }
        }
        if new_prog {
            if nprogs >= self.progs.len() { return Err(ArchiveError::Unsupported); }
            self.progs[nprogs] = R4Prog {
                present: true, fp, old_len: block_len, usage: 0,
            };
            nprogs += 1;
        } else {
            self.progs[sel].old_len = block_len;
            self.progs[sel].usage = updated_usage;
        }
        self.nprogs = nprogs;
        if flags & 0x80 != 0 || new_prog {
            self.last_filternum = sel;
        }
        self.filters[self.nfilters] = R4Filter {
            start: block_start, len: block_len, kind, regs,
        };
        self.nfilters += 1;
        Ok(())
    }

    fn run(&mut self) -> Result<(), ArchiveError> {
        static LENGTH_BASES: [u8; 28] = [
            0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 20,
            24, 28, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224,
        ];
        static LENGTH_BITS: [u8; 28] = [
            0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2,
            2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5,
        ];
        static OFFSET_BASES: [u32; 60] = [
            0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48,
            64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072,
            4096, 6144, 8192, 12288, 16384, 24576, 32768, 49152,
            65536, 98304, 131072, 196608, 262144, 327680, 393216, 458752,
            524288, 589824, 655360, 720896, 786432, 851968, 917504, 983040,
            1048576, 1310720, 1572864, 1835008, 2097152, 2359296,
            2621440, 2883584, 3145728, 3407872, 3670016, 3932160,
        ];
        static OFFSET_BITS: [u8; 60] = [
            0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4,
            5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10,
            11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16,
            16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
            18, 18, 18, 18, 18, 18, 18, 18, 18, 18, 18, 18,
        ];
        static SHORT_BASES: [u8; 8] = [0, 4, 8, 16, 32, 64, 128, 192];
        static SHORT_BITS: [u8; 8] = [2, 2, 3, 4, 5, 6, 6, 6];

        let mut spins = 0u64;
        while self.pos < self.unp_size {
            spins += 1;
            if spins > 100_000_000 { return Err(ERR); }
            if self.need_tables {
                self.parse_codes()?;
                self.need_tables = false;
            }
            loop {
                if self.pos >= self.unp_size { break; }
                let symbol = self.maincode.decode(&mut self.br)? as u32;
                if symbol < 256 {
                    self.emit_literal(symbol as u8)?;
                    continue;
                }
                if symbol == 256 {
                    // End-of-table marker. bit == 0 means "new file/block"
                    // followed by the start_new_table flag; bit == 1 starts
                    // a new table inside the same file immediately.
                    let b = self.br.bit()?;
                    if b == 0 {
                        let st = self.br.bit()?;
                        self.need_tables = st != 0;
                        break;
                    } else {
                        self.parse_codes()?;
                        continue;
                    }
                }
                if symbol == 257 {
                    self.parse_filter()?;
                    continue;
                }
                let (offs, len): (u32, u32) = if symbol == 258 {
                    if self.lastlength == 0 { continue; }
                    (self.lastoffset, self.lastlength)
                } else if symbol <= 262 {
                    let idx = (symbol - 259) as usize;
                    let offs = self.oldoffset[idx];
                    let lensym = self.lengthcode.decode(&mut self.br)? as usize;
                    if lensym >= LENGTH_BASES.len() { return Err(ERR); }
                    let mut len = LENGTH_BASES[lensym] as u32 + 2;
                    let lb = LENGTH_BITS[lensym] as u32;
                    if lb > 0 { len += self.br.read_bits(lb)?; }
                    let mut k = idx;
                    while k > 0 { self.oldoffset[k] = self.oldoffset[k - 1]; k -= 1; }
                    self.oldoffset[0] = offs;
                    (offs, len)
                } else if symbol <= 270 {
                    let idx = (symbol - 263) as usize;
                    let mut offs = SHORT_BASES[idx] as u32 + 1;
                    let sb = SHORT_BITS[idx] as u32;
                    if sb > 0 { offs += self.br.read_bits(sb)?; }
                    self.oldoffset[3] = self.oldoffset[2];
                    self.oldoffset[2] = self.oldoffset[1];
                    self.oldoffset[1] = self.oldoffset[0];
                    self.oldoffset[0] = offs;
                    (offs, 2)
                } else {
                    let ls = (symbol - 271) as usize;
                    if ls >= LENGTH_BASES.len() { return Err(ERR); }
                    let mut len = LENGTH_BASES[ls] as u32 + 3;
                    let lb = LENGTH_BITS[ls] as u32;
                    if lb > 0 { len += self.br.read_bits(lb)?; }
                    let os = self.offsetcode.decode(&mut self.br)? as usize;
                    if os >= OFFSET_BASES.len() { return Err(ERR); }
                    let mut offs = OFFSET_BASES[os] + 1;
                    let ob = OFFSET_BITS[os] as u32;
                    if ob > 0 {
                        if os > 9 {
                            if ob > 4 {
                                offs += self.br.read_bits(ob - 4)? << 4;
                            }
                            if self.numlowoffsetrepeats > 0 {
                                self.numlowoffsetrepeats -= 1;
                                offs += self.lastlowoffset;
                            } else {
                                let lo = self.lowoffsetcode.decode(&mut self.br)? as u32;
                                if lo == 16 {
                                    self.numlowoffsetrepeats = 15;
                                    offs += self.lastlowoffset;
                                } else {
                                    offs += lo;
                                    self.lastlowoffset = lo;
                                }
                            }
                        } else {
                            offs += self.br.read_bits(ob)?;
                        }
                    }
                    if offs >= 0x40000 { len += 1; }
                    if offs >= 0x2000 { len += 1; }
                    self.oldoffset[3] = self.oldoffset[2];
                    self.oldoffset[2] = self.oldoffset[1];
                    self.oldoffset[1] = self.oldoffset[0];
                    self.oldoffset[0] = offs;
                    (offs, len)
                };
                self.lastoffset = offs;
                self.lastlength = len;
                self.emit_match(offs, len)?;
            }
        }
        Ok(())
    }
}

fn r4_filter_delta(src: &[u8], dst: &mut [u8], channels: usize) -> bool {
    let len = src.len();
    if dst.len() < len || channels == 0 || channels > 128 { return false; }
    let mut si = 0usize;
    for i in 0..channels {
        let mut last = 0u8;
        let mut idx = i;
        while idx < len {
            if si >= len { return false; }
            last = last.wrapping_sub(src[si]);
            si += 1;
            dst[idx] = last;
            idx += channels;
        }
    }
    si == len
}

fn r4_filter_e8(buf: &mut [u8], pos: u32, e9also: bool) -> bool {
    let len = buf.len();
    if len <= 4 { return false; }
    let mut i = 0usize;
    while i + 5 <= len {
        let b = buf[i];
        if b == 0xE8 || (e9also && b == 0xE9) {
            let currpos = pos.wrapping_add(i as u32).wrapping_add(1);
            let addr = (buf[i + 1] as u32)
                | ((buf[i + 2] as u32) << 8)
                | ((buf[i + 3] as u32) << 16)
                | ((buf[i + 4] as u32) << 24);
            let address = addr as i32;
            let newv: Option<u32> = if address < 0 {
                if currpos >= addr.wrapping_neg() {
                    Some(addr.wrapping_add(0x1000000))
                } else { None }
            } else if addr < 0x1000000 {
                Some(addr.wrapping_sub(currpos))
            } else { None };
            if let Some(v) = newv {
                buf[i + 1] = v as u8;
                buf[i + 2] = (v >> 8) as u8;
                buf[i + 3] = (v >> 16) as u8;
                buf[i + 4] = (v >> 24) as u8;
            }
            i += 5;
        } else {
            i += 1;
        }
    }
    true
}

fn r4_filter_rgb(src: &[u8], dst: &mut [u8], stride: usize, byteoffset: usize) -> bool {
    let len = src.len();
    if dst.len() < len || len < 3 || stride > len || byteoffset > 2 { return false; }
    let mut si = 0usize;
    for i in 0..3usize {
        let mut byte = 0u8;
        let mut j = i;
        while j < len {
            let prev_idx = (j as isize) - (stride as isize);
            if prev_idx >= 0 {
                let p = prev_idx as usize;
                if p + 3 >= len { return false; }
                let prev0 = dst[p];
                let prev3 = dst[p + 3];
                let d1 = prev3.abs_diff(prev0) as i32;
                let d2 = byte.abs_diff(prev0) as i32;
                let d3 = (prev3 as i32 - prev0 as i32 + byte as i32 - prev0 as i32).abs();
                if d1 > d2 || d1 > d3 {
                    byte = if d2 <= d3 { prev3 } else { prev0 };
                }
            }
            if si >= len { return false; }
            byte = byte.wrapping_sub(src[si]);
            si += 1;
            dst[j] = byte;
            j += 3;
        }
    }
    let mut i = byteoffset;
    while i + 2 < len {
        dst[i] = dst[i].wrapping_add(dst[i + 1]);
        dst[i + 2] = dst[i + 2].wrapping_add(dst[i + 1]);
        i += 3;
    }
    si == len
}

fn r4_filter_audio(src: &[u8], dst: &mut [u8], channels: usize) -> bool {
    let len = src.len();
    if dst.len() < len || channels == 0 || channels > 128 { return false; }
    let mut si = 0usize;
    for i in 0..channels {
        let mut weight = [0i8; 3];
        let mut delta = [0i16; 3];
        let mut lastdelta = 0i8;
        let mut error = [0i32; 7];
        let mut count = 0u32;
        let mut lastbyte = 0u8;
        let mut j = i;
        while j < len {
            if si >= len { return false; }
            let d = src[si] as i8;
            si += 1;
            delta[2] = delta[1];
            delta[1] = lastdelta.wrapping_sub(delta[0] as i8) as i16;
            delta[0] = lastdelta as i16;
            let pred = ((8 * lastbyte as i32
                + weight[0] as i32 * delta[0] as i32
                + weight[1] as i32 * delta[1] as i32
                + weight[2] as i32 * delta[2] as i32) >> 3) & 0xff;
            let predbyte = pred as u8;
            let byte = predbyte.wrapping_sub(d as u8);
            let prederror = d as i32 * 8;
            error[0] += prederror.abs();
            error[1] += (prederror - delta[0] as i32).abs();
            error[2] += (prederror + delta[0] as i32).abs();
            error[3] += (prederror - delta[1] as i32).abs();
            error[4] += (prederror + delta[1] as i32).abs();
            error[5] += (prederror - delta[2] as i32).abs();
            error[6] += (prederror + delta[2] as i32).abs();
            lastdelta = byte.wrapping_sub(lastbyte) as i8;
            lastbyte = byte;
            dst[j] = byte;
            if (count & 0x1f) == 0 {
                let mut idx = 0usize;
                for k in 1..7 {
                    if error[k] < error[idx] { idx = k; }
                }
                for e in error.iter_mut() { *e = 0; }
                match idx {
                    1 => { if weight[0] >= -16 { weight[0] -= 1; } }
                    2 => { if weight[0] < 16 { weight[0] += 1; } }
                    3 => { if weight[1] >= -16 { weight[1] -= 1; } }
                    4 => { if weight[1] < 16 { weight[1] += 1; } }
                    5 => { if weight[2] >= -16 { weight[2] -= 1; } }
                    6 => { if weight[2] < 16 { weight[2] += 1; } }
                    _ => {}
                }
            }
            count = count.wrapping_add(1);
            j += channels;
        }
    }
    si == len
}
