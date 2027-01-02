//! Native media player core: audio container probing, PCM decoding, SRT/VTT
//! subtitle parsing and the resampling/mixing stage used by the player app.
//!
//! This module is pure logic (no syscalls, no allocator) so the host test
//! suite can compile the exact same file the ring-3 application links.
//! Compressed audio (MP3 via minimp3, FLAC via dr_flac) is opened through the
//! small C wrapper in `apps/player_codecs.c`; everything here is deterministic
//! and shared by both paths.

pub const OUTPUT_RATE: u32 = 48_000;

/// Playback speeds offered by the UI, in order. Index 2 is 1.0x.
pub const SPEEDS: [f32; 6] = [0.5, 0.75, 1.0, 1.25, 1.5, 2.0];
pub const SPEED_LABELS: [&str; 6] = ["0.50x", "0.75x", "1.00x", "1.25x", "1.50x", "2.00x"];
pub const DEFAULT_SPEED: usize = 2;

pub fn next_speed_index(i: usize) -> usize { (i + 1) % SPEEDS.len() }
pub fn prev_speed_index(i: usize) -> usize { (i + SPEEDS.len() - 1) % SPEEDS.len() }
pub fn volume_step(volume: u8, louder: bool) -> u8 {
    if louder {
        if volume >= 100 { 100 } else { (volume + 5).min(100) }
    } else if volume <= 5 {
        0
    } else {
        volume - 5
    }
}

pub fn format_time(ms: u64, out: &mut [u8; 16]) -> usize {
    let total_s = ms / 1000;
    let h = total_s / 3600;
    let m = (total_s / 60) % 60;
    let s = total_s % 60;
    let mut n = 0usize;
    fn push2(out: &mut [u8; 16], n: &mut usize, v: u64) {
        if *n + 2 <= out.len() {
            out[*n] = b'0' + ((v / 10) % 10) as u8;
            out[*n + 1] = b'0' + (v % 10) as u8;
            *n += 2;
        }
    }
    fn push1(out: &mut [u8; 16], n: &mut usize, v: u64) {
        if *n < out.len() {
            out[*n] = b'0' + (v / 10) as u8;
            *n += 1;
        }
    }
    if h > 0 {
        let mut tmp = [0u8; 4];
        let mut k = 0usize;
        let mut v = h;
        while v > 0 && k < tmp.len() {
            tmp[k] = b'0' + (v % 10) as u8;
            v /= 10;
            k += 1;
        }
        while k > 0 {
            k -= 1;
            if n < out.len() { out[n] = tmp[k]; n += 1; }
        }
        if n < out.len() { out[n] = b':'; n += 1; }
    }
    if h > 0 { push2(out, &mut n, m); } else { push2(out, &mut n, total_s / 60); }
    if n < out.len() { out[n] = b':'; n += 1; }
    push2(out, &mut n, s);
    let _ = push1;
    n
}

// ---------------------------------------------------------------------------
// Subtitles (SRT and WebVTT share the same cue block shape)
// ---------------------------------------------------------------------------

pub const MAX_CUES: usize = 64;

#[derive(Clone, Copy)]
pub struct Cue {
    pub start_ms: u32,
    pub end_ms: u32,
    pub off: u32,
    pub len: u16,
}

pub struct SubtitleTrack {
    pub cues: [Cue; MAX_CUES],
    pub count: usize,
}

impl SubtitleTrack {
    pub fn empty() -> Self {
        SubtitleTrack { cues: [Cue { start_ms: 0, end_ms: 0, off: 0, len: 0 }; MAX_CUES], count: 0 }
    }

