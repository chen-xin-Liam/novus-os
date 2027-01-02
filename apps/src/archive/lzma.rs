//! LZMA1 and LZMA2 decoders (the codecs used by 7z; LZMA1 also appears in
//! ZIP method 14).  No allocation: the caller supplies the dictionary arena
//! (16 MiB in the shell), and unpacked bytes stream straight to an [`Out`].

use super::{ArchiveError, Out, Source};

/// Buffered sequential reader with a hard upper bound.
pub struct SeqReader<'a> {
    src: &'a dyn Source,
    pos: u64,
    end: u64,
    buf: [u8; 1024],
    bpos: usize,
    blen: usize,
}

impl<'a> SeqReader<'a> {
    pub fn new(src: &'a dyn Source, start: u64, end: u64) -> SeqReader<'a> {
        SeqReader { src, pos: start, end, buf: [0; 1024], bpos: 0, blen: 0 }
    }
    pub fn byte(&mut self) -> Option<u8> {
        if self.bpos >= self.blen {
            if self.pos >= self.end { return None; }
            let want = core::cmp::min(self.buf.len() as u64, self.end - self.pos) as usize;
            let n = self.src.read_at(self.pos, &mut self.buf[..want]);
            if n == 0 { return None; }
            self.pos += n as u64;
            self.bpos = 0;
            self.blen = n;
        }
        let b = self.buf[self.bpos];
        self.bpos += 1;
        Some(b)
    }
    pub fn skip(&mut self, mut n: u64) -> Result<(), ArchiveError> {
        while n > 0 {
            if self.byte().is_none() { return Err(ArchiveError::Truncated); }
            n -= 1;
        }
        Ok(())
    }
    pub fn read_u16be(&mut self) -> Result<u16, ArchiveError> {
        let a = self.byte().ok_or(ArchiveError::Truncated)? as u16;
        let b = self.byte().ok_or(ArchiveError::Truncated)? as u16;
        Ok((a << 8) | b)
    }
}

#[derive(Clone, Copy)]
pub struct LzmaProps {
    pub lc: u32,
    pub lp: u32,
    pub pb: u32,
    pub dict_size: u32,
}

pub fn parse_props(props: &[u8]) -> Result<LzmaProps, ArchiveError> {
    if props.len() < 5 { return Err(ArchiveError::BadData); }
    let p = props[0] as u32;
    if p >= 9 * 5 * 5 { return Err(ArchiveError::BadData); }
    let lc = p % 9;
    let rest = p / 9;
    let lp = rest % 5;
    let pb = rest / 5;
    if lc + lp > 4 || pb > 4 { return Err(ArchiveError::Unsupported); }
    let dict_size = u32::from_le_bytes([props[1], props[2], props[3], props[4]]);
    Ok(LzmaProps { lc, lp, pb, dict_size })
}

/// LZMA2 dictionary-size property byte (shared by 7z and XZ).
pub fn lzma2_dict_size(prop: u8) -> Option<u32> {
    if prop > 40 { return None; }
    if prop == 40 { return Some(0xFFFF_FFFF); }
    Some((2 | (prop as u32 & 1)) << (prop as u32 / 2 + 11))
}

const PROB_LIT: usize = 0x300;
const PROB_MAX: usize = PROB_LIT * 16; // lc + lp <= 4

struct Range<'a, 'b> {
    r: &'a mut SeqReader<'b>,
    range: u32,
    code: u32,
}

impl<'a, 'b> Range<'a, 'b> {
    fn new(r: &'a mut SeqReader<'b>) -> Result<Range<'a, 'b>, ArchiveError> {
        let b0 = r.byte().ok_or(ArchiveError::Truncated)?;
        if b0 != 0 { return Err(ArchiveError::BadData); }
        let mut code = 0u32;
        for _ in 0..4 {
            code = (code << 8) | r.byte().ok_or(ArchiveError::Truncated)? as u32;
        }
        Ok(Range { r, range: 0xFFFF_FFFF, code })
    }
    #[inline]
    fn normalize(&mut self) -> Result<(), ArchiveError> {
        if self.range < 0x0100_0000 {
            self.range <<= 8;
            let b = self.r.byte().ok_or(ArchiveError::Truncated)?;
            self.code = (self.code << 8) | b as u32;
        }
        Ok(())
    }
    #[inline]
    fn bit(&mut self, prob: &mut u16) -> Result<u32, ArchiveError> {
        let p = *prob as u32;
        let bound = (self.range >> 11) * p;
        if self.code < bound {
            self.range = bound;
            *prob = (*prob + ((2048 - *prob) >> 5)) as u16;
            self.normalize()?;
            Ok(0)
        } else {
            self.range -= bound;
            self.code -= bound;
            *prob = (*prob - (*prob >> 5)) as u16;
            self.normalize()?;
            Ok(1)
        }
    }
    fn direct_bits(&mut self, n: u32) -> Result<u32, ArchiveError> {
        let mut res = 0u32;
        for _ in 0..n {
            self.range >>= 1;
            let bit;
            if self.code >= self.range {
                self.code -= self.range;
                bit = 1u32;
            } else {
                bit = 0u32;
            }
            res = (res << 1) | bit;
            if self.range < 0x0100_0000 {
                self.range <<= 8;
                let b = self.r.byte().ok_or(ArchiveError::Truncated)?;
                self.code = (self.code << 8) | b as u32;
            }
        }
        Ok(res)
    }
    fn bit_tree(&mut self, probs: &mut [u16], bits: u32) -> Result<u32, ArchiveError> {
        let mut m = 1usize;
        for _ in 0..bits {
            let b = self.bit(&mut probs[m])? as usize;
            m = (m << 1) | b;
        }
        Ok((m - (1 << bits)) as u32)
    }
    fn bit_tree_rev(&mut self, probs: &mut [u16], bits: u32) -> Result<u32, ArchiveError> {
        let mut m = 1usize;
        let mut res = 0u32;
        for i in 0..bits {
            let b = self.bit(&mut probs[m])?;
            m = (m << 1) | b as usize;
            res |= b << i;
        }
        Ok(res)
    }
}

struct LenProbs {
    choice: u16,
    choice2: u16,
    low: [[u16; 8]; 16],
    mid: [[u16; 8]; 16],
    high: [u16; 256],
}

impl LenProbs {
    fn reset(&mut self) {
        self.choice = 1024;
        self.choice2 = 1024;
        for a in self.low.iter_mut() { for v in a.iter_mut() { *v = 1024; } }
        for a in self.mid.iter_mut() { for v in a.iter_mut() { *v = 1024; } }
        for v in self.high.iter_mut() { *v = 1024; }
    }
    fn decode(&mut self, rd: &mut Range, ps: usize) -> Result<u32, ArchiveError> {
        if rd.bit(&mut self.choice)? == 0 {
            rd.bit_tree(&mut self.low[ps], 3)
        } else if rd.bit(&mut self.choice2)? == 0 {
            Ok(8 + rd.bit_tree(&mut self.mid[ps], 3)?)
        } else {
            Ok(16 + rd.bit_tree(&mut self.high, 8)?)
        }
    }
}

pub struct LzmaCore<'d, 'o> {
    dict: &'d mut [u8],
    ring_mask: usize,
    dict_size: u32,
    out: &'o mut dyn Out,
    obuf: [u8; 4096],
    on: usize,
    pub total: u64,
    props: LzmaProps,
    lc: u32,
    lp: u32,
    pb: u32,
    state: u32,
    rep0: u32,
    rep1: u32,
    rep2: u32,
    rep3: u32,
    is_match: [[u16; 16]; 12],
    is_rep: [u16; 12],
    is_rep_g0: [u16; 12],
    is_rep_g1: [u16; 12],
    is_rep_g2: [u16; 12],
    is_rep0_long: [[u16; 16]; 12],
    pos_slot: [[u16; 64]; 4],
    pos_dec: [u16; 128],
    pos_align: [u16; 16],
    lit: [u16; PROB_MAX],
    len_dec: LenProbs,
    rep_len_dec: LenProbs,
}

impl<'d, 'o> LzmaCore<'d, 'o> {
    pub fn new(
        dict: &'d mut [u8], props: LzmaProps, out: &'o mut dyn Out,
    ) -> Result<LzmaCore<'d, 'o>, ArchiveError> {
        if props.lc + props.lp > 4 || props.lp > 4 || props.lc > 8 || props.pb > 4 {
            return Err(ArchiveError::Unsupported);
        }
        if props.dict_size > dict.len() as u32 || props.dict_size < 4096 {
            // Tiny declared dictionaries (<4 KiB) are legal; round them up in
            // the ring while keeping the declared limit for distance checks.
        }
        if props.dict_size == 0 || props.dict_size as usize > dict.len() {
            return Err(ArchiveError::NoSpace);
        }
        let mut ring = 4096usize;
        let want = core::cmp::max(props.dict_size as usize, 4096);
        while ring < want && ring < dict.len() {
            ring <<= 1;
        }
        if ring < want || ring > dict.len() { return Err(ArchiveError::NoSpace); }
        let mut c = LzmaCore {
            dict, ring_mask: ring - 1, dict_size: props.dict_size.max(4096), out,
            obuf: [0; 4096], on: 0, total: 0, props,
            lc: props.lc, lp: props.lp, pb: props.pb,
            state: 0, rep0: 0, rep1: 0, rep2: 0, rep3: 0,
            is_match: [[0; 16]; 12], is_rep: [0; 12], is_rep_g0: [0; 12],
            is_rep_g1: [0; 12], is_rep_g2: [0; 12], is_rep0_long: [[0; 16]; 12],
            pos_slot: [[0; 64]; 4], pos_dec: [0; 128], pos_align: [0; 16],
            lit: [0; PROB_MAX],
            len_dec: LenProbs { choice: 0, choice2: 0, low: [[0; 8]; 16], mid: [[0; 8]; 16], high: [0; 256] },
            rep_len_dec: LenProbs { choice: 0, choice2: 0, low: [[0; 8]; 16], mid: [[0; 8]; 16], high: [0; 256] },
        };
        c.reset_state(props);
        Ok(c)
    }

