//! 7z container reader and extractor.
//!
//! Supports the container structures produced by 7-Zip / p7zip / py7zr for
//! ordinary archives (including encoded headers, empty files/directories and
//! solid folders) with the Copy, LZMA and LZMA2 codecs.  Unsupported codec
//! chains (BCJ2, PPMd, Deflate, ...) fail with `Unsupported` before writing
//! any member; encrypted archives fail with `Encrypted`.

use super::lzma;
use super::{
    ArchiveError, ExtractSink, ListSink, Out, Source, copy_range, read_exact_at, rd32le, rd64le,
};

const MAX_FILES: usize = 256;
const MAX_FOLDERS: usize = 64;
const MAX_PACK: usize = 64;
const MAX_SUBS: usize = 256;
const MAX_PROPS: usize = 16;
const MAX_HEADER: usize = 262144;

#[derive(Clone, Copy)]
struct Name {
    b: [u8; 256],
    n: usize,
}

impl Name {
    fn empty() -> Name { Name { b: [0; 256], n: 0 } }
}

#[derive(Clone, Copy)]
struct FileInfo {
    name: Name,
    has_stream: bool,
    is_dir: bool,
    size: u64,
    crc: u32,
    crc_ok: bool,
}

impl FileInfo {
    fn empty() -> FileInfo {
        FileInfo { name: Name::empty(), has_stream: true, is_dir: false, size: 0, crc: 0, crc_ok: false }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Codec {
    Copy,
    Lzma1,
    Lzma2,
    Other,
}

#[derive(Clone, Copy)]
struct Folder {
    pack_off: u64,
    pack_size: u64,
    pack_streams: usize,
    unpack_size: u64,
    coder_count: usize,
    out_streams: usize,
    codec: Codec,
    props: [u8; MAX_PROPS],
    props_len: usize,
    num_sub: usize,
    sub_start: usize,
    crc: u32,
    crc_ok: bool,
    supported: bool,
}

impl Folder {
    fn empty() -> Folder {
        Folder {
            pack_off: 0, pack_size: 0, pack_streams: 1, unpack_size: 0,
            coder_count: 0, out_streams: 1, codec: Codec::Other,
            props: [0; MAX_PROPS], props_len: 0,
            num_sub: 1, sub_start: 0, crc: 0, crc_ok: false, supported: false,
        }
    }
}

struct StreamsInfo {
    pack_pos: u64,
    pack_sizes: [u64; MAX_PACK],
    pack_count: usize,
    folders: [Folder; MAX_FOLDERS],
    folder_count: usize,
    sub_sizes: [u64; MAX_SUBS],
    sub_crc: [u32; MAX_SUBS],
    sub_crc_ok: [bool; MAX_SUBS],
    sub_count: usize,
    has_streams: bool,
    sizes_set: bool,
}

impl StreamsInfo {
    fn empty() -> StreamsInfo {
        StreamsInfo {
            pack_pos: 0,
            pack_sizes: [0; MAX_PACK], pack_count: 0,
            folders: [Folder::empty(); MAX_FOLDERS], folder_count: 0,
            sub_sizes: [0; MAX_SUBS], sub_crc: [0; MAX_SUBS], sub_crc_ok: [false; MAX_SUBS],
            sub_count: 0, has_streams: false, sizes_set: false,
        }
    }
}

struct HeaderInfo {
    streams: StreamsInfo,
    files: [FileInfo; MAX_FILES],
    file_count: usize,
    has_main: bool,
}

impl HeaderInfo {
    fn empty() -> HeaderInfo {
        HeaderInfo {
            streams: StreamsInfo::empty(),
            files: [FileInfo::empty(); MAX_FILES],
            file_count: 0, has_main: false,
        }
    }
}

struct Hr<'a> {
    b: &'a [u8],
    p: usize,
}

impl<'a> Hr<'a> {
    fn new(b: &'a [u8]) -> Hr<'a> { Hr { b, p: 0 } }
    fn byte(&mut self) -> Result<u8, ArchiveError> {
        if self.p >= self.b.len() { return Err(ArchiveError::Truncated); }
        let v = self.b[self.p];
        self.p += 1;
        Ok(v)
    }
    fn num(&mut self) -> Result<u64, ArchiveError> {
        let first = self.byte()?;
        if first < 0x80 { return Ok(first as u64); }
        let mut mask = 0x80u8;
        let mut val = 0u64;
        let mut i = 0u32;
        while i < 8 {
            if first & mask == 0 {
                let hi = (first & (mask - 1)) as u64;
                val |= hi << (8 * i);
                return Ok(val);
            }
            let b = self.byte()? as u64;
            val |= b << (8 * i);
            mask >>= 1;
            i += 1;
        }
        Err(ArchiveError::BadData)
    }
    fn u32le(&mut self) -> Result<u32, ArchiveError> {
        let mut a = [0u8; 4];
        for v in a.iter_mut() { *v = self.byte()?; }
        Ok(u32::from_le_bytes(a))
    }
    fn slice(&mut self, n: usize) -> Result<&'a [u8], ArchiveError> {
        if n > self.b.len().saturating_sub(self.p) { return Err(ArchiveError::Truncated); }
        let s = &self.b[self.p..self.p + n];
        self.p += n;
        Ok(s)
    }
    fn skip(&mut self, n: u64) -> Result<(), ArchiveError> {
        if n > (self.b.len() - self.p) as u64 { return Err(ArchiveError::Truncated); }
        self.p += n as usize;
        Ok(())
    }
}

fn read_digests(
    hr: &mut Hr, count: usize, crcs: &mut [u32], oks: &mut [bool],
) -> Result<(), ArchiveError> {
    let all = hr.byte()?;
    if all > 1 { return Err(ArchiveError::BadData); }
    if all == 1 {
        for i in 0..count {
            crcs[i] = hr.u32le()?;
            oks[i] = true;
        }
    } else {
        let nbytes = (count + 7) / 8;
        let bits = hr.slice(nbytes)?;
        for i in 0..count {
            let bit = (bits[i / 8] >> (7 - (i % 8))) & 1;
            if bit != 0 {
                crcs[i] = hr.u32le()?;
                oks[i] = true;
            } else {
                oks[i] = false;
            }
        }
    }
    Ok(())
}

fn parse_pack_info(hr: &mut Hr, si: &mut StreamsInfo) -> Result<(), ArchiveError> {
    si.pack_pos = hr.num()?;
    let n = hr.num()? as usize;
    if n > MAX_PACK { return Err(ArchiveError::TooLarge); }
    si.pack_count = n;
    loop {
        let id = hr.byte()?;
        match id {
            0x00 => break,
            0x09 => {
                for i in 0..n { si.pack_sizes[i] = hr.num()?; }
            }
            0x0A => {
                let mut c = [0u32; MAX_PACK];
                let mut o = [false; MAX_PACK];
                read_digests(hr, n, &mut c, &mut o)?;
            }
            _ => return Err(ArchiveError::Unsupported),
        }
    }
    si.has_streams = true;
    Ok(())
}

fn recalc_subs(si: &mut StreamsInfo) -> Result<(), ArchiveError> {
    let mut total = 0usize;
    for i in 0..si.folder_count {
        si.folders[i].sub_start = total;
        if si.folders[i].num_sub == 0 { return Err(ArchiveError::BadData); }
        total = total.checked_add(si.folders[i].num_sub).ok_or(ArchiveError::TooLarge)?;
        if total > MAX_SUBS { return Err(ArchiveError::TooLarge); }
    }
    si.sub_count = total;
    Ok(())
}

fn parse_unpack_info(hr: &mut Hr, si: &mut StreamsInfo) -> Result<(), ArchiveError> {
    let id = hr.byte()?;
    if id != 0x0B { return Err(ArchiveError::BadData); }
    let nf = hr.num()? as usize;
    if nf > MAX_FOLDERS { return Err(ArchiveError::TooLarge); }
    si.folder_count = nf;
    let ext = hr.byte()?;
    if ext != 0 { return Err(ArchiveError::Unsupported); }
    for fi in 0..nf {
        let mut f = Folder::empty();
        let ncoders = hr.num()? as usize;
        if ncoders == 0 || ncoders > 8 { return Err(ArchiveError::BadData); }
        f.coder_count = ncoders;
        let mut total_in = 0usize;
        let mut total_out = 0usize;
        let mut single_id = [0u8; 4];
        let mut single_id_len = 0usize;
        for ci in 0..ncoders {
            let flags = hr.byte()?;
            if flags & 0x80 != 0 { return Err(ArchiveError::Unsupported); }
            let id_len = (flags & 0x0F) as usize;
            if id_len == 0 || id_len > 4 { return Err(ArchiveError::BadData); }
            let idb = hr.slice(id_len)?;
            if ci == 0 {
                single_id[..id_len].copy_from_slice(idb);
                single_id_len = id_len;
            }
            let (nin, nout) = if flags & 0x10 != 0 {
                (hr.num()? as usize, hr.num()? as usize)
            } else {
                (1usize, 1usize)
            };
            if nin == 0 || nout == 0 { return Err(ArchiveError::BadData); }
            total_in = total_in.checked_add(nin).ok_or(ArchiveError::BadData)?;
            total_out = total_out.checked_add(nout).ok_or(ArchiveError::BadData)?;
            if flags & 0x20 != 0 {
                let ps = hr.num()? as usize;
                if ps > 4096 { return Err(ArchiveError::TooLarge); }
                let props = hr.slice(ps)?;
                if ci == 0 {
                    if ps > MAX_PROPS {
                        f.props_len = 0;
                        f.codec = Codec::Other;
                    } else {
                        f.props[..ps].copy_from_slice(props);
                        f.props_len = ps;
                    }
                }
            }
        }
        if total_out == 0 || total_out > 16 { return Err(ArchiveError::BadData); }
        // Bind pairs: out stream -> in stream.
        let npairs = total_out - 1;
        for _ in 0..npairs {
            let _in_idx = hr.num()?;
            let _out_idx = hr.num()?;
        }
        f.pack_streams = total_in.checked_sub(npairs).ok_or(ArchiveError::BadData)?;
        f.out_streams = total_out;
        let one = ncoders == 1 && total_in == 1 && total_out == 1;
        if one {
            f.codec = match (single_id_len, &single_id[..single_id_len]) {
                (1, &[0x00]) => Codec::Copy,
                (1, &[0x21]) => Codec::Lzma2,
                (3, &[0x03, 0x01, 0x01]) => Codec::Lzma1,
                _ => Codec::Other,
            };
        } else {
            f.codec = Codec::Other;
        }
        f.supported = one && f.codec != Codec::Other;
        si.folders[fi] = f;
        let _ = single_id_len;
    }
    // kCodersUnPackSize: one size per output stream of each folder.
    let id = hr.byte()?;
    if id != 0x0C { return Err(ArchiveError::BadData); }
    for fi in 0..nf {
        let nout = si.folders[fi].out_streams;
        let mut last = 0u64;
        for _ in 0..nout {
            last = hr.num()?;
        }
        si.folders[fi].unpack_size = last;
    }
    // Optional folder CRCs / other properties until kEnd.
    loop {
        let id = hr.byte()?;
        match id {
            0x00 => break,
            0x0A => {
                let mut crc = [0u32; MAX_FOLDERS];
                let mut ok = [false; MAX_FOLDERS];
                read_digests(hr, nf, &mut crc, &mut ok)?;
                for i in 0..nf {
                    si.folders[i].crc = crc[i];
                    si.folders[i].crc_ok = ok[i];
                }
            }
            0x0B => return Err(ArchiveError::Unsupported),
            _ => return Err(ArchiveError::Unsupported),
        }
    }
    // Substream start offsets initially one per folder.
    recalc_subs(si)?;
    for i in 0..si.sub_count { si.sub_sizes[i] = 0; }
    Ok(())
}

fn parse_substreams_info(hr: &mut Hr, si: &mut StreamsInfo) -> Result<(), ArchiveError> {
    let mut crcs_seen = false;
    let mut sizes_seen = false;
    loop {
        let id = hr.byte()?;
        match id {
            0x00 => break,
            0x0D => {
                for i in 0..si.folder_count {
                    let n = hr.num()? as usize;
                    si.folders[i].num_sub = n;
                }
                recalc_subs(si)?;
            }
            0x09 => {
                for i in 0..si.folder_count {
                    let n = si.folders[i].num_sub;
                    let start = si.folders[i].sub_start;
                    let total = si.folders[i].unpack_size;
                    let mut sum = 0u64;
                    for j in 0..n.saturating_sub(1) {
                        let sz = hr.num()?;
                        si.sub_sizes[start + j] = sz;
                        sum = sum.checked_add(sz).ok_or(ArchiveError::BadData)?;
                    }
                    if n > 0 {
                        if sum > total { return Err(ArchiveError::BadData); }
                        si.sub_sizes[start + n - 1] = total - sum;
                    }
                }
                sizes_seen = true;
            }
            0x0A => {
                let total = si.sub_count;
                let mut crc = [0u32; MAX_SUBS];
                let mut ok = [false; MAX_SUBS];
                read_digests(hr, total, &mut crc, &mut ok)?;
                for i in 0..total {
                    si.sub_crc[i] = crc[i];
                    si.sub_crc_ok[i] = ok[i];
                }
                crcs_seen = true;
            }
            _ => return Err(ArchiveError::BadData),
        }
    }
    let _ = crcs_seen;
    if !sizes_seen {
        for i in 0..si.folder_count {
            if si.folders[i].num_sub != 1 { return Err(ArchiveError::Unsupported); }
            let st = si.folders[i].sub_start;
            si.sub_sizes[st] = si.folders[i].unpack_size;
            if si.folders[i].crc_ok {
                si.sub_crc[st] = si.folders[i].crc;
                si.sub_crc_ok[st] = true;
            }
        }
    }
    si.sizes_set = true;
    Ok(())
}

fn parse_streams(hr: &mut Hr, si: &mut StreamsInfo) -> Result<(), ArchiveError> {
    *si = StreamsInfo::empty();
    loop {
        let id = hr.byte()?;
        match id {
            0x00 => break,
            0x06 => parse_pack_info(hr, si)?,
            0x07 => parse_unpack_info(hr, si)?,
            0x08 => parse_substreams_info(hr, si)?,
            _ => return Err(ArchiveError::BadData),
        }
    }
    if !si.has_streams {
        return Ok(());
    }
    // Default substream sizes if no SubStreamsInfo appeared.
    if !si.sizes_set {
        for i in 0..si.folder_count {
            if si.folders[i].num_sub != 1 { return Err(ArchiveError::BadData); }
            let st = si.folders[i].sub_start;
            si.sub_sizes[st] = si.folders[i].unpack_size;
            if si.folders[i].crc_ok {
                si.sub_crc[st] = si.folders[i].crc;
                si.sub_crc_ok[st] = true;
            }
        }
        si.sizes_set = true;
    }
    // Resolve folder packed offsets: base offset 32 + packPos.
    let mut pack_idx = 0usize;
    let mut off = 32u64.checked_add(si.pack_pos).ok_or(ArchiveError::BadData)?;
    for fi in 0..si.folder_count {
        let f = &mut si.folders[fi];
        if f.pack_streams == 0 || pack_idx + f.pack_streams > si.pack_count {
            return Err(ArchiveError::BadData);
        }
        f.pack_off = off;
        f.pack_size = si.pack_sizes[pack_idx];
        for k in 0..f.pack_streams {
            off = off.checked_add(si.pack_sizes[pack_idx + k]).ok_or(ArchiveError::BadData)?;
        }
        pack_idx += f.pack_streams;
    }
    Ok(())
}

fn utf16le_to_utf8(raw: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;
    while i + 1 < raw.len() {
        let u = raw[i] as u16 | ((raw[i + 1] as u16) << 8);
        i += 2;
        if u == 0 { break; }
        let cp: u32 = if (0xD800..0xDC00).contains(&u) && i + 1 < raw.len() {
            let lo = raw[i] as u16 | ((raw[i + 1] as u16) << 8);
            if (0xDC00..0xE000).contains(&lo) {
                i += 2;
                0x10000 + (((u - 0xD800) as u32) << 10) + (lo - 0xDC00) as u32
            } else { 0xFFFD }
        } else { u as u32 };
        let mut tmp = [0u8; 4];
        let enc = if cp < 0x80 {
            tmp[0] = cp as u8; 1usize
        } else if cp < 0x800 {
            tmp[0] = 0xC0 | (cp >> 6) as u8;
            tmp[1] = 0x80 | (cp & 0x3F) as u8;
            2
        } else if cp < 0x10000 {
            tmp[0] = 0xE0 | (cp >> 12) as u8;
            tmp[1] = 0x80 | ((cp >> 6) & 0x3F) as u8;
            tmp[2] = 0x80 | (cp & 0x3F) as u8;
            3
        } else {
            tmp[0] = 0xF0 | (cp >> 18) as u8;
            tmp[1] = 0x80 | ((cp >> 12) & 0x3F) as u8;
            tmp[2] = 0x80 | ((cp >> 6) & 0x3F) as u8;
            tmp[3] = 0x80 | (cp & 0x3F) as u8;
            4
        };
        if n + enc <= out.len() {
            out[n..n + enc].copy_from_slice(&tmp[..enc]);
            n += enc;
        }
    }
    n
}

fn parse_files_info(hr: &mut Hr, hdr: &mut HeaderInfo) -> Result<(), ArchiveError> {
    let n = hr.num()? as usize;
    if n > MAX_FILES { return Err(ArchiveError::TooLarge); }
    hdr.file_count = n;
    for i in 0..n { hdr.files[i] = FileInfo::empty(); }
    let mut empty_stream_seen = false;
    loop {
        let id = hr.byte()?;
        if id == 0 { break; }
        let size = hr.num()? as usize;
        let data = hr.slice(size)?;
        let mut sr = Hr::new(data);
        match id {
            0x0E => {
                // kEmptyStream bit vector: 1 means no stream.
                empty_stream_seen = true;
                let nbytes = (n + 7) / 8;
                if data.len() < nbytes { return Err(ArchiveError::Truncated); }
                for i in 0..n {
                    let bit = (data[i / 8] >> (7 - (i % 8))) & 1;
                    hdr.files[i].has_stream = bit == 0;
                    if bit != 0 { hdr.files[i].is_dir = true; }
                }
            }
            0x0F => {
                // kEmptyFile bit vector over entries without a stream.
                let mut idx = 0usize;
                if !empty_stream_seen { return Err(ArchiveError::BadData); }
                for i in 0..n {
                    if hdr.files[i].has_stream { continue; }
                    let byte = idx / 8;
                    if byte >= data.len() { return Err(ArchiveError::Truncated); }
                    let bit = (data[byte] >> (7 - (idx % 8))) & 1;
                    hdr.files[i].is_dir = bit == 0;
                    idx += 1;
                }
            }
            0x11 => {
                // kName: external byte then UTF-16LE NUL-terminated names.
                let ext = sr.byte()?;
                if ext != 0 { return Err(ArchiveError::Unsupported); }
                for i in 0..n {
                    let start = sr.p;
                    let mut ended = false;
                    while sr.p + 1 < data.len() {
                        if data[sr.p] == 0 && data[sr.p + 1] == 0 {
                            sr.p += 2;
                            ended = true;
                            break;
                        }
                        sr.p += 2;
                    }
                    if !ended { return Err(ArchiveError::Truncated); }
                    let raw = &data[start..sr.p];
                    let mut nm = Name::empty();
                    nm.n = utf16le_to_utf8(raw, &mut nm.b);
                    hdr.files[i].name = nm;
                }
            }
            0x14 | 0x15 | 0x12 | 0x13 | 0x16 | 0x17 | 0x18 => {
                // timestamps / attributes / comment: not needed for extraction
            }
            0x19 => { /* kDummy padding */ }
            _ => {
                // Unknown FilesInfo properties are length-delimited; skipping
                // keeps older/newer headers parseable.
            }
        }
    }
    // Assign substream sizes/CRCs to stream-bearing files.
    let mut sidx = 0usize;
    for i in 0..n {
        let f = &mut hdr.files[i];
        if f.has_stream {
            if sidx >= hdr.streams.sub_count {
                return Err(ArchiveError::BadData);
            }
            f.size = hdr.streams.sub_sizes[sidx];
            f.crc = hdr.streams.sub_crc[sidx];
            f.crc_ok = hdr.streams.sub_crc_ok[sidx];
            sidx += 1;
        } else {
            f.size = 0;
            f.crc_ok = false;
        }
    }
    Ok(())
}

fn parse_header_bytes(buf: &[u8], hdr: &mut HeaderInfo) -> Result<(), ArchiveError> {
    let mut hr = Hr::new(buf);
    let id = hr.byte()?;
    if id != 0x01 { return Err(ArchiveError::BadFormat); }
    loop {
        let pid = hr.byte()?;
        match pid {
            0x00 => break,
            0x02 => {
                // ArchiveProperties: sequence of (id, size, data), ended by 0.
                loop {
                    let aid = hr.byte()?;
                    if aid == 0 { break; }
                    let sz = hr.num()?;
                    hr.skip(sz)?;
                }
            }
            0x03 => return Err(ArchiveError::Unsupported), // AdditionalStreamsInfo
            0x04 => {
                parse_streams(&mut hr, &mut hdr.streams)?;
                hdr.has_main = true;
            }
            0x05 => parse_files_info(&mut hr, hdr)?,
            _ => return Err(ArchiveError::BadData),
        }
    }
    Ok(())
}

struct MemOut<'a> {
    buf: &'a mut [u8],
    n: usize,
}

