//! Screenshot tool pure logic: rectangle math, PNG encoding and scrolling
//! capture stitching. Kept free of syscalls and window state so it can be
//! exercised on the host as well as linked into the ring-3 screenshot app.
//!
//! PNG is written as a valid RGB8 image (colour type 2) using stored DEFLATE
//! blocks. Stored blocks cost a few bytes per 64 KiB but need no compressor
//! state, which is exactly what a 16 MiB vidmem clipboard and a 4 KiB file
//! write syscall want: the encoder streams straight from the pixel buffer
//! into either sink in one pass.

#![allow(dead_code)]

pub const PNG_SIG: [u8; 8] = [137, 80, 78, 71, 13, 10, 26, 10];

/// Number of stored DEFLATE blocks for a raw PNG scanline stream.
pub fn deflate_blocks(raw: usize) -> usize {
    if raw == 0 { 0 } else { (raw + 65534) / 65535 }
}

/// Exact byte length of the encoded PNG for `w` x `h` RGB8 pixels.
pub fn png_size(w: u32, h: u32) -> Option<usize> {
    if w == 0 || h == 0 || w > 16384 || h > 65535 {
        return None;
    }
    let w = w as usize;
    let h = h as usize;
    let raw = h.checked_mul(1 + w * 3)?;
    let blocks = deflate_blocks(raw);
    let zlib = 2usize.checked_add(raw)?.checked_add(blocks.checked_mul(5)?)?.checked_add(4)?;
    // signature + IHDR chunk + IDAT header + zlib + CRC + IEND chunk
    8usize.checked_add(12 + 13)?.checked_add(12)?.checked_add(zlib)?.checked_add(12)
}

pub fn crc32_update(mut crc: u32, data: &[u8]) -> u32 {
    for &b in data {
        crc ^= b as u32;
        for _ in 0..8 {
            crc = if crc & 1 != 0 { (crc >> 1) ^ 0xEDB8_8320 } else { crc >> 1 };
        }
    }
    crc
}

pub fn crc32(data: &[u8]) -> u32 {
    !crc32_update(0xFFFF_FFFF, data)
}

pub fn adler32_update(adler: u32, data: &[u8]) -> u32 {
    let mut a = adler & 0xFFFF;
    let mut b = (adler >> 16) & 0xFFFF;

    for &byte in data {
        a = (a + byte as u32) % 65521;
        b = (b + a) % 65521;
    }
    (b << 16) | a
}

pub fn adler32(data: &[u8]) -> u32 {
    adler32_update(1, data)
}

/// Format `v` right-aligned in `out[..width]` with leading ASCII zeros;
/// returns `width.min(out.len())`. Used for filename fields.
pub fn put_u32(mut v: u32, width: usize, out: &mut [u8]) -> usize {
    let span = width.min(out.len());
    let mut pos = span;

    for b in out[..span].iter_mut() {
        *b = b'0';
    }
    while pos > 0 {
        pos -= 1;
        out[pos] = b'0' + (v % 10) as u8;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    span
}

/// Build `screenshot-YYYYMMDD-HHMMSS[-N].png` into `out`, returning its
/// length. `suffix` 0 omits the `-N` qualifier (first file in a second).
pub fn file_name(year: u32, month: u32, day: u32, hour: u32, minute: u32,
                 second: u32, suffix: u32, out: &mut [u8]) -> usize {
    let mut n = 0usize;
    let push = |bytes: &[u8], out: &mut [u8], n: &mut usize| {
        for &b in bytes {
            if *n < out.len() {
                out[*n] = b;
                *n += 1;
            }
        }
    };
    let mut f = [0u8; 12];

    push(b"screenshot-", out, &mut n);
    put_u32(year % 10000, 4, &mut f[..4]);
    push(&f[..4], out, &mut n);
    put_u32(month % 100, 2, &mut f[..2]);
    push(&f[..2], out, &mut n);
    put_u32(day % 100, 2, &mut f[..2]);
    push(&f[..2], out, &mut n);
    push(b"-", out, &mut n);
    put_u32(hour % 100, 2, &mut f[..2]);
    push(&f[..2], out, &mut n);
    put_u32(minute % 100, 2, &mut f[..2]);
    push(&f[..2], out, &mut n);
    put_u32(second % 100, 2, &mut f[..2]);
    push(&f[..2], out, &mut n);
    if suffix != 0 {
        push(b"-", out, &mut n);
        let mut digits = [0u8; 10];
        let mut v = suffix;
        let mut nd = 0usize;
        loop {
            digits[nd] = b'0' + (v % 10) as u8;
            nd += 1;
            v /= 10;
            if v == 0 || nd == digits.len() { break; }
        }
        while nd > 0 {
            nd -= 1;
            push(&digits[nd..nd + 1], out, &mut n);
        }
    }
    push(b".png", out, &mut n);
    n
}

struct PngOut<'a, F: FnMut(&[u8]) -> bool> {
    emit: &'a mut F,
    ok: bool,
    idat_crc: u32,
}