    pub fn reset_state(&mut self, props: LzmaProps) {
        self.props = props;
        self.lc = props.lc;
        self.lp = props.lp;
        self.pb = props.pb;
        self.state = 0;
        self.rep0 = 0; self.rep1 = 0; self.rep2 = 0; self.rep3 = 0;
        for a in self.is_match.iter_mut() { for v in a.iter_mut() { *v = 1024; } }
        for v in self.is_rep.iter_mut() { *v = 1024; }
        for v in self.is_rep_g0.iter_mut() { *v = 1024; }
        for v in self.is_rep_g1.iter_mut() { *v = 1024; }
        for v in self.is_rep_g2.iter_mut() { *v = 1024; }
        for a in self.is_rep0_long.iter_mut() { for v in a.iter_mut() { *v = 1024; } }
        for a in self.pos_slot.iter_mut() { for v in a.iter_mut() { *v = 1024; } }
        for v in self.pos_dec.iter_mut() { *v = 1024; }
        for v in self.pos_align.iter_mut() { *v = 1024; }
        for v in self.lit.iter_mut() { *v = 1024; }
        self.len_dec.reset();
        self.rep_len_dec.reset();
    }

    pub fn reset_dict(&mut self) {
        self.total = 0;
    }

    pub fn flush(&mut self) -> Result<(), ArchiveError> {
        if self.on > 0 {
            self.out.write(&self.obuf[..self.on])?;
            self.on = 0;
        }
        Ok(())
    }