impl<'a> Out for MemOut<'a> {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        if data.len() > self.buf.len().saturating_sub(self.n) {
            return Err(ArchiveError::NoSpace);
        }
        self.buf[self.n..self.n + data.len()].copy_from_slice(data);
        self.n += data.len();
        Ok(())
    }
}

fn decode_folder_raw(
    src: &dyn Source, dict: &mut [u8], f: &Folder, out: &mut dyn Out,
) -> Result<(), ArchiveError> {
    if !f.supported { return Err(ArchiveError::Unsupported); }
    if f.pack_off.saturating_add(f.pack_size) > src.len() {
        return Err(ArchiveError::Truncated);
    }
    match f.codec {
        Codec::Copy => {
            if f.pack_size < f.unpack_size { return Err(ArchiveError::BadData); }
            copy_range(src, f.pack_off, f.unpack_size, out)?;
            Ok(())
        }
        Codec::Lzma1 => {
            if f.props_len < 5 { return Err(ArchiveError::BadData); }
            let got = lzma::decode_lzma1(
                src, f.pack_off, f.pack_size, &f.props[..5], f.unpack_size, dict, out,
            )?;
            if got != f.unpack_size { return Err(ArchiveError::BadData); }
            Ok(())
        }
        Codec::Lzma2 => {
            if f.props_len < 1 { return Err(ArchiveError::BadData); }
            let prop = f.props[0];
            let _ = lzma::lzma2_dict_size(prop).ok_or(ArchiveError::BadData)?;
            let got = lzma::decode_lzma2(
                src, f.pack_off, f.pack_size, prop, dict, out,
            )?;
            if got != f.unpack_size { return Err(ArchiveError::BadData); }
            Ok(())
        }
        Codec::Other => Err(ArchiveError::Unsupported),
    }
}