    /// Parse an SRT or WebVTT byte stream. Malformed blocks are skipped; a
    /// block without a valid `start --> end` line is not a cue. Returns the
    /// number of cues kept (capped at MAX_CUES).
    pub fn parse(&mut self, data: &[u8]) -> usize {
        self.count = 0;
        let mut pos = 0usize;
        if data.len() >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF {
            pos = 3;
        }
        while pos < data.len() && self.count < MAX_CUES {
            // A block is separated from the next by an empty line.
            let block_start = pos;
            let mut scan = pos;
            let mut block_end = data.len();
            let next_pos;
            let mut leading_blank = false;
            loop {
                let Some((ls, le, next)) = next_line(data, scan) else {
                    block_end = data.len();
                    next_pos = data.len();
                    break;
                };
                if trim_slice(&data[ls..le]).is_empty() {
                    if ls == block_start {
                        leading_blank = true;
                        next_pos = if next > scan { next } else { scan + 1 };
                        break;
                    }
                    block_end = ls;
                    next_pos = next;
                    break;
                }
                scan = if next > scan { next } else { scan + 1 };
            }
            if leading_blank {
                pos = next_pos;
                continue;
            }
            pos = next_pos;
            if block_end > block_start {
                if let Some(cue) = parse_cue_block(data, block_start, &data[block_start..block_end]) {
                    self.cues[self.count] = cue;
                    self.count += 1;
                }
            }
            if pos <= block_start { pos = block_start + 1; }
        }
        self.count
    }

    /// The first cue covering `t_ms`, or None. Text is a slice of the same
    /// buffer passed to `parse`, with surrounding blank lines trimmed.
    pub fn active<'a>(&self, data: &'a [u8], t_ms: u32) -> Option<&'a str> {
        for i in 0..self.count {
            let c = self.cues[i];
            if t_ms >= c.start_ms && t_ms < c.end_ms {
                let off = c.off as usize;
                let end = off.saturating_add(c.len as usize).min(data.len());
                if off < end {
                    return core::str::from_utf8(&data[off..end]).ok();
                }
            }
        }
        None
    }
}

fn is_ws(b: u8) -> bool { b == b' ' || b == b'\t' || b == b'\r' || b == b'\n' }

fn trim_slice(mut s: &[u8]) -> &[u8] {
    while let Some(&b) = s.first() {
        if is_ws(b) { s = &s[1..]; } else { break; }
    }
    while let Some(&b) = s.last() {
        if is_ws(b) { s = &s[..s.len() - 1]; } else { break; }
    }
    s
}

/// One line starting at or after `pos`: returns (line_start, line_end
/// without CR/LF, index of next line).
fn next_line(data: &[u8], pos: usize) -> Option<(usize, usize, usize)> {
    if pos >= data.len() { return None; }
    let start = pos;
    let mut i = pos;
    while i < data.len() && data[i] != b'\n' && data[i] != b'\r' { i += 1; }
    let end = i;
    if i < data.len() && data[i] == b'\r' { i += 1; }
    if i < data.len() && data[i] == b'\n' { i += 1; }
    Some((start, end, i))
}

fn find_arrow(line: &[u8]) -> Option<usize> {
    if line.len() < 3 { return None; }
    for i in 0..=line.len() - 3 {
        if line[i] == b'-' && line[i + 1] == b'-' && line[i + 2] == b'>' {
            return Some(i);
        }
    }
    None
}

fn parse_clock(s: &[u8]) -> Option<u32> {
    let s = trim_slice(s);
    if s.is_empty() { return None; }
    let mut parts = [[0u8; 16]; 4];
    let mut plen = [0usize; 4];
    let mut count = 0usize;
    let mut i = 0usize;
    while i < s.len() {
        if s[i] == b':' {
            count += 1;
            if count >= 4 { return None; }
            i += 1;
            continue;
        }
        if plen[count] >= parts[count].len() { return None; }
        parts[count][plen[count]] = s[i];
        plen[count] += 1;
        i += 1;
    }
    count += 1;
    let last = &parts[count - 1][..plen[count - 1]];
    let (sec_field, frac_field): (&[u8], Option<&[u8]>) =
        match last.iter().position(|&b| b == b',' || b == b'.') {
            Some(p) => (&last[..p], Some(&last[p + 1..])),
            None => (last, None),
        };
    let mut vals = [0u64; 3];
    let mut nvals = 0usize;
    for k in 0..count - 1 {
        let field = &parts[k][..plen[k]];
        if field.is_empty() || field.len() > 4 { return None; }
        let mut v = 0u64;
        for &b in field {
            if !b.is_ascii_digit() { return None; }
            v = v * 10 + (b - b'0') as u64;
        }
        if nvals >= 3 { return None; }
        vals[nvals] = v;
        nvals += 1;
    }
    let mut sv = 0u64;
    if sec_field.is_empty() || sec_field.len() > 2 { return None; }
    for &b in sec_field {
        if !b.is_ascii_digit() { return None; }
        sv = sv * 10 + (b - b'0') as u64;
    }
    vals[nvals] = sv;
    nvals += 1;
    let mut ms = 0u64;
    if let Some(frac) = frac_field {
        if frac.is_empty() || frac.len() > 3 { return None; }
        let mut fv = 0u64;
        for &b in frac {
            if !b.is_ascii_digit() { return None; }
            fv = fv * 10 + (b - b'0') as u64;
        }
        ms = match frac.len() { 1 => fv * 100, 2 => fv * 10, _ => fv };
    }
    let (h, m, sec) = match nvals {
        1 => (0, 0, vals[0]),
        2 => (0, vals[0], vals[1]),
        3 => (vals[0], vals[1], vals[2]),
        _ => return None,
    };
    if m >= 60 || sec >= 60 { return None; }
    let total = (h * 3600 + m * 60 + sec) * 1000 + ms;
    if total > u32::MAX as u64 { return None; }
    Some(total as u32)
}