    #[inline]
    fn emit(&mut self, b: u8) -> Result<(), ArchiveError> {
        let idx = (self.total as usize) & self.ring_mask;
        self.dict[idx] = b;
        self.total += 1;
        self.obuf[self.on] = b;
        self.on += 1;
        if self.on == self.obuf.len() {
            self.out.write(&self.obuf)?;
            self.on = 0;
        }
        Ok(())
    }

    #[inline]
    fn prev_byte(&self) -> u8 {
        if self.total == 0 { return 0; }
        let idx = ((self.total - 1) as usize) & self.ring_mask;
        self.dict[idx]
    }

    fn copy_match(&mut self, len: u32, dist0: u32) -> Result<(), ArchiveError> {
        if dist0 >= self.total as u32 && self.total > u32::MAX as u64 {
            // unreachable in 32-bit archives
        }
        if dist0 as u64 >= self.total || dist0 >= self.dict_size {
            return Err(ArchiveError::BadData);
        }
        for _ in 0..len {
            let src_abs = self.total - 1 - dist0 as u64;
            let b = self.dict[(src_abs as usize) & self.ring_mask];
            self.emit(b)?;
        }
        Ok(())
    }

    fn decode_literal(&mut self, rd: &mut Range) -> Result<(), ArchiveError> {
        let prev = self.prev_byte() as u32;
        let ctx = (((self.total as u32) & ((1 << self.lp) - 1)) << self.lc)
            + (prev >> (8 - self.lc));
        let base = (ctx as usize) * PROB_LIT;
        let mut sym = 1usize;
        if self.state >= 7 {
            if self.rep0 as u64 >= self.total || self.rep0 >= self.dict_size {
                return Err(ArchiveError::BadData);
            }
            let mut match_byte = self.dict[((self.total - 1 - self.rep0 as u64) as usize) & self.ring_mask] as u32;
            let mut matched = true;
            while sym < 0x100 {
                let mb = (match_byte >> 7) & 1;
                match_byte <<= 1;
                let pidx = base + sym + (((1 + mb) << 8) as usize);
                let bit = rd.bit(&mut self.lit[pidx])? as usize;
                sym = (sym << 1) | bit;
                if bit != mb as usize {
                    matched = false;
                    break;
                }
            }
            if matched {
                // Fall through to plain decoding for remaining symbols (none
                // if sym reached 0x100 already).
            }
        }
        while sym < 0x100 {
            let bit = rd.bit(&mut self.lit[base + sym])? as usize;
            sym = (sym << 1) | bit;
        }
        let b = (sym - 0x100) as u8;
        self.emit(b)?;
        if self.state < 4 { self.state = 0; }
        else if self.state < 10 { self.state -= 3; }
        else { self.state -= 6; }
        Ok(())
    }