fn read_next_header(
    src: &dyn Source, dict: &mut [u8], hdr: &mut HeaderInfo,
) -> Result<(), ArchiveError> {
    let len = src.len();
    if len < 32 { return Err(ArchiveError::BadFormat); }
    let mut sig = [0u8; 32];
    if !read_exact_at(src, 0, &mut sig) { return Err(ArchiveError::Truncated); }
    if &sig[..6] != b"7z\xBC\xAF\x27\x1C" { return Err(ArchiveError::BadFormat); }
    let next_off = rd64le(&sig, 12);
    let next_size = rd64le(&sig, 20);
    if next_size == 0 { return Ok(()); }
    if next_size > MAX_HEADER as u64 { return Err(ArchiveError::TooLarge); }
    let start = 32u64.checked_add(next_off).ok_or(ArchiveError::BadData)?;
    let end = start.checked_add(next_size).ok_or(ArchiveError::BadData)?;
    if end > len { return Err(ArchiveError::Truncated); }
    // Verify the next-header CRC (stored at signature offset 28).
    let mut hdr_crc = 0u32;
    let mut tmp = [0u8; 4096];
    let mut off = start;
    while off < end {
        let want = core::cmp::min(tmp.len() as u64, end - off) as usize;
        if !read_exact_at(src, off, &mut tmp[..want]) { return Err(ArchiveError::Truncated); }
        hdr_crc = super::crc32_update(hdr_crc, &tmp[..want]);
        off += want as u64;
    }
    if hdr_crc != rd32le(&sig, 28) { return Err(ArchiveError::BadData); }

    let mut raw = [0u8; 65536];
    if next_size > raw.len() as u64 { return Err(ArchiveError::TooLarge); }
    if !read_exact_at(src, start, &mut raw[..next_size as usize]) {
        return Err(ArchiveError::Truncated);
    }
    if raw[0] != 0x17 {
        parse_header_bytes(&raw[..next_size as usize], hdr)?;
        return Ok(());
    }
    // Encoded header: a StreamsInfo follows, and its packed data sits in the
    // archive body (offset 32 + PackPos) like any other stream.
    let mut hr = Hr::new(&raw[1..next_size as usize]);
    let mut si = StreamsInfo::empty();
    parse_streams(&mut hr, &mut si)?;
    if si.folder_count != 1 || si.sub_count != 1 { return Err(ArchiveError::Unsupported); }
    let mut dec = [0u8; MAX_HEADER];
    let mut mo = MemOut { buf: &mut dec, n: 0 };
    decode_folder_raw(src, dict, &si.folders[0], &mut mo)?;
    let n = mo.n;
    parse_header_bytes(&dec[..n], hdr)
}