fn parse_cue_block(data: &[u8], base: usize, block: &[u8]) -> Option<Cue> {
    let mut pos = 0usize;
    let mut timing: Option<(u32, u32)> = None;
    let mut text_scan = 0usize;
    while let Some((ls, le, next)) = next_line(block, pos) {
        let line = &block[ls..le];
        if timing.is_none() {
            if let Some(arrow) = find_arrow(line) {
                if let (Some(a), Some(b)) = (parse_clock(&line[..arrow]),
                                             parse_clock(&line[arrow + 3..])) {
                    if b > a {
                        timing = Some((a, b));
                        text_scan = next;
                    }
                }
            }
        }
        if next <= pos { break; }
        pos = next;
    }
    let (start_ms, end_ms) = timing?;
    let mut scan = text_scan;
    let mut text_off: Option<usize> = None;
    let mut text_end: Option<usize> = None;
    while let Some((ls, le, next)) = next_line(block, scan) {
        let content = &block[ls..le];
        let trimmed = trim_slice(content);
        if !trimmed.is_empty() {
            let mut lead = 0usize;
            while lead < content.len() && is_ws(content[lead]) { lead += 1; }
            let abs_start = base + ls + lead;
            let abs_end = abs_start + trimmed.len();
            if text_off.is_none() { text_off = Some(abs_start); }
            text_end = Some(abs_end);
        }
        if next <= scan { break; }
        scan = next;
    }
    let off = text_off?;
    let end = text_end?.min(data.len());
    if end <= off || end > data.len() { return None; }
    let len = end - off;
    if len > u16::MAX as usize { return None; }
    Some(Cue { start_ms, end_ms, off: off as u32, len: len as u16 })
}

// ---------------------------------------------------------------------------
// Audio container probing
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum AudioCodec { Wav, Aiff, Au, Mp3, Flac }

#[derive(Clone, Copy)]
pub struct AudioInfo {
    pub codec: AudioCodec,
    pub rate: u32,
    pub channels: u16,
    pub bits: u16,
    pub total_frames: u64,
    pub data_off: u32,
    pub data_len: u32,
    pub is_float: bool,
    pub big_endian: bool,
}

pub const ERR_FORMAT: &str = "不支持的媒体格式";
pub const ERR_AUDIO_PARAMS: &str = "音频参数超出支持范围";
pub const ERR_AUDIO_SIZE: &str = "音频文件不完整";

fn u16le(d: &[u8], o: usize) -> Option<u16> {
    if o + 2 > d.len() { return None; }
    Some(u16::from_le_bytes([d[o], d[o + 1]]))
}
fn u16be(d: &[u8], o: usize) -> Option<u16> {
    if o + 2 > d.len() { return None; }
    Some(u16::from_be_bytes([d[o], d[o + 1]]))
}
fn u32le(d: &[u8], o: usize) -> Option<u32> {
    if o + 4 > d.len() { return None; }
    Some(u32::from_le_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]]))
}
fn u32be(d: &[u8], o: usize) -> Option<u32> {
    if o + 4 > d.len() { return None; }
    Some(u32::from_be_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]]))
}