    fn decode_distance(&mut self, rd: &mut Range, len: u32, ps: usize) -> Result<u32, ArchiveError> {
        let len_state = core::cmp::min(len - 2, 3) as usize;
        let slot = rd.bit_tree(&mut self.pos_slot[len_state], 6)?;
        if slot < 4 {
            return Ok(slot);
        }
        let num_direct = (slot >> 1) - 1;
        let mut dist = (2 | (slot & 1)) << num_direct;
        if slot < 14 {
            // Reverse tree indexes probs[off + m] with m starting at 1, so the
            // first prob accessed is pos_dec[dist - slot].
            let start = (dist - slot) as usize;
            let mut m = 1usize;
            let mut res = 0u32;
            for i in 0..num_direct {
                let idx = start + m - 1; // == off + m
                if idx >= self.pos_dec.len() { return Err(ArchiveError::BadData); }
                let b = rd.bit(&mut self.pos_dec[idx])?;
                m = (m << 1) | b as usize;
                res |= b << i;
            }
            dist += res;
        } else {
            dist += rd.direct_bits(num_direct - 4)? << 4;
            dist += rd.bit_tree_rev(&mut self.pos_align, 4)?;
        }
        let _ = ps;
        if dist == 0xFFFF_FFFF { return Err(ArchiveError::BadData); }
        Ok(dist)
    }

    fn decode_rep_len(&mut self, rd: &mut Range, ps: usize) -> Result<u32, ArchiveError> {
        Ok(self.rep_len_dec.decode(rd, ps)? + 2)
    }