impl<'a, F: FnMut(&[u8]) -> bool> PngOut<'a, F> {
    fn put(&mut self, data: &[u8]) {
        if self.ok && !(self.emit)(data) {
            self.ok = false;
        }
    }

    fn put_idat(&mut self, data: &[u8]) {
        if !self.ok {
            return;
        }
        for &b in data {
            self.idat_crc ^= b as u32;
            for _ in 0..8 {
                self.idat_crc = if self.idat_crc & 1 != 0 {
                    (self.idat_crc >> 1) ^ 0xEDB8_8320
                } else {
                    self.idat_crc >> 1
                };
            }
        }
        self.put(data);
    }

    fn chunk(&mut self, len: u32, ty: &[u8; 4], data: &[u8]) {
        self.put(&len.to_be_bytes());
        self.put(ty);
        let crc = crc32_update(crc32_update(0xFFFF_FFFF, ty), data);
        let crc = !crc;
        self.put(data);
        self.put(&crc.to_be_bytes());
    }
}

/// Stream a PNG of the rectangle (`x`, `y`, `w`, `h`) inside `src`
/// (row-major `stride` pixels). The sink receives many small slices; return
/// false from `emit` to abort (e.g. file write error). The whole file is
/// exactly `png_size(w, h)` bytes when complete.
pub fn encode_png_region<F: FnMut(&[u8]) -> bool>(
    src: &[u32], stride: usize, x: usize, y: usize, w: usize, h: usize,
    emit: &mut F,
) -> bool {
    let Some(total) = png_size(w as u32, h as u32) else { return false };
    if stride < x + w || src.len() < (y + h).saturating_mul(stride) {
        return false;
    }
    let _ = total;
    let mut out = PngOut { emit, ok: true, idat_crc: 0xFFFF_FFFF };

    out.put(&PNG_SIG);
    {
        let mut ihdr = [0u8; 13];
        ihdr[0..4].copy_from_slice(&(w as u32).to_be_bytes());
        ihdr[4..8].copy_from_slice(&(h as u32).to_be_bytes());
        ihdr[8] = 8; // bit depth
        ihdr[9] = 2; // colour type: truecolour RGB
        ihdr[10] = 0; // deflate
        ihdr[11] = 0; // adaptive filtering (we only emit 0 = None)
        ihdr[12] = 0; // non-interlaced
        out.chunk(13, b"IHDR", &ihdr);
    }

    let row_bytes = 1 + w * 3;
    let raw = row_bytes * h;
    let blocks = deflate_blocks(raw);
    let zlib_size = 2 + raw + blocks * 5 + 4;
    out.put(&(zlib_size as u32).to_be_bytes());
    out.put(b"IDAT");
    // IDAT CRC covers the type and payload; reset it for this chunk.
    out.idat_crc = crc32_update(0xFFFF_FFFF, b"IDAT");

    out.put_idat(&[0x78, 0x01]); // zlib header: deflate, 32K window, FCHECK
    let mut adler = 1u32;
    let mut raw_pos = 0usize;
    for blk in 0..blocks {
        let blen = (raw - raw_pos).min(65535);
        let final_block = blk + 1 == blocks;
        out.put_idat(&[if final_block { 1 } else { 0 }]);
        out.put_idat(&(blen as u16).to_le_bytes());
        out.put_idat(&(!(blen as u16)).to_le_bytes());
        let mut left = blen;
        while left > 0 {
            let row = raw_pos / row_bytes;
            let off = raw_pos % row_bytes;
            if off == 0 {
                out.put_idat(&[0]); // filter type 0 (None)
                adler = adler32_update(adler, &[0]);
                raw_pos += 1;
                left -= 1;
                continue;
            }
            let take = left.min(row_bytes - off);
            let within = off - 1;
            let mut idx = within / 3;
            let mut chan = within % 3;
            let mut remaining = take;
            while remaining > 0 {
                let p = src[(y + row) * stride + x + idx];
                let rgb = [((p >> 16) & 0xFF) as u8, ((p >> 8) & 0xFF) as u8,
                           (p & 0xFF) as u8];
                let n = remaining.min(3 - chan);
                let slice = &rgb[chan..chan + n];
                out.put_idat(slice);
                adler = adler32_update(adler, slice);
                raw_pos += n;
                left -= n;
                remaining -= n;
                idx += 1;
                chan = 0;
            }
        }
    }
    out.put_idat(&adler.to_be_bytes());
    let crc = !out.idat_crc;
    out.put(&crc.to_be_bytes());
    out.chunk(0, b"IEND", &[]);
    out.ok
}