pub fn probe_audio(data: &[u8]) -> Result<AudioInfo, &'static str> {
    if data.len() >= 12 && &data[0..4] == b"RIFF" && &data[8..12] == b"WAVE" {
        return probe_wav(data);
    }
    if data.len() >= 12 && &data[0..4] == b"FORM"
        && (&data[8..12] == b"AIFF" || &data[8..12] == b"AIFC") {
        return probe_aiff(data);
    }
    if data.len() >= 24 && &data[0..4] == b".snd" {
        return probe_au(data);
    }
    if data.len() >= 4 && &data[0..4] == b"fLaC" {
        return probe_flac(data);
    }
    if let Ok(i) = probe_mp3(data) { return Ok(i); }
    Err(ERR_FORMAT)
}

fn probe_wav(data: &[u8]) -> Result<AudioInfo, &'static str> {
    let mut pos = 12usize;
    let mut fmt: Option<(u16, u16, u32, u16, u16, u16, u16)> = None;
    let mut data_off = 0u32;
    let mut data_len = 0u32;
    let mut have_data = false;
    while pos + 8 <= data.len() {
        let id = &data[pos..pos + 4];
        let sz = u32le(data, pos + 4).ok_or(ERR_AUDIO_SIZE)? as usize;
        let body = pos + 8;
        let avail = data.len().saturating_sub(body);
        if id == b"fmt " && sz >= 16 && avail >= 16 {
            let tag0 = u16le(data, body).ok_or(ERR_AUDIO_SIZE)?;
            let ch = u16le(data, body + 2).ok_or(ERR_AUDIO_SIZE)?;
            let rate = u32le(data, body + 4).ok_or(ERR_AUDIO_SIZE)?;
            let block_align = u16le(data, body + 12).ok_or(ERR_AUDIO_SIZE)?;
            let bits = u16le(data, body + 14).ok_or(ERR_AUDIO_SIZE)?;
            let mut tag = tag0;
            if tag0 == 0xFFFE && sz >= 40 && avail >= 40 {
                tag = u16le(data, body + 24).ok_or(ERR_AUDIO_SIZE)?;
            }
            fmt = Some((tag, ch, rate, block_align, bits, sz as u16, tag0));
        } else if id == b"data" {
            data_off = body as u32;
            data_len = sz.min(avail) as u32;
            have_data = true;
        }
        let step = sz + (sz & 1);
        if step == 0 { break; }
        pos = body.saturating_add(step);
        if pos > data.len() { break; }
    }
    let (tag, ch, rate, block_align, bits, _, raw_tag) = fmt.ok_or(ERR_FORMAT)?;
    let _ = raw_tag;
    let (is_float, ok_bits) = match tag {
        1 => (false, matches!(bits, 8 | 16 | 24 | 32)),
        3 => (true, bits == 32),
        _ => (false, false),
    };
    if !have_data || data_len == 0 { return Err(ERR_AUDIO_SIZE); }
    if !ok_bits || !(1..=8).contains(&ch) || !(8_000..=192_000).contains(&rate) {
        return Err(ERR_AUDIO_PARAMS);
    }
    let bps = (bits / 8) as u16;
    let expect_align = ch.checked_mul(bps).ok_or(ERR_AUDIO_PARAMS)?;
    if block_align == 0 || block_align < expect_align {
        return Err(ERR_AUDIO_PARAMS);
    }
    let frames = (data_len / block_align as u32) as u64;
    if frames == 0 { return Err(ERR_AUDIO_SIZE); }
    Ok(AudioInfo {
        codec: AudioCodec::Wav,
        rate, channels: ch, bits,
        total_frames: frames,
        data_off, data_len,
        is_float, big_endian: false,
    })
}