    /// Decode one LZMA chunk with a fresh range coder but persistent
    /// dictionary/state; stops after exactly `unpack_size` bytes.
    pub fn decode_chunk(
        &mut self, r: &mut SeqReader, unpack_size: u64,
    ) -> Result<(), ArchiveError> {
        let start_total = self.total;
        let mut rd = Range::new(r)?;
        let pb_mask = (1u32 << self.pb) - 1;
        let mut produced = 0u64;
        while produced < unpack_size {
            let ps = (self.total as u32 & pb_mask) as usize;
            if rd.bit(&mut self.is_match[self.state as usize][ps])? == 0 {
                self.decode_literal(&mut rd)?;
                produced += 1;
                continue;
            }
            let len;
            if rd.bit(&mut self.is_rep[self.state as usize])? == 0 {
                // simple match
                len = self.len_dec.decode(&mut rd, ps)? + 2;
                self.rep3 = self.rep2;
                self.rep2 = self.rep1;
                self.rep1 = self.rep0;
                self.rep0 = self.decode_distance(&mut rd, len, ps)?;
                if self.state < 7 { self.state = 7; } else { self.state = 10; }
            } else {
                if rd.bit(&mut self.is_rep_g0[self.state as usize])? == 0 {
                    if rd.bit(&mut self.is_rep0_long[self.state as usize][ps])? == 0 {
                        // short rep
                        if self.rep0 == 0xFFFF_FFFF { return Err(ArchiveError::BadData); }
                        if self.rep0 as u64 >= self.total || self.rep0 >= self.dict_size {
                            return Err(ArchiveError::BadData);
                        }
                        let src_abs = self.total - 1 - self.rep0 as u64;
                        let b = self.dict[(src_abs as usize) & self.ring_mask];
                        self.emit(b)?;
                        produced += 1;
                        if self.state < 7 { self.state = 9; } else { self.state = 11; }
                        continue;
                    }
                    len = self.decode_rep_len(&mut rd, ps)?;
                } else {
                    let dist;
                    if rd.bit(&mut self.is_rep_g1[self.state as usize])? == 0 {
                        dist = self.rep1;
                    } else {
                        if rd.bit(&mut self.is_rep_g2[self.state as usize])? == 0 {
                            dist = self.rep2;
                        } else {
                            dist = self.rep3;
                            self.rep3 = self.rep2;
                        }
                        self.rep2 = self.rep1;
                    }
                    self.rep1 = self.rep0;
                    self.rep0 = dist;
                    len = self.decode_rep_len(&mut rd, ps)?;
                }
                if self.state < 7 { self.state = 8; } else { self.state = 11; }
            }
            if produced.saturating_add(len as u64) > unpack_size {
                return Err(ArchiveError::BadData);
            }
            self.copy_match(len, self.rep0)?;
            produced += len as u64;
        }
        let _ = start_total;
        Ok(())
    }