/// Nearest-neighbour fit of an image inside an area (x, y, w, h), keeping
/// aspect ratio; returns the top-left and size of the drawn rectangle.
pub fn fit_rect(ax: i32, ay: i32, aw: i32, ah: i32, iw: i32, ih: i32)
    -> (i32, i32, i32, i32) {
    if aw <= 0 || ah <= 0 || iw <= 0 || ih <= 0 {
        return (ax, ay, 0, 0);
    }
    /* Must match paint_fit_surface() in nwm.c so the selection overlay
     * lands on the pixels the WM actually drew. */
    let (mut w, mut h) = if (aw as i64) * (ih as i64) > (ah as i64) * (iw as i64) {
        (ah as i64 * iw as i64 / ih as i64, ah as i64)
    } else {
        (aw as i64, aw as i64 * ih as i64 / iw as i64)
    };
    if w < 1 { w = 1; }
    if h < 1 { h = 1; }
    let w = w as i32;
    let h = h as i32;
    (ax + (aw - w) / 2, ay + (ah - h) / 2, w, h)
}

/// Map a client-area point on the fitted preview back to image pixels.
pub fn map_preview_point(px: i32, py: i32, fit: (i32, i32, i32, i32),
                         iw: i32, ih: i32) -> (i32, i32) {
    let (fx, fy, fw, fh) = fit;
    if fw <= 0 || fh <= 0 || iw <= 0 || ih <= 0 {
        return (0, 0);
    }
    let mut x = ((px - fx) as i64 * iw as i64 / fw as i64) as i32;
    let mut y = ((py - fy) as i64 * ih as i64 / fh as i64) as i32;
    if px < fx { x = 0; }
    if py < fy { y = 0; }
    if px >= fx + fw { x = iw - 1; }
    if py >= fy + fh { y = ih - 1; }
    x = x.clamp(0, iw - 1);
    y = y.clamp(0, ih - 1);
    (x, y)
}

/// Normalise a drag between two image points into (x, y, w, h), clipped to
/// the image bounds; w or h is 0 for a click without a drag.
pub fn selection_rect(x0: i32, y0: i32, x1: i32, y1: i32, iw: i32, ih: i32)
    -> (i32, i32, i32, i32) {
    if iw <= 0 || ih <= 0 {
        return (0, 0, 0, 0);
    }
    let ax = x0.min(x1).clamp(0, iw);
    let ay = y0.min(y1).clamp(0, ih);
    let bx = x0.max(x1).clamp(0, iw);
    let by = y0.max(y1).clamp(0, ih);
    (ax, ay, bx - ax, by - ay)
}