fn probe_aiff(data: &[u8]) -> Result<AudioInfo, &'static str> {
    let is_aifc = &data[8..12] == b"AIFC";
    let mut pos = 12usize;
    let mut comm: Option<(u16, u32, u16, u32, bool)> = None;
    let mut ssnd_off = 0u32;
    let mut ssnd_len = 0u32;
    let mut have_ssnd = false;
    while pos + 8 <= data.len() {
        let id = &data[pos..pos + 4];
        let sz = u32be(data, pos + 4).ok_or(ERR_AUDIO_SIZE)? as usize;
        let body = pos + 8;
        let avail = data.len().saturating_sub(body);
        if id == b"COMM" && sz >= 18 && avail >= 18 {
            let ch = u16be(data, body).ok_or(ERR_AUDIO_SIZE)?;
            let frames = u32be(data, body + 2).ok_or(ERR_AUDIO_SIZE)?;
            let bits = u16be(data, body + 6).ok_or(ERR_AUDIO_SIZE)?;
            let exp = u16be(data, body + 8).ok_or(ERR_AUDIO_SIZE)?;
            let mant = ((data[body + 10] as u64) << 56)
                | ((data[body + 11] as u64) << 48)
                | ((data[body + 12] as u64) << 40)
                | ((data[body + 13] as u64) << 32)
                | ((data[body + 14] as u64) << 24)
                | ((data[body + 15] as u64) << 16)
                | ((data[body + 16] as u64) << 8)
                | data[body + 17] as u64;
            if exp == 0 || exp == 0x7FFF { return Err(ERR_AUDIO_PARAMS); }
            // 80-bit extended: value = mant * 2^(exp-16383-63)
            let shift = (exp & 0x7FFF) as i32 - 16383 - 63;
            let rate = if shift >= 0 { mant << shift.min(20) } else { mant >> (-shift).min(63) };
            let mut little = false;
            if is_aifc && sz >= 22 && avail >= 22 {
                let comp = &data[body + 18..body + 22];
                if comp == b"sowt" || comp == b"SOWT" { little = true; }
                else if comp != b"NONE" && comp != b"none" { return Err(ERR_FORMAT); }
            }
            comm = Some((ch, frames, bits, rate as u32, little));
        } else if id == b"SSND" && sz >= 8 && avail >= 8 {
            let offset = u32be(data, body).ok_or(ERR_AUDIO_SIZE)? as usize;
            let start = body + 8 + offset;
            if start <= data.len() && start >= body + 8 {
                ssnd_off = start as u32;
                let remain = data.len() - start;
                let declared = sz.saturating_sub(8 + offset);
                ssnd_len = declared.min(remain) as u32;
                have_ssnd = true;
            }
        }
        let step = sz + (sz & 1);
        if step == 0 { break; }
        pos = body.saturating_add(step);
        if pos > data.len() { break; }
    }
    let (ch, num_frames, bits, rate, little) = comm.ok_or(ERR_FORMAT)?;
    if !have_ssnd || ssnd_len == 0 { return Err(ERR_AUDIO_SIZE); }
    if !matches!(bits, 8 | 16 | 24 | 32) || !(1..=8).contains(&ch) || !(8_000..=192_000).contains(&rate) {
        return Err(ERR_AUDIO_PARAMS);
    }
    let block = ch * (bits / 8);
    let frames = core::cmp::min(ssnd_len / block as u32, if num_frames > 0 { num_frames } else { u32::MAX }) as u64;
    if frames == 0 { return Err(ERR_AUDIO_SIZE); }
    Ok(AudioInfo {
        codec: AudioCodec::Aiff,
        rate, channels: ch, bits,
        total_frames: frames,
        data_off: ssnd_off, data_len: ssnd_len,
        is_float: false, big_endian: !little,
    })
}

fn probe_au(data: &[u8]) -> Result<AudioInfo, &'static str> {
    let off = u32be(data, 4).ok_or(ERR_AUDIO_SIZE)? as usize;
    let declared = u32be(data, 8).ok_or(ERR_AUDIO_SIZE)?;
    let enc = u32be(data, 12).ok_or(ERR_AUDIO_SIZE)?;
    let rate = u32be(data, 16).ok_or(ERR_AUDIO_SIZE)?;
    let ch = u32be(data, 20).ok_or(ERR_AUDIO_SIZE)?;
    if off < 24 || off > data.len() { return Err(ERR_AUDIO_SIZE); }
    let bits = match enc { 2 => 8, 3 => 16, 4 => 24, 5 => 32, _ => return Err(ERR_FORMAT) };
    if !(1..=8).contains(&ch) || !(8_000..=192_000).contains(&rate) { return Err(ERR_AUDIO_PARAMS); }
    let remain = (data.len() - off) as u32;
    let len = if declared == 0xFFFF_FFFF || declared == 0 { remain } else { declared.min(remain) };
    let block = ch * (bits / 8);
    if len == 0 || block == 0 { return Err(ERR_AUDIO_SIZE); }
    let frames = (len / block) as u64;
    if frames == 0 { return Err(ERR_AUDIO_SIZE); }
    Ok(AudioInfo {
        codec: AudioCodec::Au,
        rate: rate, channels: ch as u16, bits: bits as u16,
        total_frames: frames,
        data_off: off as u32, data_len: len,
        is_float: false, big_endian: true,
    })
}

