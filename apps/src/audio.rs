//! Pure audio helpers for the built-in recorder: WAV container header,
//! 16-bit peak / level computation, waveform downsampling and time format.
//!
//! Kept free of `std` and of app/UI types so `scripts/audio-selftest.rs`
//! can compile and exercise the exact code the recorder ships with.

pub const SAMPLE_RATE: u32 = 48000;
pub const CHANNELS: u16 = 1;
pub const BITS: u16 = 16;
pub const BLOCK_ALIGN: u16 = 2;
pub const BYTES_PER_SEC: u32 = SAMPLE_RATE * BLOCK_ALIGN as u32;
pub const WAV_HEADER_LEN: usize = 44;

fn put_tag(out: &mut [u8; WAV_HEADER_LEN], off: usize, tag: &[u8; 4]) {
    out[off..off + 4].copy_from_slice(tag);
}

fn put_u16(out: &mut [u8; WAV_HEADER_LEN], off: usize, v: u16) {
    out[off] = (v & 0xFF) as u8;
    out[off + 1] = (v >> 8) as u8;
}

fn put_u32(out: &mut [u8; WAV_HEADER_LEN], off: usize, v: u32) {
    out[off] = (v & 0xFF) as u8;
    out[off + 1] = ((v >> 8) & 0xFF) as u8;
    out[off + 2] = ((v >> 16) & 0xFF) as u8;
    out[off + 3] = ((v >> 24) & 0xFF) as u8;
}

/// Canonical 44-byte RIFF/WAVE PCM header (mono 48 kHz / 16-bit).
/// `None` when `data_bytes + 36` would overflow the 32-bit RIFF size.
pub fn wav_header(data_bytes: u32) -> Option<[u8; WAV_HEADER_LEN]> {
    let riff = data_bytes.checked_add(36)?;
    let mut h = [0u8; WAV_HEADER_LEN];
    put_tag(&mut h, 0, b"RIFF");
    put_u32(&mut h, 4, riff);
    put_tag(&mut h, 8, b"WAVE");
    put_tag(&mut h, 12, b"fmt ");
    put_u32(&mut h, 16, 16);
    put_u16(&mut h, 20, 1); // PCM
    put_u16(&mut h, 22, CHANNELS);
    put_u32(&mut h, 24, SAMPLE_RATE);
    put_u32(&mut h, 28, BYTES_PER_SEC);
    put_u16(&mut h, 32, BLOCK_ALIGN);
    put_u16(&mut h, 34, BITS);
    put_tag(&mut h, 36, b"data");
    put_u32(&mut h, 40, data_bytes);
    Some(h)
}

/// Peak absolute amplitude (0..32768) of little-endian signed 16-bit PCM.
pub fn peak_u16(pcm: &[u8]) -> u32 {
    let mut peak = 0u32;
    let mut i = 0usize;
    while i + 1 < pcm.len() {
        let raw = u16::from_le_bytes([pcm[i], pcm[i + 1]]);
        let s = raw as i16 as i32;
        let a = if s < 0 { -s } else { s } as u32;
        if a > peak {
            peak = a;
        }
        i += 2;
    }
    peak
}

/// Map a peak amplitude to 0..100 for a level meter.
pub fn level_percent(peak: u32) -> u8 {
    if peak >= 32768 {
        return 100;
    }
    (((peak as u64 * 100 + 32767) / 32768).min(100)) as u8
}

/// Height in pixels for a waveform bar inside `max_h`.
pub fn bar_height(peak: u32, max_h: i16) -> i16 {
    if max_h <= 0 {
        return 0;
    }
    ((level_percent(peak) as i32 * max_h as i32) / 100) as i16
}

/// Downsample PCM into `bins` peak-level values (0..100), one per bin.
/// Bin boundaries are even byte offsets so samples are never split.
pub fn waveform_bins(pcm: &[u8], bins: &mut [u8]) -> usize {
    if bins.is_empty() {
        return 0;
    }
    let samples = pcm.len() / 2;
    if samples == 0 {
        for b in bins.iter_mut() {
            *b = 0;
        }
        return 0;
    }
    let n = bins.len();
    let mut written = 0usize;
    for (i, b) in bins.iter_mut().enumerate() {
        let s0 = i * samples / n;
        let s1 = (i + 1) * samples / n;
        if s1 <= s0 {
            *b = 0;
        } else {
            *b = level_percent(peak_u16(&pcm[s0 * 2..s1 * 2]));
        }
        written += 1;
    }
    written
}

/// Format milliseconds as `MM:SS` (minutes stay two digits up to 99).
pub fn format_time_ms(ms: u64, out: &mut [u8]) -> &str {
    let total_s = ms / 1000;
    let mins = total_s / 60;
    let secs = total_s % 60;
    let mut n = 0usize;
    let push = |b: u8, out: &mut [u8], n: &mut usize| {
        if *n < out.len() {
            out[*n] = b;
            *n += 1;
        }
    };
    if mins >= 10 {
        push(b'0' + ((mins / 10) % 10) as u8, out, &mut n);
    } else {
        push(b'0', out, &mut n);
    }
    push(b'0' + (mins % 10) as u8, out, &mut n);
    push(b':', out, &mut n);
    push(b'0' + (secs / 10) as u8, out, &mut n);
    push(b'0' + (secs % 10) as u8, out, &mut n);
    core::str::from_utf8(&out[..n]).unwrap_or("")
}