/// Count rows of an overlap that differ materially (more than ~1% pixels).
fn overlap_bad_rows(base: &[u32], next: &[u32], w: usize, k: usize) -> usize {
    let mut bad = 0usize;
    let limit = (w / 100).max(1);

    for r in 0..k {
        let a = &base[r * w..(r + 1) * w];
        let b = &next[r * w..(r + 1) * w];
        let mut diff = 0usize;

        // A full row scan is fine: w is a screen width and k is bounded.
        for i in 0..w {
            if (a[i] & 0x00FF_FFFF) != (b[i] & 0x00FF_FFFF) {
                diff += 1;
                if diff > limit {
                    bad += 1;
                    break;
                }
            }
        }
    }
    bad
}

/// Find the largest suffix of the base image (height `base_h`) that equals
/// the prefix of the next frame (height `next_h`). Returns the overlap in
/// rows, requiring at least 8 rows. An overlap of `next_h` means the frame
/// is identical to the bottom of the base (`Stitch::NoChange`).
pub fn find_overlap(base: &[u32], w: usize, base_h: usize, next: &[u32],
                    next_h: usize) -> Option<usize> {
    if w == 0 || base_h == 0 || next_h <= 1 || base.len() < w * base_h ||
        next.len() < w * next_h {
        return None;
    }
    let max_k = base_h.min(next_h);
    let min_k = 8usize.min(max_k);
    if max_k < min_k || max_k == 0 {
        return None;
    }
    let base_tail = &base[(base_h - max_k) * w..base_h * w];
    // Try large overlaps first (small scroll step); a few changed rows (a
    // clock tick, caret blink) are tolerated.
    let mut k = max_k;
    while k >= min_k {
        let next_head = &next[..k * w];
        let base_window = &base_tail[(max_k - k) * w..];
        let bad = overlap_bad_rows(base_window, next_head, w, k);
        let allowed_bad = (k / 50).max(1);
        if bad <= allowed_bad {
            return Some(k);
        }
        if k == min_k {
            break;
        }
        k -= 1;
    }
    None
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Stitch {
    /// Appended `n` new rows to the bottom of the image.
    Added(usize),
    /// Every row of the new frame already matched; nothing changed.
    NoChange,
    /// No trustworthy overlap; the caller should ask for a smaller scroll.
    NoOverlap,
    /// The stitched image would exceed the buffer capacity.
    Full,
}

/// Append `next_h` rows of `next` to `base`, trimming the overlapping top
/// rows. `*base_h` is updated. `base` must hold at least `cap_rows * w`
/// pixels; `next` must hold `next_h * w`.
pub fn stitch(base: &mut [u32], w: usize, cap_rows: usize, base_h: &mut usize,
              next: &[u32], next_h: usize) -> Stitch {
    if w == 0 || next_h == 0 || base.len() < w * cap_rows ||
        next.len() < w * next_h {
        return Stitch::NoOverlap;
    }
    if *base_h == 0 {
        if next_h > cap_rows {
            return Stitch::Full;
        }
        base[..next_h * w].copy_from_slice(&next[..next_h * w]);
        *base_h = next_h;
        return Stitch::Added(next_h);
    }
    let Some(k) = find_overlap(base, w, *base_h, next, next_h) else {
        return Stitch::NoOverlap;
    };
    let added = next_h - k;
    if added == 0 {
        return Stitch::NoChange;
    }
    if *base_h + added > cap_rows {
        return Stitch::Full;
    }
    let dst = *base_h * w;
    base[dst..dst + added * w].copy_from_slice(&next[k * w..next_h * w]);
    *base_h += added;
    Stitch::Added(added)
}