fn probe_flac(data: &[u8]) -> Result<AudioInfo, &'static str> {
    let mut pos = 4usize;
    let mut info: Option<(u32, u16, u16, u64)> = None;
    loop {
        if pos + 4 > data.len() { return Err(ERR_AUDIO_SIZE); }
        let hdr = data[pos];
        let last = (hdr & 0x80) != 0;
        let ty = hdr & 0x7F;
        let len = ((data[pos + 1] as usize) << 16) | ((data[pos + 2] as usize) << 8) | data[pos + 3] as usize;
        let body = pos + 4;
        if body + len > data.len() { return Err(ERR_AUDIO_SIZE); }
        if ty == 0 && len >= 34 {
            let p = &data[body..body + 34];
            let mut v = 0u64;
            for k in 10..18 { v = (v << 8) | p[k] as u64; }
            let total = v & ((1u64 << 36) - 1);
            let bps = ((v >> 36) & 0x1F) as u16 + 1;
            let ch = ((v >> 41) & 0x07) as u16 + 1;
            let rate = ((v >> 44) & 0xFFFFF) as u32;
            info = Some((rate, ch, bps, total));
        }
        pos = body + len;
        if last { break; }
    }
    let (rate, ch, bits, total) = info.ok_or(ERR_FORMAT)?;
    if !(8_000..=192_000).contains(&rate) || ch == 0 || ch > 8 { return Err(ERR_AUDIO_PARAMS); }
    if pos >= data.len() { return Err(ERR_AUDIO_SIZE); }
    Ok(AudioInfo {
        codec: AudioCodec::Flac,
        rate, channels: ch, bits,
        total_frames: total,
        data_off: pos as u32, data_len: (data.len() - pos) as u32,
        is_float: false, big_endian: false,
    })
}

fn mp3_header(data: &[u8], off: usize) -> Option<(u32, u16, u32)> {
    if off + 4 > data.len() { return None; }
    let b0 = data[off];
    let b1 = data[off + 1];
    let b2 = data[off + 2];
    let b3 = data[off + 3];
    if b0 != 0xFF || (b1 & 0xE0) != 0xE0 { return None; }
    let ver = (b1 >> 3) & 0x03; // 0=MPEG2.5, 2=MPEG2, 3=MPEG1
    if ver == 1 { return None; }
    let layer = (b1 >> 1) & 0x03;
    if layer == 0 { return None; }
    let br_idx = ((b2 >> 4) & 0x0F) as usize;
    let sr_idx = ((b2 >> 2) & 0x03) as usize;
    if br_idx == 0 || br_idx == 15 || sr_idx == 3 { return None; }
    let br1 = [0u32, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0];
    let br2 = [0u32, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0];
    let kbps = if ver == 3 { br1[br_idx] } else { br2[br_idx] };
    let base = match ver { 3 => 44100u32, 2 => 22050u32, _ => 11025u32 };
    let rate = match sr_idx { 0 => base, 1 => base * 3 / 4, 2 => base / 2, _ => return None };
    // Layer bits: 1 = Layer III, 2 = Layer II, 3 = Layer I (for header interpretation).
    if layer != 1 { return None; } // minimp3 decodes Layer III only
    let ch = if ((b3 >> 6) & 0x03) == 3 { 1 } else { 2 };
    Some((rate, ch, kbps))
}