pub fn list(src: &dyn Source, sink: &mut dyn ListSink) -> Result<(), ArchiveError> {
    let mut dict = [0u8; 65536];
    let mut hdr = HeaderInfo::empty();
    read_next_header(src, &mut dict, &mut hdr)?;
    for i in 0..hdr.file_count {
        let f = &hdr.files[i];
        sink.entry(&f.name.b[..f.name.n], f.size, 0, f.is_dir);
    }
    Ok(())
}

struct SplitOut<'a> {
    sink: &'a mut dyn ExtractSink,
    files: &'a [FileInfo],
    mapping: &'a [usize],
    sub_sizes: &'a [u64],
    sub_crc: &'a [u32],
    sub_crc_ok: &'a [bool],
    idx: usize,
    active: bool,
    remaining: u64,
    crc: u32,
    size: u64,
    ok: bool,
    crc_ok: bool,
}

impl<'a> SplitOut<'a> {
    fn finish_current(&mut self, good: bool) {
        if self.active {
            self.sink.end(good && self.ok);
            self.active = false;
        }
    }
}

impl<'a> Out for SplitOut<'a> {
    fn write(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        let mut p = 0usize;
        while p < data.len() {
            if !self.active {
                if self.idx >= self.mapping.len() {
                    return Err(ArchiveError::TooLarge);
                }
                let fi = self.mapping[self.idx];
                let size = self.sub_sizes[self.idx];
                let mut nb = [0u8; 1024];
                let take = match super::sanitize_path(
                    &self.files[fi].name.b[..self.files[fi].name.n], &mut nb, false,
                ) {
                    Some(n) => self.sink.begin(&nb[..n], size, false)?,
                    None => {
                        self.sink.note("7z: skipped unsafe path");
                        false
                    }
                };
                self.active = true;
                self.ok = take;
                self.remaining = size;
                self.crc = 0;
                self.size = 0;
                self.crc_ok = self.sub_crc_ok[self.idx];
                if size == 0 {
                    let crc_good = !self.crc_ok || self.crc == self.sub_crc[self.idx];
                    self.finish_current(crc_good);
                    self.idx += 1;
                    continue;
                }
            }
            let take = core::cmp::min(self.remaining, (data.len() - p) as u64) as usize;
            if self.ok {
                if let Err(e) = self.sink.data(&data[p..p + take]) {
                    self.finish_current(false);
                    return Err(e);
                }
            }
            if self.crc_ok {
                self.crc = super::crc32_update(self.crc, &data[p..p + take]);
            }
            self.size += take as u64;
            self.remaining -= take as u64;
            p += take;
            if self.remaining == 0 {
                let crc_good = !self.crc_ok || self.crc == self.sub_crc[self.idx];
                if !crc_good {
                    self.finish_current(false);
                    return Err(ArchiveError::BadData);
                }
                self.finish_current(true);
                self.idx += 1;
            }
        }
        Ok(())
    }
}