    pub fn raw_put(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        for &b in data { self.emit(b)?; }
        Ok(())
    }
}

/// Decode a raw LZMA1 stream with a known unpacked size.
pub fn decode_lzma1(
    src: &dyn Source, start: u64, packed_len: u64, props_bytes: &[u8],
    unpack_size: u64, dict: &mut [u8], out: &mut dyn Out,
) -> Result<u64, ArchiveError> {
    let props = parse_props(props_bytes)?;
    let mut core = LzmaCore::new(dict, props, out)?;
    let mut r = SeqReader::new(src, start, start + packed_len);
    if unpack_size > 0 {
        core.decode_chunk(&mut r, unpack_size)?;
    }
    core.flush()?;
    Ok(core.total)
}

/// Decode a raw LZMA2 stream (7z codec 0x21) with the declared dictionary
/// property byte.  `dict` must be at least the declared dictionary size.
pub fn decode_lzma2(
    src: &dyn Source, start: u64, packed_len: u64, dict_prop: u8,
    dict: &mut [u8], out: &mut dyn Out,
) -> Result<u64, ArchiveError> {
    let dict_size = lzma2_dict_size(dict_prop).ok_or(ArchiveError::BadData)?;
    if dict_size == 0 || dict_size as usize > dict.len() {
        return Err(ArchiveError::NoSpace);
    }
    let props = LzmaProps { lc: 3, lp: 0, pb: 2, dict_size };
    let mut core = LzmaCore::new(dict, props, out)?;
    let mut r = SeqReader::new(src, start, start + packed_len);
    let mut total_out = 0u64;
    let mut started = false;
    loop {
        let ctrl = r.byte().ok_or(ArchiveError::Truncated)?;
        if ctrl == 0 {
            break;
        }
        if ctrl == 0x01 || ctrl == 0x02 {
            let hi = r.byte().ok_or(ArchiveError::Truncated)? as u32;
            let lo = r.byte().ok_or(ArchiveError::Truncated)? as u32;
            let size = ((hi << 8) | lo) + 1;
            if ctrl == 0x01 {
                core.reset_dict();
                core.reset_state(props);
                started = true;
            } else if !started {
                // Uncompressed chunk without explicit reset: reset anyway;
                // the stream's history is empty at this point.
                core.reset_state(props);
                started = true;
            }
            let mut remain = size;
            while remain > 0 {
                let b = r.byte().ok_or(ArchiveError::Truncated)?;
                core.raw_put(&[b])?;
                remain -= 1;
            }
            total_out += size as u64;
            continue;
        }
        if ctrl < 0x80 { return Err(ArchiveError::BadData); }
        let hi = r.byte().ok_or(ArchiveError::Truncated)? as u32;
        let lo = r.byte().ok_or(ArchiveError::Truncated)? as u32;
        let unpack = (((ctrl as u32 & 0x1F) << 16) | (hi << 8) | lo) + 1;
        let chi = r.byte().ok_or(ArchiveError::Truncated)? as u32;
        let clo = r.byte().ok_or(ArchiveError::Truncated)? as u32;
        let packed = ((chi << 8) | clo) + 1;
        if ctrl & 0x40 != 0 {
            // 0xC0-0xDF: new properties + state reset; 0xE0-0xFF: also resets
            // the dictionary.  Properties are read before the chunk data.
            let pb = r.byte().ok_or(ArchiveError::Truncated)?;
            let p = pb as u32;
            if p >= 225 { return Err(ArchiveError::BadData); }
            let lc = p % 9;
            let rest = p / 9;
            let lp = rest % 5;
            let pbv = rest / 5;
            if lc + lp > 4 || pbv > 4 {
                return Err(ArchiveError::Unsupported);
            }
            if ctrl >= 0xE0 {
                core.reset_dict();
            }
            let props2 = LzmaProps { lc, lp, pb: pbv, dict_size };
            core.reset_state(props2);
            started = true;
        } else if ctrl >= 0xA0 {
            // State reset without a new props byte.
            if ctrl >= 0xE0 {
                core.reset_dict();
            }
            core.reset_state(core.props);
            started = true;
        } else if !started {
            return Err(ArchiveError::BadData);
        }
        // Decode this chunk from its bounded source slice.  The range decoder
        // never needs bytes beyond the chunk, and the next control byte is at
        // `chunk_start + packed` regardless of how many bytes the coder read.
        let chunk_start = r.position();
        let chunk_end = chunk_start + packed as u64;
        if chunk_end > r.limit() { return Err(ArchiveError::Truncated); }
        let before = core.total;
        {
            let mut cr = SeqReader::new(src, chunk_start, chunk_end);
            core.decode_chunk(&mut cr, unpack as u64)?;
        }
        if core.total - before != unpack as u64 { return Err(ArchiveError::BadData); }
        total_out += unpack as u64;
        r.set_position(chunk_end);
    }
    core.flush()?;
    Ok(total_out)
}

impl<'a> SeqReader<'a> {
    pub fn position(&self) -> u64 {
        // Logical next unread byte: `pos` is end of the buffered block.
        self.pos - (self.blen - self.bpos) as u64
    }
    pub fn limit(&self) -> u64 { self.end }
    pub fn set_position(&mut self, p: u64) {
        // Drop buffered bytes; caller guarantees p is within [start, end].
        self.pos = p;
        self.bpos = 0;
        self.blen = 0;
    }
}