fn probe_mp3(data: &[u8]) -> Result<AudioInfo, &'static str> {
    let mut off = 0usize;
    if data.len() >= 10 && &data[0..3] == b"ID3" {
        let sz = ((data[6] as usize & 0x7F) << 21) | ((data[7] as usize & 0x7F) << 14)
            | ((data[8] as usize & 0x7F) << 7) | (data[9] as usize & 0x7F);
        off = 10 + sz;
        if off > data.len() { return Err(ERR_AUDIO_SIZE); }
    }
    let limit = data.len().saturating_sub(4).min(off + 65_536);
    let mut header = None;
    let mut at = off;
    while at <= limit {
        if let Some(h) = mp3_header(data, at) {
            header = Some(h);
            off = at;
            break;
        }
        at += 1;
    }
    let (rate, ch, kbps) = header.ok_or(ERR_FORMAT)?;
    let data_len = (data.len() - off) as u32;
    let secs = (data_len as f64 * 8.0) / (kbps.max(1) as f64 * 1000.0);
    let total = (secs * rate as f64) as u64;
    Ok(AudioInfo {
        codec: AudioCodec::Mp3,
        rate, channels: ch, bits: 16,
        total_frames: total,
        data_off: off as u32, data_len,
        is_float: false, big_endian: false,
    })
}

// ---------------------------------------------------------------------------
// Uncompressed PCM -> stereo i16 frames
// ---------------------------------------------------------------------------

fn sample_i16(info: &AudioInfo, bps: usize, p: &[u8]) -> i16 {
    if info.is_float && info.bits == 32 {
        let v = f32::from_le_bytes([p[0], p[1], p[2], p[3]]);
        let c = if v > 1.0 { 1.0 } else if v < -1.0 { -1.0 } else { v };
        return scale_sample(c * 32767.0, 1.0);
    }
    let be = info.big_endian;
    match info.bits {
        8 => (((p[0] as i32) - 128) << 8) as i16,
        16 => {
            let v = if be { i16::from_be_bytes([p[0], p[1]]) } else { i16::from_le_bytes([p[0], p[1]]) };
            v
        }
        24 => {
            let raw = if be {
                ((p[0] as i32) << 16) | ((p[1] as i32) << 8) | p[2] as i32
            } else {
                (p[0] as i32) | ((p[1] as i32) << 8) | ((p[2] as i32) << 16)
            };
            let sign = raw << 8 >> 8; // sign-extend 24 -> 32
            (sign >> 8) as i16
        }
        32 => {
            let v = if be { i32::from_be_bytes([p[0], p[1], p[2], p[3]]) } else { i32::from_le_bytes([p[0], p[1], p[2], p[3]]) };
            (v >> 16) as i16
        }
        _ => {
            let _ = bps;
            0
        }
    }
}

/// Decode `out.len()/2` stereo frames starting at `start_frame` from an
/// uncompressed WAV/AIFF/AU buffer. Mono is duplicated to both channels;
/// layouts wider than stereo use the first two channels. Returns frames
/// written; 0 means end of stream or invalid metadata.
pub fn decode_pcm_stereo(info: &AudioInfo, data: &[u8], start_frame: u64, out: &mut [i16]) -> usize {
    if !matches!(info.codec, AudioCodec::Wav | AudioCodec::Aiff | AudioCodec::Au) { return 0; }
    let bps = (info.bits / 8) as usize;
    if bps == 0 || info.channels == 0 { return 0; }
    let frame_bytes = bps * info.channels as usize;
    let base = info.data_off as usize;
    if base > data.len() { return 0; }
    let avail_bytes = (info.data_len as usize).min(data.len() - base);
    let total_frames = (avail_bytes / frame_bytes) as u64;
    if start_frame >= total_frames { return 0; }
    let capacity = out.len() / 2;
    let count = core::cmp::min(capacity as u64, total_frames - start_frame) as usize;
    for i in 0..count {
        let off = base + ((start_frame as usize) + i) * frame_bytes;
        let l = sample_i16(info, bps, &data[off..off + bps]);
        let r = if info.channels >= 2 {
            sample_i16(info, bps, &data[off + bps..off + 2 * bps])
        } else {
            l
        };
        out[i * 2] = l;
        out[i * 2 + 1] = r;
    }
    count
}