pub fn extract(
    src: &dyn Source, dict: &mut [u8], sink: &mut dyn ExtractSink,
) -> Result<(), ArchiveError> {
    let mut hdr = HeaderInfo::empty();
    read_next_header(src, dict, &mut hdr)?;
    // Entries without a data stream: directories and empty files.
    let mut stream_files = [0usize; MAX_FILES];
    let mut nstream = 0usize;
    for i in 0..hdr.file_count {
        let f = &hdr.files[i];
        if f.has_stream {
            if nstream >= MAX_FILES { return Err(ArchiveError::TooLarge); }
            stream_files[nstream] = i;
            nstream += 1;
        } else {
            let mut nb = [0u8; 1024];
            match super::sanitize_path(&f.name.b[..f.name.n], &mut nb, false) {
                Some(n) => {
                    let take = sink.begin(&nb[..n], 0, f.is_dir)?;
                    if take { sink.end(true); }
                }
                None => { sink.note("7z: skipped unsafe path"); }
            }
        }
    }
    if hdr.streams.folder_count == 0 {
        if nstream != 0 { return Err(ArchiveError::BadData); }
        return Ok(());
    }
    if !hdr.streams.sizes_set { return Err(ArchiveError::BadData); }
    let mut used_subs = 0usize;
    let mut used_files = 0usize;
    for fi in 0..hdr.streams.folder_count {
        let f = &hdr.streams.folders[fi];
        if !f.supported {
            return Err(ArchiveError::Unsupported);
        }
        let sub_start = f.sub_start;
        let nsub = f.num_sub;
        if sub_start != used_subs || used_files + nsub > nstream {
            return Err(ArchiveError::BadData);
        }
        let mapping = &stream_files[used_files..used_files + nsub];
        let mut sp = SplitOut {
            sink, files: &hdr.files, mapping,
            sub_sizes: &hdr.streams.sub_sizes[sub_start..sub_start + nsub],
            sub_crc: &hdr.streams.sub_crc[sub_start..sub_start + nsub],
            sub_crc_ok: &hdr.streams.sub_crc_ok[sub_start..sub_start + nsub],
            idx: 0, active: false, remaining: 0, crc: 0, size: 0, ok: false, crc_ok: false,
        };
        let res = decode_folder_raw(src, dict, f, &mut sp);
        if sp.active {
            sp.finish_current(false);
        }
        res?;
        if sp.idx != nsub {
            return Err(ArchiveError::BadData);
        }
        used_subs += nsub;
        used_files += nsub;
    }
    if used_subs != hdr.streams.sub_count || used_files != nstream {
        return Err(ArchiveError::BadData);
    }
    Ok(())
}