// ---------------------------------------------------------------------------
// Resampler / volume / speed (fixed 48 kHz stereo output)
// ---------------------------------------------------------------------------

#[derive(Clone, Copy)]
pub struct Resampler {
    pub speed: f32,
    pub src_pos: f64,
}

impl Resampler {
    pub fn new() -> Self { Resampler { speed: 1.0, src_pos: 0.0 } }

    pub fn set_speed(&mut self, speed: f32) {
        self.speed = if speed.is_finite() && speed > 0.0 { speed.clamp(0.25, 4.0) } else { 1.0 };
    }

    pub fn seek_ms(&mut self, ms: u64, rate: u32) {
        self.src_pos = (ms as f64 / 1000.0) * rate as f64;
    }

    pub fn position_ms(&self, rate: u32) -> u64 {
        if rate == 0 || self.src_pos <= 0.0 { return 0; }
        ((self.src_pos / rate as f64) * 1000.0) as u64
    }

    /// Render up to `out_frames` 48 kHz stereo frames from `cache`, whose
    /// first frame is absolute source frame `cache_start`. Stops before the
    /// end of the cache when the next interpolated frame is not yet present.
    /// Returns the number of frames written. Volume is 0..100 linear gain,
    /// muted forces silence. Speed and source rate are folded into the step.
    pub fn render(&mut self, cache_start: u64, cache: &[i16], out: &mut [i16],
                   out_frames: usize, src_rate: u32, volume: u8, muted: bool) -> usize {
        let cache_frames = cache.len() / 2;
        if cache_frames < 2 || src_rate == 0 { return 0; }
        let max_out = out_frames.min(out.len() / 2);
        let step = self.speed as f64 * src_rate as f64 / OUTPUT_RATE as f64;
        let gain = if muted { 0.0 } else { (volume.min(100) as f32) / 100.0 };
        let mut produced = 0usize;
        while produced < max_out {
            if self.src_pos < cache_start as f64 { break; }
            let idx = self.src_pos as u64; // non-negative: floored
            if idx < cache_start { break; }
            let local = (idx - cache_start) as usize;
            if local + 2 > cache_frames { break; }
            let frac = (self.src_pos - idx as f64) as f32;
            let l0 = cache[local * 2] as f32;
            let r0 = cache[local * 2 + 1] as f32;
            let l1 = cache[local * 2 + 2] as f32;
            let r1 = cache[local * 2 + 3] as f32;
            let (l, r) = if frac == 0.0 {
                (l0, r0)
            } else {
                (l0 + (l1 - l0) * frac, r0 + (r1 - r0) * frac)
            };
            out[produced * 2] = scale_sample(l, gain);
            out[produced * 2 + 1] = scale_sample(r, gain);
            self.src_pos += step;
            produced += 1;
        }
        produced
    }
}

fn scale_sample(v: f32, gain: f32) -> i16 {
    let x = v * gain;
    let mag = if x >= 0.0 { x + 0.5 } else { -x + 0.5 };
    let t = mag as i32;
    let signed = if x >= 0.0 { t } else { -t };
    if signed > 32767 { 32767 } else if signed < -32768 { -32768 } else { signed as i16 }
}

/// Flatten a subtitle cue's newlines into single spaces for single-run UI
/// text. Copies at most `out.len()` bytes on UTF-8 boundaries and returns
/// the used length.
pub fn flatten_subtitle(text: &str, out: &mut [u8]) -> usize {
    let mut n = 0usize;
    let mut last_space = true;
    for &b in text.as_bytes() {
        let c = if b == b'\r' || b == b'\n' || b == b'\t' { b' ' } else { b };
        if c == b' ' {
            if last_space { continue; }
            last_space = true;
        } else {
            last_space = false;
        }
        if n + 1 >= out.len() {
            // avoid ending in the middle of a UTF-8 sequence
            while n > 0 && (out[n - 1] & 0xC0) == 0x80 { n -= 1; }
            if n > 0 && (out[n - 1] & 0xC0) == 0xC0 { n -= 1; }
            break;
        }
        out[n] = c;
        n += 1;
    }
    while n > 0 && out[n - 1] == b' ' { n -= 1; }
    n
}
