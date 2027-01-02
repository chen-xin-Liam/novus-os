//! Native PDF document parser for the built-in PDF viewer.
//!
//! Pure byte logic over a caller-owned file image: classic xref tables and
//! PDF 1.5 xref streams (including object streams and Flate predictors),
//! page tree / media boxes / rotation, outlines, ToUnicode CMaps, glyph
//! widths, content-stream text and vector paths, and text extraction for
//! copy.  The viewer renders the parsed page on its own pixel surface and
//! overlays typed text runs through the window manager's font renderer.
//!
//! It uses `alloc` (the pdfview binary supplies a small static heap); the
//! module itself has no OS dependencies and is compiled verbatim by
//! `scripts/pdf-selftest.rs` on the host.

extern crate alloc;

use alloc::collections::{BTreeMap, BTreeSet};
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::inflate;

pub const MAX_PAGES: usize = 512;
pub const MAX_OUTLINE: usize = 128;
const MAX_VALUE_DEPTH: u32 = 32;
const MAX_STREAM_OUT: usize = 16 * 1024 * 1024;

#[derive(Clone, Debug)]
pub enum Value {
    Null,
    Bool(bool),
    Int(i64),
    Real(f32),
    Name(String),
    Str(Vec<u8>),
    Ref(u32, u16),
    Array(Vec<Value>),
    Dict(BTreeMap<String, Value>),
    /// A stream object: dictionary plus the raw byte span in the document.
    Stream { dict: BTreeMap<String, Value>, off: usize, len: usize },
}

impl Value {
    pub fn as_f32(&self) -> Option<f32> {
        match self {
            Value::Int(v) => Some(*v as f32),
            Value::Real(v) => Some(*v),
            _ => None,
        }
    }

    pub fn as_u32(&self) -> Option<u32> {
        match self {
            Value::Int(v) if *v >= 0 => Some(*v as u32),
            _ => None,
        }
    }

    pub fn as_name(&self) -> Option<&str> {
        match self {
            Value::Name(s) => Some(s),
            _ => None,
        }
    }

    pub fn as_dict(&self) -> Option<&BTreeMap<String, Value>> {
        match self {
            Value::Dict(d) => Some(d),
            Value::Stream { dict, .. } => Some(dict),
            _ => None,
        }
    }
}

#[derive(Clone, Copy)]
enum XrefEnt {
    Offset(usize, u16),
    Compressed(u32, u32),
}

#[derive(Clone)]
pub struct Page {
    pub obj: u32,
    /// Crop/media box in PDF user units: [x0, y0, x1, y1].
    pub media: [f32; 4],
    pub rotate: i16,
    contents: Vec<u32>,
    resources: Option<Value>,
}

#[derive(Clone, Debug)]
pub struct Outline {
    pub title: String,
    pub page: usize,
    pub depth: u16,
}

impl Page {
    pub fn width(&self) -> f32 { self.media[2] - self.media[0] }
    pub fn height(&self) -> f32 { self.media[3] - self.media[1] }
    /// Display dimensions after `/Rotate` (90/270 swap width and height).
    pub fn display_size(&self) -> (f32, f32) {
        let r = ((self.rotate % 360) + 360) % 360;
        if r == 90 || r == 270 {
            (self.height(), self.width())
        } else {
            (self.width(), self.height())
        }
    }
}

pub struct PdfDoc<'a> {
    data: &'a [u8],
    xref: BTreeMap<u32, XrefEnt>,
    cache: BTreeMap<u32, Value>,
    objstm: BTreeMap<u32, ObjStm>,
    trailer: BTreeMap<String, Value>,
    pages: Vec<Page>,
    outlines: Vec<Outline>,
    title: String,
}

struct ObjStm {
    data: Vec<u8>,
    first: usize,
    pairs: Vec<(u32, usize)>,
}

// ---------------------------------------------------------------------------
// Object syntax parser
// ---------------------------------------------------------------------------

struct Parser<'a> {
    d: &'a [u8],
    pos: usize,
    depth: u32,
}

fn is_ws(c: u8) -> bool {
    matches!(c, b' ' | b'\t' | b'\r' | b'\n' | 0x0c | 0x00)
}

fn is_delim(c: u8) -> bool {
    matches!(c, b'(' | b')' | b'<' | b'>' | b'[' | b']' | b'{' | b'}' | b'/' | b'%')
}

impl<'a> Parser<'a> {
    fn new(d: &'a [u8], pos: usize) -> Parser<'a> {
        Parser { d, pos, depth: 0 }
    }

    fn skip(&mut self) {
        loop {
            while self.pos < self.d.len() && is_ws(self.d[self.pos]) {
                self.pos += 1;
            }
            if self.pos < self.d.len() && self.d[self.pos] == b'%' {
                while self.pos < self.d.len() && self.d[self.pos] != b'\n' && self.d[self.pos] != b'\r' {
                    self.pos += 1;
                }
                continue;
            }
            break;
        }
    }

    fn peek(&mut self) -> Option<u8> {
        self.skip();
        self.d.get(self.pos).copied()
    }

    fn starts(&mut self, s: &[u8]) -> bool {
        self.skip();
        self.d[self.pos..].starts_with(s)
    }

    fn read_uint(&mut self) -> Option<u64> {
        self.skip();
        let start = self.pos;
        let mut v: u64 = 0;
        while self.pos < self.d.len() && self.d[self.pos].is_ascii_digit() {
            v = v.checked_mul(10)?.checked_add((self.d[self.pos] - b'0') as u64)?;
            self.pos += 1;
        }
        if self.pos == start { None } else { Some(v) }
    }

    fn parse_name(&mut self) -> Result<String, &'static str> {
        self.skip();
        if self.pos >= self.d.len() || self.d[self.pos] != b'/' {
            return Err("bad name");
        }
        self.pos += 1;
        let mut out = Vec::new();
        while self.pos < self.d.len() {
            let c = self.d[self.pos];
            if is_ws(c) || is_delim(c) {
                break;
            }
            if c == b'#' && self.pos + 2 < self.d.len() {
                let hi = hexval(self.d[self.pos + 1]);
                let lo = hexval(self.d[self.pos + 2]);
                if let (Some(hi), Some(lo)) = (hi, lo) {
                    out.push((hi << 4) | lo);
                    self.pos += 3;
                    continue;
                }
            }
            out.push(c);
            self.pos += 1;
        }
        Ok(String::from_utf8_lossy(&out).into_owned())
    }

    fn parse_literal(&mut self) -> Result<Vec<u8>, &'static str> {
        self.pos += 1; /* '(' */
        let mut out = Vec::new();
        let mut depth = 1i32;
        while self.pos < self.d.len() {
            let c = self.d[self.pos];
            self.pos += 1;
            match c {
                b'(' => {
                    depth += 1;
                    out.push(c);
                }
                b')' => {
                    depth -= 1;
                    if depth == 0 {
                        return Ok(out);
                    }
                    out.push(c);
                }
                b'\\' => {
                    if self.pos >= self.d.len() {
                        break;
                    }
                    let e = self.d[self.pos];
                    self.pos += 1;
                    match e {
                        b'n' => out.push(b'\n'),
                        b'r' => out.push(b'\r'),
                        b't' => out.push(b'\t'),
                        b'b' => out.push(8),
                        b'f' => out.push(12),
                        b'(' | b')' | b'\\' => out.push(e),
                        b'\r' => {
                            if self.pos < self.d.len() && self.d[self.pos] == b'\n' {
                                self.pos += 1;
                            }
                        }
                        b'\n' => {}
                        b'0'..=b'7' => {
                            let mut v = (e - b'0') as u32;
                            let mut k = 1;
                            while k < 3 && self.pos < self.d.len()
                                && (b'0'..=b'7').contains(&self.d[self.pos])
                            {
                                v = v * 8 + (self.d[self.pos] - b'0') as u32;
                                self.pos += 1;
                                k += 1;
                            }
                            out.push((v & 0xFF) as u8);
                        }
                        other => out.push(other),
                    }
                }
                _ => out.push(c),
            }
        }
        Err("unterminated string")
    }

    fn parse_hex_string(&mut self) -> Result<Vec<u8>, &'static str> {
        self.pos += 1; /* '<' */
        let mut out = Vec::new();
        let mut hi: Option<u8> = None;
        while self.pos < self.d.len() {
            let c = self.d[self.pos];
            self.pos += 1;
            if c == b'>' {
                if let Some(h) = hi {
                    out.push(h << 4);
                }
                return Ok(out);
            }
            if is_ws(c) {
                continue;
            }
            let v = hexval(c).ok_or("bad hex string")?;
            if let Some(h) = hi.take() {
                out.push((h << 4) | v);
            } else {
                hi = Some(v);
            }
        }
        Err("unterminated hex string")
    }

    fn parse_number_or_ref(&mut self) -> Result<Value, &'static str> {
        self.skip();
        let start = self.pos;
        if self.pos < self.d.len() && (self.d[self.pos] == b'+' || self.d[self.pos] == b'-') {
            self.pos += 1;
        }
        let mut digits = false;
        let mut dot = false;
        while self.pos < self.d.len() {
            let c = self.d[self.pos];
            if c.is_ascii_digit() {
                digits = true;
                self.pos += 1;
            } else if c == b'.' && !dot {
                dot = true;
                self.pos += 1;
            } else {
                break;
            }
        }
        if !digits {
            return Err("bad number");
        }
        let text = core::str::from_utf8(&self.d[start..self.pos]).map_err(|_| "bad number")?;
        if !dot {
            if let Ok(v) = text.parse::<i64>() {
                let save = self.pos;
                if v >= 0 {
                    if let Some(g) = self.read_uint() {
                        let gsave = self.pos;
                        self.skip();
                        if self.pos < self.d.len() && self.d[self.pos] == b'R'
                            && self.pos + 1 < self.d.len()
                            && (is_ws(self.d[self.pos + 1]) || is_delim(self.d[self.pos + 1]))
                        {
                            if g <= u16::MAX as u64 {
                                self.pos += 1;
                                return Ok(Value::Ref(v as u32, g as u16));
                            }
                        }
                        self.pos = gsave;
                    }
                }
                self.pos = save;
                return Ok(Value::Int(v));
            }
        }
        let f = text.parse::<f32>().map_err(|_| "bad real")?;
        Ok(Value::Real(f))
    }

    fn parse_dict_body(&mut self) -> Result<BTreeMap<String, Value>, &'static str> {
        let mut map = BTreeMap::new();
        loop {
            self.skip();
            if self.pos + 1 < self.d.len() && self.d[self.pos] == b'>' && self.d[self.pos + 1] == b'>' {
                self.pos += 2;
                return Ok(map);
            }
            if self.pos >= self.d.len() {
                return Err("unterminated dict");
            }
            if self.d[self.pos] != b'/' {
                /* Tolerate junk until the next key or closing >>. */
                self.pos += 1;
                continue;
            }
            let key = self.parse_name()?;
            let val = self.parse_value()?;
            map.insert(key, val);
        }
    }

    fn parse_value(&mut self) -> Result<Value, &'static str> {
        self.skip();
        if self.pos >= self.d.len() {
            return Err("eof");
        }
        if self.depth >= MAX_VALUE_DEPTH {
            return Err("nesting too deep");
        }
        self.depth += 1;
        let r = self.parse_value_inner();
        self.depth -= 1;
        r
    }

    fn parse_value_inner(&mut self) -> Result<Value, &'static str> {
        self.skip();
        let c = *self.d.get(self.pos).ok_or("eof")?;
        match c {
            b'/' => Ok(Value::Name(self.parse_name()?)),
            b'(' => Ok(Value::Str(self.parse_literal()?)),
            b'<' => {
                if self.pos + 1 < self.d.len() && self.d[self.pos + 1] == b'<' {
                    self.pos += 2;
                    let dict = self.parse_dict_body()?;
                    Ok(Value::Dict(dict))
                } else {
                    Ok(Value::Str(self.parse_hex_string()?))
                }
            }
            b'[' => {
                self.pos += 1;
                let mut arr = Vec::new();
                loop {
                    self.skip();
                    if self.pos >= self.d.len() {
                        return Err("unterminated array");
                    }
                    if self.d[self.pos] == b']' {
                        self.pos += 1;
                        return Ok(Value::Array(arr));
                    }
                    arr.push(self.parse_value()?);
                }
            }
            b'+' | b'-' | b'.' | b'0'..=b'9' => self.parse_number_or_ref(),
            _ => {
                let start = self.pos;
                while self.pos < self.d.len() && !is_ws(self.d[self.pos]) && !is_delim(self.d[self.pos]) {
                    self.pos += 1;
                }
                let w = &self.d[start..self.pos];
                match w {
                    b"true" => Ok(Value::Bool(true)),
                    b"false" => Ok(Value::Bool(false)),
                    b"null" => Ok(Value::Null),
                    _ => Err("unknown keyword"),
                }
            }
        }
    }
}

fn hexval(c: u8) -> Option<u8> {
    match c {
        b'0'..=b'9' => Some(c - b'0'),
        b'a'..=b'f' => Some(c - b'a' + 10),
        b'A'..=b'F' => Some(c - b'A' + 10),
        _ => None,
    }
}

/// Parse `num gen obj <value>` starting at `offset`. Streams keep the raw
/// byte span in the original buffer; `/Length` is used when it is a direct
/// non-negative integer, otherwise `endstream` is located as a fallback.
fn parse_indirect_at(data: &[u8], offset: usize) -> Option<(u32, u16, Value)> {
    let mut p = Parser::new(data, offset);
    let num = p.read_uint()? as u32;
    let gen = p.read_uint()? as u16;
    p.skip();
    if !data[p.pos..].starts_with(b"obj") {
        return None;
    }
    p.pos += 3;
    let v = p.parse_value().ok()?;
    if let Value::Dict(dict) = v {
        let save = p.pos;
        p.skip();
        if data[p.pos..].starts_with(b"stream") {
            let mut q = p.pos + 6;
            if q < data.len() && data[q] == b'\r' {
                q += 1;
                if q < data.len() && data[q] == b'\n' {
                    q += 1;
                }
            } else if q < data.len() && data[q] == b'\n' {
                q += 1;
            }
            let start = q;
            let len = match dict.get("Length") {
                Some(Value::Int(n)) if *n >= 0 && start + *n as usize <= data.len() => *n as usize,
                _ => find_endstream(data, start).unwrap_or(data.len().saturating_sub(start)),
            };
            return Some((num, gen, Value::Stream { dict, off: start, len }));
        }
        p.pos = save;
        return Some((num, gen, Value::Dict(dict)));
    }
    Some((num, gen, v))
}

fn find_endstream(data: &[u8], from: usize) -> Option<usize> {
    let mut i = from;
    while i + 9 <= data.len() {
        if &data[i..i + 9] == b"endstream" {
            let mut e = i;
            if e > from && data[e - 1] == b'\n' {
                e -= 1;
                if e > from && data[e - 1] == b'\r' {
                    e -= 1;
                }
            } else if e > from && data[e - 1] == b'\r' {
                e -= 1;
            }
            return Some(e - from);
        }
        i += 1;
    }
    None
}

// ---------------------------------------------------------------------------
// Stream filters
// ---------------------------------------------------------------------------

fn filter_names(dict: &BTreeMap<String, Value>) -> Vec<String> {
    match dict.get("Filter") {
        Some(Value::Name(n)) => vec![n.clone()],
        Some(Value::Array(a)) => a.iter().filter_map(|v| v.as_name().map(|s| s.to_string())).collect(),
        _ => Vec::new(),
    }
}

#[derive(Clone, Copy)]
struct Predictor {
    predictor: i32,
    columns: usize,
    colors: usize,
    bpc: usize,
}

fn predictor_from(dict: Option<&BTreeMap<String, Value>>) -> Option<Predictor> {
    let d = dict?;
    let predictor = d.get("Predictor").and_then(|v| match v {
        Value::Int(n) => Some(*n as i32),
        _ => None,
    })?;
    if predictor <= 1 {
        return None;
    }
    let get = |k: &str, def: usize| -> usize {
        d.get(k).and_then(|v| match v {
            Value::Int(n) if *n > 0 => Some(*n as usize),
            _ => None,
        }).unwrap_or(def)
    };
    Some(Predictor {
        predictor,
        columns: get("Columns", 1),
        colors: get("Colors", 1),
        bpc: get("BitsPerComponent", 8),
    })
}

fn predictor_parms(dict: &BTreeMap<String, Value>) -> Vec<Option<Predictor>> {
    match dict.get("DecodeParms") {
        Some(Value::Dict(d)) => vec![predictor_from(Some(d))],
        Some(Value::Array(a)) => a.iter().map(|v| {
            match v {
                Value::Dict(d) => predictor_from(Some(d)),
                _ => None,
            }
        }).collect(),
        _ => Vec::new(),
    }
}

fn apply_predictor(data: Vec<u8>, p: Predictor) -> Option<Vec<u8>> {
    if p.predictor == 2 {
        /* TIFF predictor 2, 8-bit components. */
        if p.bpc != 8 { return None; }
        let row_len = (p.columns * p.colors * p.bpc + 7) / 8;
        let mut out = data;
        if row_len == 0 { return Some(out); }
        let mut y = 0;
        while y * row_len < out.len() {
            for x in p.colors..row_len.min(out.len() - y * row_len) {
                let idx = y * row_len + x;
                out[idx] = out[idx].wrapping_add(out[idx - p.colors]);
            }
            y += 1;
        }
        return Some(out);
    }
    if !(10..=15).contains(&p.predictor) {
        return Some(data);
    }
    let row_len = (p.columns * p.colors * p.bpc + 7) / 8;
    if row_len == 0 { return Some(data); }
    let bpp = ((p.colors * p.bpc + 7) / 8).max(1);
    let in_row = row_len + 1;
    let rows = data.len() / in_row;
    let mut out = vec![0u8; rows * row_len];
    let mut prev = vec![0u8; row_len];
    for r in 0..rows {
        let ft = data[r * in_row];
        let src = &data[r * in_row + 1..r * in_row + 1 + row_len];
        let dst = &mut out[r * row_len..(r + 1) * row_len];
        for i in 0..row_len {
            let left = if i >= bpp { dst[i - bpp] } else { 0 };
            let up = prev[i];
            let ul = if i >= bpp { prev[i - bpp] } else { 0 };
            dst[i] = match ft {
                0 => src[i],
                1 => src[i].wrapping_add(left),
                2 => src[i].wrapping_add(up),
                3 => src[i].wrapping_add(((left as u16 + up as u16) / 2) as u8),
                4 => {
                    let pa = (up as i32 - ul as i32).abs();
                    let pb = (left as i32 - ul as i32).abs();
                    let pc = (left as i32 + up as i32 - 2 * ul as i32).abs();
                    let pred = if pa <= pb && pa <= pc { left } else if pb <= pc { up } else { ul };
                    src[i].wrapping_add(pred)
                }
                _ => return None,
            };
        }
        prev.copy_from_slice(dst);
    }
    Some(out)
}

fn inflate_bytes(data: &[u8]) -> Option<Vec<u8>> {
    let mut cap = 64 * 1024usize;
    loop {
        let mut out = vec![0u8; cap];
        if let Some(n) = inflate::zlib_inflate(data, &mut out) {
            out.truncate(n);
            return Some(out);
        }
        if let Some(n) = inflate::inflate_raw(data, &mut out) {
            out.truncate(n);
            return Some(out);
        }
        if cap >= MAX_STREAM_OUT {
            return None;
        }
        cap = (cap * 2).min(MAX_STREAM_OUT);
    }
}

fn ascii_hex_decode(data: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let mut hi: Option<u8> = None;
    for &c in data {
        if c == b'>' { break; }
        if is_ws(c) { continue; }
        let v = hexval(c)?;
        if let Some(h) = hi.take() { out.push((h << 4) | v); } else { hi = Some(v); }
    }
    if let Some(h) = hi { out.push(h << 4); }
    Some(out)
}

fn ascii85_decode(data: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let mut grp = [0u32; 5];
    let mut n = 0usize;
    for &c in data {
        if is_ws(c) { continue; }
        if c == b'~' { break; }
        if c == b'z' && n == 0 {
            out.extend_from_slice(&[0, 0, 0, 0]);
            continue;
        }
        if !(33..=117).contains(&c) { return None; }
        grp[n] = (c - 33) as u32;
        n += 1;
        if n == 5 {
            let mut v = 0u32;
            for &g in &grp { v = v.checked_mul(85)?.checked_add(g)?; }
            out.extend_from_slice(&v.to_be_bytes());
            n = 0;
        }
    }
    if n > 0 {
        if n == 1 { return None; }
        for i in n..5 { grp[i] = 84; }
        let mut v = 0u32;
        for &g in &grp { v = v.checked_mul(85)?.checked_add(g)?; }
        let b = v.to_be_bytes();
        out.extend_from_slice(&b[..n - 1]);
    }
    Some(out)
}

fn run_length_decode(data: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let mut i = 0;
    while i < data.len() {
        let n = data[i];
        i += 1;
        if n == 128 { break; }
        if n < 128 {
            let len = n as usize + 1;
            if i + len > data.len() { return None; }
            out.extend_from_slice(&data[i..i + len]);
            i += len;
        } else {
            if i >= data.len() { return None; }
            let len = 257 - n as usize;
            out.resize(out.len() + len, data[i]);
            i += 1;
        }
    }
    Some(out)
}

fn decode_filters(raw: &[u8], filters: &[String], parms: &[Option<Predictor>]) -> Option<Vec<u8>> {
    let mut cur = raw.to_vec();
    for (i, f) in filters.iter().enumerate() {
        cur = match f.as_str() {
            "FlateDecode" | "Fl" => inflate_bytes(&cur)?,
            "ASCIIHexDecode" | "AHx" => ascii_hex_decode(&cur)?,
            "ASCII85Decode" | "A85" => ascii85_decode(&cur)?,
            "RunLengthDecode" | "RL" => run_length_decode(&cur)?,
            "Crypt" => cur,
            _ => return None,
        };
        if let Some(p) = parms.get(i).and_then(|x| *x) {
            cur = apply_predictor(cur, p)?;
        }
    }
    Some(cur)
}

fn decode_stream_standalone(dict: &BTreeMap<String, Value>, raw: &[u8]) -> Option<Vec<u8>> {
    let filters = filter_names(dict);
    let parms = predictor_parms(dict);
    decode_filters(raw, &filters, &parms)
}

// ---------------------------------------------------------------------------
// Xref and document loading
// ---------------------------------------------------------------------------

fn find_startxref(data: &[u8]) -> Option<usize> {
    let key = b"startxref";
    let mut found = None;
    let mut i = 0;
    while i + key.len() <= data.len() {
        if &data[i..i + key.len()] == key {
            found = Some(i);
        }
        i += 1;
    }
    let at = found?;
    let mut p = Parser::new(data, at + key.len());
    p.read_uint().map(|v| v as usize)
}

fn parse_xref_at(data: &[u8], off: usize, xref: &mut BTreeMap<u32, XrefEnt>, trailer: &mut BTreeMap<String, Value>) -> Option<usize> {
    let mut p = Parser::new(data, off);
    p.skip();
    if data[p.pos..].starts_with(b"xref") {
        p.pos += 4;
        let mut cur_prev: Option<i64> = None;
        loop {
            p.skip();
            if data[p.pos..].starts_with(b"trailer") {
                p.pos += 7;
                if let Ok(Value::Dict(d)) = p.parse_value() {
                    if let Some(Value::Int(prev)) = d.get("Prev") {
                        cur_prev = Some(*prev);
                    }
                    for (k, v) in d {
                        if k == "Prev" { continue; }
                        trailer.entry(k).or_insert(v);
                    }
                }
                break;
            }
            let first = p.read_uint()? as u32;
            let count = p.read_uint()? as u32;
            if count > 100000 { return None; }
            for i in 0..count {
                let offset = p.read_uint()? as usize;
                let gen = p.read_uint()? as u16;
                p.skip();
                let kind = *data.get(p.pos)?;
                if kind != b'n' && kind != b'f' { return None; }
                while p.pos < data.len() && !is_ws(data[p.pos]) { p.pos += 1; }
                if kind == b'n' {
                    xref.entry(first + i).or_insert(XrefEnt::Offset(offset, gen));
                }
            }
        }
        return cur_prev.map(|v| v as usize);
    }
    let (_num, _gen, v) = parse_indirect_at(data, off)?;
    let Value::Stream { dict, off: so, len: sl } = v else { return None };
    if dict.get("Type").and_then(|v| v.as_name()) != Some("XRef") { return None; }
    let cur_prev: Option<i64> = match dict.get("Prev") {
        Some(Value::Int(prev)) => Some(*prev),
        _ => None,
    };
    let w: Vec<usize> = match dict.get("W") {
        Some(Value::Array(a)) => a.iter().filter_map(|v| v.as_u32().map(|x| x as usize)).collect(),
        _ => return None,
    };
    if w.len() != 3 { return None; }
    let size = dict.get("Size").and_then(|v| v.as_u32()).unwrap_or(0) as u32;
    let index: Vec<u32> = match dict.get("Index") {
        Some(Value::Array(a)) => a.iter().filter_map(|v| v.as_u32()).collect(),
        _ => vec![0, size],
    };
    let raw = data.get(so..so + sl)?;
    let decoded = decode_stream_standalone(&dict, raw)?;
    let mut pos = 0usize;
    for r in index.chunks_exact(2) {
        let start = r[0];
        let count = r[1];
        for i in 0..count {
            let mut fields = [0u64; 3];
            for (k, &width) in w.iter().enumerate() {
                if width > 8 || pos + width > decoded.len() { return None; }
                let mut v = 0u64;
                for _ in 0..width {
                    v = (v << 8) | decoded[pos] as u64;
                    pos += 1;
                }
                fields[k] = v;
            }
            let ty = if w[0] == 0 { 1 } else { fields[0] };
            match ty {
                1 => {
                    xref.entry(start + i).or_insert(XrefEnt::Offset(fields[1] as usize, fields[2] as u16));
                }
                2 => {
                    xref.entry(start + i).or_insert(XrefEnt::Compressed(fields[1] as u32, fields[2] as u32));
                }
                _ => {}
            }
        }
    }
    for (k, v) in dict {
        if k != "Length" && k != "Filter" && k != "DecodeParms" && k != "W" && k != "Index" && k != "Prev" {
            trailer.entry(k).or_insert(v);
        }
    }
    cur_prev.map(|v| v as usize)
}

fn scan_objects(data: &[u8], xref: &mut BTreeMap<u32, XrefEnt>, trailer: &mut BTreeMap<String, Value>) {
    /* Recovery scan for files with a broken or missing xref. Look for the
     * `obj` keyword, walk backwards over `gen` and `num`, then validate by
     * parsing the object. This can produce false hits inside streams, so an
     * existing xref entry always wins. */
    let mut i = 0usize;
    let mut found = 0usize;
    while i + 3 <= data.len() && found < 16384 {
        if &data[i..i + 3] == b"obj" && (i == 0 || is_ws(data[i - 1]) || is_delim(data[i - 1])) {
            let mut q = i;
            /* skip whitespace before obj */
            while q > 0 && is_ws(data[q - 1]) { q -= 1; }
            let gen_end = q;
            while q > 0 && data[q - 1].is_ascii_digit() { q -= 1; }
            let gen_start = q;
            while q > 0 && is_ws(data[q - 1]) { q -= 1; }
            let num_end = q;
            while q > 0 && data[q - 1].is_ascii_digit() { q -= 1; }
            let num_start = q;
            if num_start < num_end && gen_start < gen_end {
                if let Ok(ns) = core::str::from_utf8(&data[num_start..num_end]) {
                    if let Ok(num) = ns.parse::<u32>() {
                        if let Some((n, g, v)) = parse_indirect_at(data, num_start) {
                            if n == num {
                                xref.entry(num).or_insert(XrefEnt::Offset(num_start, g));
                                if let Some(d) = v.as_dict() {
                                    if d.get("Type").and_then(|x| x.as_name()) == Some("Catalog") {
                                        if !trailer.contains_key("Root") {
                                            trailer.insert("Root".to_string(), Value::Ref(num, g));
                                        }
                                    }
                                    if let Some(Value::Ref(rn, rg)) = d.get("Root") {
                                        trailer.entry("Root".to_string()).or_insert(Value::Ref(*rn, *rg));
                                    }
                                }
                                found += 1;
                            }
                        }
                    }
                }
            }
        }
        i += 1;
    }
}

fn decode_pdf_text(v: &Value) -> String {
    match v {
        Value::Str(b) => decode_pdf_string(b),
        Value::Name(n) => n.clone(),
        _ => String::new(),
    }
}

/// Decode a PDF text string: UTF-16BE with BOM, UTF-8 with BOM, or
/// PDFDocEncoding (approximated by Latin-1 plus the common 0x80..0x9F map).
pub fn decode_pdf_string(b: &[u8]) -> String {
    if b.len() >= 2 && b[0] == 0xFE && b[1] == 0xFF {
        return decode_utf16be(&b[2..]);
    }
    if b.len() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF {
        return String::from_utf8_lossy(&b[3..]).into_owned();
    }
    let mut s = String::new();
    for &c in b {
        s.push(byte_to_char(c));
    }
    s
}

fn byte_to_char(c: u8) -> char {
    match c {
        0x80 => '\u{2022}', 0x81 => '\u{2022}', 0x82 => '\u{201A}', 0x83 => '\u{0192}',
        0x84 => '\u{201E}', 0x85 => '\u{2026}', 0x86 => '\u{2020}', 0x87 => '\u{2021}',
        0x88 => '\u{02C6}', 0x89 => '\u{2030}', 0x8A => '\u{0160}', 0x8B => '\u{2039}',
        0x8C => '\u{0152}', 0x8D => '\u{2022}', 0x8E => '\u{017D}', 0x8F => '\u{2022}',
        0x90 => '\u{2022}', 0x91 => '\u{2018}', 0x92 => '\u{2019}', 0x93 => '\u{201C}',
        0x94 => '\u{201D}', 0x95 => '\u{2022}', 0x96 => '\u{2013}', 0x97 => '\u{2014}',
        0x98 => '\u{02DC}', 0x99 => '\u{2122}', 0x9A => '\u{0161}', 0x9B => '\u{203A}',
        0x9C => '\u{0153}', 0x9D => '\u{2022}', 0x9E => '\u{017E}', 0x9F => '\u{0178}',
        _ => char::from_u32(c as u32).unwrap_or('\u{FFFD}'),
    }
}

fn decode_utf16be(b: &[u8]) -> String {
    let mut units = Vec::new();
    let mut i = 0;
    while i + 1 < b.len() {
        units.push(((b[i] as u16) << 8) | b[i + 1] as u16);
        i += 2;
    }
    let mut s = String::new();
    for ch in char::decode_utf16(units.into_iter()) {
        s.push(ch.unwrap_or('\u{FFFD}'));
    }
    s
}

impl<'a> PdfDoc<'a> {
    pub fn open(data: &'a [u8]) -> Result<PdfDoc<'a>, &'static str> {
        if data.len() < 8 || !data.windows(5).take(1024).any(|w| w == b"%PDF-") {
            return Err("Not a PDF document");
        }
        let mut xref: BTreeMap<u32, XrefEnt> = BTreeMap::new();
        let mut trailer: BTreeMap<String, Value> = BTreeMap::new();
        if let Some(start) = find_startxref(data) {
            let mut off = start;
            let mut seen = BTreeSet::new();
            for _ in 0..32 {
                if off == 0 || !seen.insert(off) { break; }
                match parse_xref_at(data, off, &mut xref, &mut trailer) {
                    Some(prev) => off = prev,
                    None => break,
                }
            }
            /* Hybrid-reference files keep the modern xref stream at
             * /XRefStm inside a classic trailer. */
            if let Some(Value::Int(stm)) = trailer.get("XRefStm").cloned() {
                let _ = parse_xref_at(data, stm as usize, &mut xref, &mut trailer);
            }
        }
        let mut root = trailer.get("Root").cloned();
        if xref.is_empty() || root.is_none() {
            scan_objects(data, &mut xref, &mut trailer);
            if root.is_none() {
                root = trailer.get("Root").cloned();
            }
        }
        let mut doc = PdfDoc {
            data,
            xref,
            cache: BTreeMap::new(),
            objstm: BTreeMap::new(),
            trailer,
            pages: Vec::new(),
            outlines: Vec::new(),
            title: String::new(),
        };
        if root.is_none() {
            /* Last resort: find the catalog by resolving scanned objects. */
            let nums: Vec<u32> = doc.xref.keys().copied().take(512).collect();
            for n in nums {
                if let Some(v) = doc.resolve(n) {
                    if v.as_dict().and_then(|d| d.get("Type")).and_then(|t| t.as_name()) == Some("Catalog") {
                        root = Some(Value::Ref(n, 0));
                        break;
                    }
                }
            }
        }
        let root_ref = root.ok_or("Missing document catalog")?;
        let catalog = match root_ref {
            Value::Ref(n, _) => doc.resolve(n).ok_or("Missing catalog object")?,
            other => other,
        };
        let cat_dict = catalog.as_dict().ok_or("Bad catalog")?.clone();
        if let Some(info) = doc.trailer.get("Info").cloned() {
            let info_val = match info {
                Value::Ref(n, _) => doc.resolve(n),
                other => Some(other),
            };
            if let Some(d) = info_val.as_ref().and_then(|v| v.as_dict()) {
                if let Some(t) = d.get("Title") {
                    doc.title = decode_pdf_text(t);
                }
            }
        }
        if let Some(pages) = cat_dict.get("Pages").cloned() {
            let mut seen = BTreeSet::new();
            doc.walk_pages(&pages, None, None, 0, &mut seen);
        }
        if doc.pages.is_empty() {
            return Err("PDF has no pages");
        }
        doc.load_outlines(&cat_dict);
        Ok(doc)
    }

    pub fn data(&self) -> &'a [u8] { self.data }
    pub fn page_count(&self) -> usize { self.pages.len() }
    pub fn page(&self, i: usize) -> Option<&Page> { self.pages.get(i) }
    pub fn outline(&self) -> &[Outline] { &self.outlines }
    pub fn title(&self) -> &str { &self.title }

    fn resolve(&mut self, num: u32) -> Option<Value> {
        if let Some(v) = self.cache.get(&num) {
            return Some(v.clone());
        }
        let ent = self.xref.get(&num).copied()?;
        let val = match ent {
            XrefEnt::Offset(off, _) => {
                let (_, _, v) = parse_indirect_at(self.data, off)?;
                v
            }
            XrefEnt::Compressed(stm, idx) => {
                if !self.objstm.contains_key(&stm) {
                    let stm_val = self.resolve(stm)?;
                    let Value::Stream { dict, off, len } = stm_val else { return None };
                    let raw = self.data.get(off..off + len)?;
                    let decoded = self.decode_stream_parts(&dict, raw)?;
                    let first = dict.get("First").and_then(|v| v.as_u32()).unwrap_or(0) as usize;
                    let n = dict.get("N").and_then(|v| v.as_u32()).unwrap_or(0) as usize;
                    let mut p = Parser::new(&decoded, 0);
                    let mut pairs = Vec::new();
                    for _ in 0..n {
                        let on = p.read_uint()? as u32;
                        let oo = p.read_uint()? as usize;
                        pairs.push((on, oo));
                    }
                    self.objstm.insert(stm, ObjStm { data: decoded, first, pairs });
                }
                let os = self.objstm.get(&stm)?;
                let (_, rel) = *os.pairs.get(idx as usize)?;
                let start = os.first.checked_add(rel)?;
                let mut p = Parser::new(&os.data, start);
                p.parse_value().ok()?
            }
        };
        self.cache.insert(num, val.clone());
        Some(val)
    }

    fn resolve_value(&mut self, v: &Value) -> Option<Value> {
        match v {
            Value::Ref(n, _) => self.resolve(*n),
            other => Some(other.clone()),
        }
    }

    fn dict_get(&mut self, dict: &BTreeMap<String, Value>, key: &str) -> Option<Value> {
        let v = dict.get(key)?.clone();
        self.resolve_value(&v)
    }

    fn decode_stream_parts(&mut self, dict: &BTreeMap<String, Value>, raw: &[u8]) -> Option<Vec<u8>> {
        let mut filters = Vec::new();
        if let Some(fv) = dict.get("Filter").cloned() {
            let fv = match fv { Value::Ref(n, _) => self.resolve(n)?, v => v };
            match fv {
                Value::Name(n) => filters.push(n),
                Value::Array(a) => {
                    for item in a {
                        let item = match item { Value::Ref(n, _) => self.resolve(n)?, v => v };
                        if let Some(n) = item.as_name() { filters.push(n.to_string()); }
                    }
                }
                _ => {}
            }
        }
        let mut parms: Vec<Option<Predictor>> = Vec::new();
        if let Some(pv) = dict.get("DecodeParms").cloned() {
            let pv = match pv { Value::Ref(n, _) => self.resolve(n)?, v => v };
            match pv {
                Value::Dict(d) => parms.push(predictor_from(Some(&d))),
                Value::Array(a) => {
                    for item in a {
                        let item = match item { Value::Ref(n, _) => self.resolve(n)?, v => v };
                        parms.push(match item {
                            Value::Dict(d) => predictor_from(Some(&d)),
                            _ => None,
                        });
                    }
                }
                _ => {}
            }
        }
        decode_filters(raw, &filters, &parms)
    }

    fn stream_bytes(&mut self, v: &Value) -> Option<Vec<u8>> {
        let Value::Stream { dict, off, len } = v else { return None };
        let raw = self.data.get(*off..off.checked_add(*len)?)?;
        let dict = dict.clone();
        self.decode_stream_parts(&dict, raw)
    }

    fn walk_pages(&mut self, node_v: &Value, inh_media: Option<[f32; 4]>, inh_res: Option<Value>, depth: u32, seen: &mut BTreeSet<u32>) {
        if depth > 32 || self.pages.len() >= MAX_PAGES { return; }
        let (obj_num, value) = match node_v {
            Value::Ref(n, _) => {
                if !seen.insert(*n) { return; }
                match self.resolve(*n) { Some(v) => (*n, v), None => return }
            }
            other => (0, other.clone()),
        };
        let Some(dict) = value.as_dict().map(|d| d.clone()) else { return };
        let ty = dict.get("Type").and_then(|v| v.as_name()).unwrap_or("");
        let media = self.parse_box(&dict, "CropBox")
            .or_else(|| self.parse_box(&dict, "MediaBox"))
            .or(inh_media)
            .unwrap_or([0.0, 0.0, 612.0, 792.0]);
        let res = dict.get("Resources").cloned().map(|v| self.resolve_value(&v))
            .unwrap_or_else(|| inh_res.clone());
        let rot = dict.get("Rotate").and_then(|v| match v {
            Value::Int(n) => Some(*n as i16),
            _ => None,
        }).or_else(|| {
            /* inherited Rotate is rare; pages usually carry their own */
            None
        }).unwrap_or(0);
        if ty == "Pages" || dict.contains_key("Kids") {
            if let Some(Value::Array(kids)) = dict.get("Kids").cloned() {
                for k in kids {
                    self.walk_pages(&k, Some(media), res.clone(), depth + 1, seen);
                    if self.pages.len() >= MAX_PAGES { break; }
                }
            }
            return;
        }
        let mut contents = Vec::new();
        if let Some(cv) = dict.get("Contents").cloned() {
            match cv {
                Value::Ref(n, _) => contents.push(n),
                Value::Array(a) => {
                    for item in a {
                        if let Value::Ref(n, _) = item { contents.push(n); }
                    }
                }
                _ => {}
            }
        }
        self.pages.push(Page { obj: obj_num, media, rotate: rot, contents, resources: res });
    }

    fn parse_box(&mut self, dict: &BTreeMap<String, Value>, key: &str) -> Option<[f32; 4]> {
        let v = self.dict_get(dict, key)?;
        let Value::Array(a) = v else { return None };
        if a.len() < 4 { return None; }
        let x0 = a[0].as_f32()?;
        let y0 = a[1].as_f32()?;
        let x1 = a[2].as_f32()?;
        let y1 = a[3].as_f32()?;
        Some([x0.min(x1), y0.min(y1), x0.max(x1), y0.max(y1)])
    }

    fn load_outlines(&mut self, cat: &BTreeMap<String, Value>) {
        let Some(Value::Ref(outlines_num, _)) = cat.get("Outlines").cloned() else { return };
        let Some(Value::Dict(out)) = self.resolve(outlines_num) else { return };
        let Some(first) = out.get("First").cloned() else { return };
        let page_by_obj: BTreeMap<u32, usize> = self.pages.iter().enumerate()
            .map(|(i, p)| (p.obj, i)).collect();
        let mut seen = BTreeSet::new();
        self.walk_outline(&first, 0, &page_by_obj, &mut seen);
    }

    fn walk_outline(&mut self, item_v: &Value, depth: u16, page_by_obj: &BTreeMap<u32, usize>, seen: &mut BTreeSet<u32>) {
        let mut cur = Some(item_v.clone());
        while let Some(v) = cur {
            if self.outlines.len() >= MAX_OUTLINE || depth > 8 { break; }
            let (num, val) = match v {
                Value::Ref(n, _) => {
                    if !seen.insert(n) { break; }
                    match self.resolve(n) { Some(val) => (n, val), None => break }
                }
                other => (0, other),
            };
            let _ = num;
            let Some(dict) = val.as_dict().map(|d| d.clone()) else { break };
            let title = dict.get("Title").map(decode_pdf_text).unwrap_or_default();
            let page = self.outline_dest_page(&dict, page_by_obj).unwrap_or(0);
            self.outlines.push(Outline { title, page, depth });
            if let Some(child) = dict.get("First").cloned() {
                self.walk_outline(&child, depth + 1, page_by_obj, seen);
            }
            cur = dict.get("Next").cloned();
        }
    }

    fn outline_dest_page(&mut self, dict: &BTreeMap<String, Value>, page_by_obj: &BTreeMap<u32, usize>) -> Option<usize> {
        let dest = if let Some(d) = dict.get("Dest").cloned() {
            Some(d)
        } else if let Some(a) = dict.get("A").cloned() {
            let a = self.resolve_value(&a)?;
            let ad = a.as_dict()?;
            if ad.get("S").and_then(|v| v.as_name()) == Some("GoTo") {
                ad.get("D").cloned()
            } else {
                None
            }
        } else {
            None
        }?;
        self.dest_value_page(&dest, page_by_obj, 0)
    }

    fn dest_value_page(&mut self, dest: &Value, page_by_obj: &BTreeMap<u32, usize>, depth: u32) -> Option<usize> {
        if depth > 4 { return None; }
        match self.resolve_value(dest)? {
            Value::Array(a) => match a.first()? {
                Value::Ref(n, _) => page_by_obj.get(n).copied(),
                Value::Int(i) if *i >= 0 => Some(*i as usize),
                _ => None,
            },
            Value::Name(name) => self.named_dest_page(&name, page_by_obj, depth + 1),
            Value::Str(bytes) => {
                let name = String::from_utf8_lossy(&bytes).into_owned();
                self.named_dest_page(&name, page_by_obj, depth + 1)
            }
            _ => None,
        }
    }

    fn named_dest_page(&mut self, name: &str, page_by_obj: &BTreeMap<u32, usize>, depth: u32) -> Option<usize> {
        /* Catalog /Dests dictionary (PDF 1.1) and /Names /Dests name tree. */
        let Some(root) = self.trailer.get("Root").cloned() else { return None };
        let root = match root { Value::Ref(n, _) => self.resolve(n)?, v => v };
        let rd = root.as_dict()?.clone();
        if let Some(dests) = rd.get("Dests").cloned() {
            let dests = self.resolve_value(&dests)?;
            if let Some(d) = dests.as_dict() {
                if let Some(v) = d.get(name).cloned() {
                    return self.dest_value_page(&v, page_by_obj, depth + 1);
                }
            }
        }
        if let Some(names) = rd.get("Names").cloned() {
            let names = self.resolve_value(&names)?;
            if let Some(d) = names.as_dict() {
                if let Some(tree) = d.get("Dests").cloned() {
                    if let Some(v) = self.name_tree_lookup(&tree, name.as_bytes(), depth + 1) {
                        return self.dest_value_page(&v, page_by_obj, depth + 1);
                    }
                }
            }
        }
        None
    }

    fn name_tree_lookup(&mut self, node: &Value, key: &[u8], depth: u32) -> Option<Value> {
        if depth > 8 { return None; }
        let node = self.resolve_value(node)?;
        let d = node.as_dict()?.clone();
        if let Some(Value::Array(names)) = d.get("Names").cloned() {
            let mut i = 0;
            while i + 1 < names.len() {
                let k = match &names[i] { Value::Str(b) => b.clone(), _ => Vec::new() };
                if k == key { return Some(names[i + 1].clone()); }
                i += 2;
            }
        }
        if let Some(Value::Array(kids)) = d.get("Kids").cloned() {
            for k in kids {
                if let Some(v) = self.name_tree_lookup(&k, key, depth + 1) { return Some(v); }
            }
        }
        None
    }
}

// ---------------------------------------------------------------------------
// Page content (text, vector paths, images)
// ---------------------------------------------------------------------------

#[derive(Clone, Debug)]
pub struct TextItem {
    /// Baseline origin and size in page points (origin top-left, y down).
    pub x: f32,
    pub y: f32,
    pub size: f32,
    pub width: f32,
    pub color: u32,
    pub text: String,
    pub invisible: bool,
}

impl TextItem {
    /// Selection rectangle in page points.
    pub fn rect(&self) -> [f32; 4] {
        let asc = self.size * 0.88;
        let desc = self.size * 0.24;
        [self.x, self.y - asc, self.x + self.width.max(1.0), self.y + desc]
    }
}

#[derive(Clone, Debug)]
pub struct SubPath {
    pub pts: Vec<[f32; 2]>,
    pub closed: bool,
}

#[derive(Clone, Debug)]
pub struct PathItem {
    pub subpaths: Vec<SubPath>,
    pub fill: Option<u32>,
    pub stroke: Option<u32>,
    pub width: f32,
}

#[derive(Clone, Debug)]
pub struct ImageItem {
    pub x: f32,
    pub y: f32,
    pub w: f32,
    pub h: f32,
    pub px_w: u32,
    pub px_h: u32,
    pub gray: bool,
    pub data: Vec<u8>,
}

#[derive(Default)]
pub struct PageContent {
    pub texts: Vec<TextItem>,
    pub paths: Vec<PathItem>,
    pub images: Vec<ImageItem>,
}

impl PageContent {
    pub fn text_all(&self) -> String {
        let mut out = String::new();
        let mut order: Vec<usize> = (0..self.texts.len()).collect();
        order.sort_by(|&a, &b| {
            let ta = &self.texts[a];
            let tb = &self.texts[b];
            let ya = ta.y;
            let yb = tb.y;
            if (ya - yb).abs() > 2.0 {
                ya.partial_cmp(&yb).unwrap_or(core::cmp::Ordering::Equal)
            } else {
                ta.x.partial_cmp(&tb.x).unwrap_or(core::cmp::Ordering::Equal)
            }
        });
        let mut last_y: Option<f32> = None;
        let mut last_x1: f32 = 0.0;
        let mut last_size: f32 = 10.0;
        for idx in order {
            let t = &self.texts[idx];
            if t.invisible && t.text.trim().is_empty() { continue; }
            if let Some(ly) = last_y {
                if (t.y - ly).abs() > (last_size.max(t.size) * 0.45).max(3.0) {
                    if !out.ends_with('\n') { out.push('\n'); }
                    last_x1 = t.x;
                } else if t.x - last_x1 > last_size.max(t.size) * 0.22 {
                    if !out.ends_with(' ') && !out.ends_with('\n') && !t.text.starts_with(' ')
                        && !t.text.starts_with(|c: char| c == ',' || c == '.' || c == ';' || c == ':' || c == ')' || c == ']')
                    {
                        out.push(' ');
                    }
                }
            }
            out.push_str(&t.text);
            last_y = Some(t.y);
            last_x1 = t.x + t.width;
            last_size = t.size;
        }
        out
    }
}

// ---------------------------------------------------------------------------
// Fonts, ToUnicode and glyph widths
// ---------------------------------------------------------------------------

#[derive(Clone, Default)]
struct FontInfo {
    two_byte: bool,
    map: BTreeMap<u32, String>,
    widths: Vec<f32>,
    first_char: i32,
    default_width: f32,
    cid_widths: Vec<(u32, u32, f32)>,
    dw: f32,
}

impl FontInfo {
    fn glyph_width(&self, code: u32) -> f32 {
        if self.two_byte {
            for &(lo, hi, w) in self.cid_widths.iter().rev() {
                if code >= lo && code <= hi {
                    return w;
                }
            }
            return if self.dw > 0.0 { self.dw } else { 1000.0 };
        }
        let idx = code as i32 - self.first_char;
        if idx >= 0 && (idx as usize) < self.widths.len() {
            self.widths[idx as usize]
        } else if self.default_width > 0.0 {
            self.default_width
        } else {
            500.0
        }
    }

    fn codes(&self, bytes: &[u8]) -> Vec<(u32, String, f32)> {
        let mut out = Vec::new();
        if self.two_byte {
            let mut i = 0;
            while i < bytes.len() {
                let (code, adv) = if i + 1 < bytes.len() {
                    (((bytes[i] as u32) << 8) | bytes[i + 1] as u32, 2)
                } else {
                    (bytes[i] as u32, 1)
                };
                let text = if let Some(s) = self.map.get(&code) {
                    s.clone()
                } else if (0x20..0x7F).contains(&code) {
                    char::from_u32(code).unwrap_or('?').to_string()
                } else {
                    "?".to_string()
                };
                out.push((code, text, self.glyph_width(code)));
                i += adv;
            }
        } else {
            for &b in bytes {
                let code = b as u32;
                let text = if let Some(s) = self.map.get(&code) {
                    s.clone()
                } else {
                    byte_to_char(b).to_string()
                };
                out.push((code, text, self.glyph_width(code)));
            }
        }
        out
    }
}

enum CMTok {
    Hex(Vec<u8>),
    Word(String),
    LB,
    RB,
}

fn cmap_tokens(data: &[u8]) -> Vec<CMTok> {
    let mut out = Vec::new();
    let mut i = 0;
    while i < data.len() {
        let c = data[i];
        if is_ws(c) {
            i += 1;
        } else if c == b'%' {
            while i < data.len() && data[i] != b'\n' && data[i] != b'\r' { i += 1; }
        } else if c == b'<' {
            i += 1;
            let mut bytes = Vec::new();
            let mut hi: Option<u8> = None;
            while i < data.len() {
                let ch = data[i];
                i += 1;
                if ch == b'>' { break; }
                if is_ws(ch) { continue; }
                if let Some(v) = hexval(ch) {
                    if let Some(h) = hi.take() { bytes.push((h << 4) | v); } else { hi = Some(v); }
                }
            }
            if let Some(h) = hi { bytes.push(h << 4); }
            out.push(CMTok::Hex(bytes));
        } else if c == b'[' {
            i += 1;
            out.push(CMTok::LB);
        } else if c == b']' {
            i += 1;
            out.push(CMTok::RB);
        } else if c == b'/' {
            i += 1;
            while i < data.len() && !is_ws(data[i]) && !is_delim(data[i]) { i += 1; }
        } else {
            let start = i;
            while i < data.len() && !is_ws(data[i]) && !is_delim(data[i]) { i += 1; }
            if i == start { i += 1; continue; }
            if let Ok(s) = core::str::from_utf8(&data[start..i]) {
                out.push(CMTok::Word(s.to_string()));
            }
        }
    }
    out
}

fn hex_code(b: &[u8]) -> u32 {
    let mut v = 0u32;
    for &x in b { v = (v << 8) | x as u32; }
    v
}

fn cmap_dst(dst: &[u8]) -> String {
    if dst.len() >= 2 && dst.len() % 2 == 0 {
        decode_utf16be(dst)
    } else if dst.len() == 1 {
        byte_to_char(dst[0]).to_string()
    } else {
        String::new()
    }
}

fn increment_utf16be(dst: &mut [u8]) {
    if dst.len() >= 2 {
        let mut i = dst.len();
        while i >= 2 {
            let v = ((dst[i - 2] as u16) << 8 | dst[i - 1] as u16).wrapping_add(1);
            dst[i - 2] = (v >> 8) as u8;
            dst[i - 1] = v as u8;
            if v != 0 || i == 2 { break; }
            i -= 2;
        }
    } else if dst.len() == 1 {
        dst[0] = dst[0].wrapping_add(1);
    }
}

fn parse_tounicode(data: &[u8]) -> BTreeMap<u32, String> {
    let toks = cmap_tokens(data);
    let mut map = BTreeMap::new();
    let mut i = 0;
    while i < toks.len() {
        match &toks[i] {
            CMTok::Word(w) if w == "beginbfchar" => {
                i += 1;
                while i + 1 < toks.len() {
                    if let CMTok::Word(w2) = &toks[i] {
                        if w2 == "endbfchar" { i += 1; break; }
                    }
                    if let (CMTok::Hex(src), CMTok::Hex(dst)) = (&toks[i], &toks[i + 1]) {
                        let s = cmap_dst(dst);
                        if !s.is_empty() { map.insert(hex_code(src), s); }
                        i += 2;
                    } else {
                        i += 1;
                    }
                }
            }
            CMTok::Word(w) if w == "beginbfrange" => {
                i += 1;
                while i < toks.len() {
                    if let CMTok::Word(w2) = &toks[i] {
                        if w2 == "endbfrange" { i += 1; break; }
                    }
                    let (lo, hi) = match (&toks[i], toks.get(i + 1)) {
                        (CMTok::Hex(a), Some(CMTok::Hex(b))) => (hex_code(a), hex_code(b)),
                        _ => { i += 1; continue; }
                    };
                    i += 2;
                    match toks.get(i) {
                        Some(CMTok::Hex(dst)) => {
                            let mut cur = dst.clone();
                            let mut code = lo;
                            while code <= hi && map.len() < 65536 {
                                let s = cmap_dst(&cur);
                                if !s.is_empty() { map.insert(code, s); }
                                increment_utf16be(&mut cur);
                                if code == u32::MAX { break; }
                                code += 1;
                            }
                            i += 1;
                        }
                        Some(CMTok::LB) => {
                            i += 1;
                            let mut code = lo;
                            while i < toks.len() {
                                if let CMTok::RB = toks[i] { i += 1; break; }
                                if let CMTok::Hex(dst) = &toks[i] {
                                    if code <= hi {
                                        let s = cmap_dst(dst);
                                        if !s.is_empty() { map.insert(code, s); }
                                    }
                                    code += 1;
                                }
                                i += 1;
                            }
                        }
                        _ => {}
                    }
                }
            }
            _ => i += 1,
        }
    }
    map
}

// ---------------------------------------------------------------------------
// Content stream lexer
// ---------------------------------------------------------------------------

#[derive(Clone, Debug)]
enum Tok {
    Num(f32),
    Str(Vec<u8>),
    Name(String),
    Arr(Vec<Tok>),
    Dict(BTreeMap<String, Tok>),
    Op(String),
}

struct Lex<'a> {
    d: &'a [u8],
    pos: usize,
}

impl<'a> Lex<'a> {
    fn skip(&mut self) {
        loop {
            while self.pos < self.d.len() && is_ws(self.d[self.pos]) { self.pos += 1; }
            if self.pos < self.d.len() && self.d[self.pos] == b'%' {
                while self.pos < self.d.len() && self.d[self.pos] != b'\n' && self.d[self.pos] != b'\r' {
                    self.pos += 1;
                }
                continue;
            }
            break;
        }
    }

    fn next(&mut self, depth: u32) -> Option<Tok> {
        self.skip();
        if self.pos >= self.d.len() { return None; }
        let c = self.d[self.pos];
        match c {
            b'/' => {
                let mut p = Parser::new(self.d, self.pos);
                let name = p.parse_name().ok()?;
                self.pos = p.pos;
                Some(Tok::Name(name))
            }
            b'(' => {
                let mut p = Parser::new(self.d, self.pos);
                let s = p.parse_literal().ok()?;
                self.pos = p.pos;
                Some(Tok::Str(s))
            }
            b'<' => {
                if self.pos + 1 < self.d.len() && self.d[self.pos + 1] == b'<' {
                    self.pos += 2;
                    let mut map = BTreeMap::new();
                    loop {
                        self.skip();
                        if self.pos + 1 < self.d.len() && self.d[self.pos] == b'>' && self.d[self.pos + 1] == b'>' {
                            self.pos += 2;
                            break;
                        }
                        if self.pos >= self.d.len() { break; }
                        if self.d[self.pos] != b'/' { self.pos += 1; continue; }
                        let mut p = Parser::new(self.d, self.pos);
                        let key = p.parse_name().ok()?;
                        self.pos = p.pos;
                        let val = self.next(depth + 1)?;
                        map.insert(key, val);
                    }
                    Some(Tok::Dict(map))
                } else {
                    let mut p = Parser::new(self.d, self.pos);
                    let s = p.parse_hex_string().ok()?;
                    self.pos = p.pos;
                    Some(Tok::Str(s))
                }
            }
            b'[' => {
                self.pos += 1;
                let mut arr = Vec::new();
                if depth > 16 { return None; }
                loop {
                    self.skip();
                    if self.pos >= self.d.len() { break; }
                    if self.d[self.pos] == b']' { self.pos += 1; break; }
                    arr.push(self.next(depth + 1)?);
                }
                Some(Tok::Arr(arr))
            }
            b'+' | b'-' | b'.' | b'0'..=b'9' => {
                let start = self.pos;
                if c == b'+' || c == b'-' { self.pos += 1; }
                let mut dot = false;
                while self.pos < self.d.len() {
                    let ch = self.d[self.pos];
                    if ch.is_ascii_digit() { self.pos += 1; }
                    else if ch == b'.' && !dot { dot = true; self.pos += 1; }
                    else { break; }
                }
                let s = core::str::from_utf8(&self.d[start..self.pos]).ok()?;
                let n = s.parse::<f32>().ok()?;
                Some(Tok::Num(n))
            }
            _ => {
                let start = self.pos;
                while self.pos < self.d.len() && !is_ws(self.d[self.pos]) && !is_delim(self.d[self.pos]) {
                    self.pos += 1;
                }
                if self.pos == start { self.pos += 1; return self.next(depth); }
                let s = core::str::from_utf8(&self.d[start..self.pos]).ok()?;
                Some(Tok::Op(s.to_string()))
            }
        }
    }
}

fn mat_identity() -> [f32; 6] { [1.0, 0.0, 0.0, 1.0, 0.0, 0.0] }

fn mat_mul(a: [f32; 6], b: [f32; 6]) -> [f32; 6] {
    [
        a[0] * b[0] + a[1] * b[2],
        a[0] * b[1] + a[1] * b[3],
        a[2] * b[0] + a[3] * b[2],
        a[2] * b[1] + a[3] * b[3],
        a[4] * b[0] + a[5] * b[2] + b[4],
        a[4] * b[1] + a[5] * b[3] + b[5],
    ]
}

fn mat_apply(m: [f32; 6], x: f32, y: f32) -> (f32, f32) {
    (m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5])
}

fn mat_scale(m: [f32; 6]) -> f32 {
    let sx = m[0].abs().max(m[1].abs());
    let sy = m[2].abs().max(m[3].abs());
    if sx > sy { sx } else { sy }
}

fn rgb_color(r: f32, g: f32, b: f32) -> u32 {
    let cv = |v: f32| -> u32 {
        let x = if !(v > 0.0) { 0.0 } else if v > 1.0 { 1.0 } else { v };
        (x * 255.0 + 0.5) as u32
    };
    (cv(r) << 16) | (cv(g) << 8) | cv(b)
}

fn cmyk_color(c: f32, m: f32, y: f32, k: f32) -> u32 {
    let cl = |v: f32| if !(v > 0.0) { 0.0 } else if v > 1.0 { 1.0 } else { v };
    let (c, m, y, k) = (cl(c), cl(m), cl(y), cl(k));
    rgb_color((1.0 - c) * (1.0 - k), (1.0 - m) * (1.0 - k), (1.0 - y) * (1.0 - k))
}

// ---------------------------------------------------------------------------
// Content parser state
// ---------------------------------------------------------------------------

#[derive(Clone)]
struct GState {
    ctm: [f32; 6],
    fill: u32,
    stroke: u32,
    lw: f32,
    font: Option<String>,
    fs: f32,
    tc: f32,
    tw: f32,
    th: f32,
    tl: f32,
    tr: i32,
    rise: f32,
}

impl Default for GState {
    fn default() -> GState {
        GState {
            ctm: mat_identity(),
            fill: 0x000000,
            stroke: 0x000000,
            lw: 1.0,
            font: None,
            fs: 12.0,
            tc: 0.0,
            tw: 0.0,
            th: 1.0,
            tl: 0.0,
            tr: 0,
            rise: 0.0,
        }
    }
}

#[derive(Default)]
struct PendingPath {
    subpaths: Vec<SubPath>,
    cur: Option<usize>,
    cur_pt: Option<[f32; 2]>,
    start_pt: Option<[f32; 2]>,
}

impl PendingPath {
    fn move_to(&mut self, p: [f32; 2]) {
        self.subpaths.push(SubPath { pts: vec![p], closed: false });
        self.cur = Some(self.subpaths.len() - 1);
        self.cur_pt = Some(p);
        self.start_pt = Some(p);
    }

    fn line_to(&mut self, p: [f32; 2]) {
        if self.cur.is_none() {
            self.move_to(p);
        } else if let Some(ci) = self.cur {
            self.subpaths[ci].pts.push(p);
            self.cur_pt = Some(p);
        }
    }

    fn close(&mut self) {
        if let Some(ci) = self.cur {
            self.subpaths[ci].closed = true;
            if let Some(sp) = self.start_pt {
                self.cur_pt = Some(sp);
            }
        }
    }

    fn clear(&mut self) {
        self.subpaths.clear();
        self.cur = None;
        self.cur_pt = None;
        self.start_pt = None;
    }
}

// ---------------------------------------------------------------------------
// Font loading and page extraction
// ---------------------------------------------------------------------------

impl<'a> PdfDoc<'a> {
    fn load_fonts(&mut self, res: &BTreeMap<String, Value>, fonts: &mut BTreeMap<String, FontInfo>) {
        let Some(fv) = res.get("Font").cloned() else { return };
        let Some(fv) = self.resolve_value(&fv) else { return };
        let Some(dict) = fv.as_dict().cloned() else { return };
        for (name, val) in dict {
            let info = self.load_font(&val);
            fonts.insert(name, info);
        }
    }

    fn number_array(&mut self, v: &Value) -> Vec<f32> {
        match self.resolve_value(v) {
            Some(Value::Array(a)) => a.iter().filter_map(|x| x.as_f32()).collect(),
            _ => Vec::new(),
        }
    }

    fn load_font(&mut self, val: &Value) -> FontInfo {
        let mut info = FontInfo::default();
        let Some(resolved) = self.resolve_value(val) else { return info };
        let Some(dict) = resolved.as_dict().cloned() else { return info };
        let subtype = self.dict_get(&dict, "Subtype").and_then(|v| v.as_name().map(|s| s.to_string())).unwrap_or_default();
        let enc_name = self.dict_get(&dict, "Encoding").and_then(|v| v.as_name().map(|s| s.to_string()));
        info.two_byte = subtype == "Type0"
            || enc_name.as_deref().map(|s| s.starts_with("Identity")).unwrap_or(false);
        info.default_width = 500.0;
        info.dw = 1000.0;
        if let Some(tu) = dict.get("ToUnicode").cloned() {
            if let Some(tv) = self.resolve_value(&tu) {
                if let Some(bytes) = self.stream_bytes(&tv) {
                    info.map = parse_tounicode(&bytes);
                }
            }
        }
        if let Some(Value::Int(fc)) = self.dict_get(&dict, "FirstChar") {
            info.first_char = fc as i32;
        }
        if let Some(w) = dict.get("Widths").cloned() {
            let nums = self.number_array(&w);
            if !nums.is_empty() { info.widths = nums; }
        }
        if let Some(desc) = dict.get("FontDescriptor").cloned() {
            if let Some(dv) = self.resolve_value(&desc) {
                if let Some(dd) = dv.as_dict() {
                    if let Some(mw) = dd.get("MissingWidth").and_then(|x| x.as_f32()) {
                        info.default_width = mw;
                    }
                }
            }
        }
        if let Some(df) = dict.get("DescendantFonts").cloned() {
            if let Some(Value::Array(arr)) = self.resolve_value(&df) {
                if let Some(first) = arr.first().cloned() {
                    if let Some(cid) = self.resolve_value(&first) {
                        if let Some(cd) = cid.as_dict().cloned() {
                            if let Some(dw) = cd.get("DW").and_then(|x| x.as_f32()) { info.dw = dw; }
                            if let Some(wv) = cd.get("W").cloned() {
                                if let Some(Value::Array(warr)) = self.resolve_value(&wv) {
                                    let mut i = 0;
                                    while i < warr.len() {
                                        let c1 = match warr[i].as_u32() { Some(v) => v, None => { i += 1; continue; } };
                                        if let Some(Value::Array(list)) = warr.get(i + 1) {
                                            for (k, w) in list.iter().enumerate() {
                                                if let Some(wf) = w.as_f32() {
                                                    let code = c1 + k as u32;
                                                    info.cid_widths.push((code, code, wf));
                                                }
                                            }
                                            i += 2;
                                        } else if i + 2 < warr.len() {
                                            let c2 = warr[i + 1].as_u32().unwrap_or(c1);
                                            let wf = warr[i + 2].as_f32().unwrap_or(info.dw);
                                            info.cid_widths.push((c1, c2.max(c1), wf));
                                            i += 3;
                                        } else {
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        info
    }

    /// Parse and lay out one page: text runs in content order, vector paths
    /// painted with fill/stroke, and basic DeviceGray/DeviceRGB images.
    pub fn extract_page(&mut self, page_idx: usize) -> Result<PageContent, &'static str> {
        let page = self.pages.get(page_idx).ok_or("No such page")?.clone();
        let res = page.resources.as_ref().and_then(|v| v.as_dict().cloned()).unwrap_or_default();
        let mut content = Vec::new();
        let mut content_streams: Vec<u32> = Vec::new();
        for cn in &page.contents {
            match self.resolve(*cn) {
                Some(Value::Stream { .. }) => content_streams.push(*cn),
                Some(Value::Array(arr)) => {
                    for item in arr {
                        if let Value::Ref(rn, _) = item {
                            content_streams.push(rn);
                        }
                    }
                }
                _ => {}
            }
        }
        for cn in content_streams {
            if let Some(v) = self.resolve(cn) {
                if let Value::Stream { .. } = v {
                    if let Some(bytes) = self.stream_bytes(&v) {
                        content.extend_from_slice(&bytes);
                        content.push(b'\n');
                    }
                }
            }
        }
        let mut out = PageContent::default();
        let mut fonts = BTreeMap::new();
        self.load_fonts(&res, &mut fonts);
        self.parse_content_into(&content, &res, &page, mat_identity(), &mut out, &mut fonts, 0)?;
        Ok(out)
    }

    fn trm(tm: [f32; 6], gs: &GState) -> [f32; 6] {
        let s = [gs.fs * gs.th, 0.0, 0.0, gs.fs, 0.0, gs.rise];
        /* mat_mul(a, b) applies a first, then b: glyph scaling acts in
         * text space before Tm (so Tm's translation is not scaled), and
         * CTM maps the resulting user-space coordinates. */
        mat_mul(mat_mul(s, tm), gs.ctm)
    }

    fn to_page(page: &Page, x: f32, y: f32) -> [f32; 2] {
        [x - page.media[0], page.media[3] - y]
    }

    fn show_run(&self, run: &[(u8, Vec<u8>, f32)], gs: &GState, tm: &mut [f32; 6], page: &Page,
                fonts: &BTreeMap<String, FontInfo>, out: &mut PageContent) {
        /* run entries: (0, bytes, 0) = show string, (1, _, adjust) = TJ number */
        let start_trm = Self::trm(*tm, gs);
        let start_pt = Self::to_page(page, start_trm[4], start_trm[5]);
        let mut text = String::new();
        let font = gs.font.as_ref().and_then(|n| fonts.get(n));
        for (kind, bytes, adj) in run {
            if *kind == 1 {
                let tx = -(*adj / 1000.0) * gs.fs * gs.th;
                *tm = mat_mul([1.0, 0.0, 0.0, 1.0, tx, 0.0], *tm);
                continue;
            }
            match font {
                Some(f) => {
                    for (code, txt, w) in f.codes(bytes) {
                        text.push_str(&txt);
                        let mut tx = (w / 1000.0) * gs.fs * gs.th;
                        if (code == 32 || code == 0x20) && !f.two_byte {
                            tx += gs.tw * gs.th;
                        }
                        tx += gs.tc * gs.th;
                        *tm = mat_mul([1.0, 0.0, 0.0, 1.0, tx, 0.0], *tm);
                    }
                }
                None => {
                    for &b in bytes {
                        text.push(byte_to_char(b));
                        let mut tx = (500.0 / 1000.0) * gs.fs * gs.th;
                        if b == b' ' { tx += gs.tw * gs.th; }
                        tx += gs.tc * gs.th;
                        *tm = mat_mul([1.0, 0.0, 0.0, 1.0, tx, 0.0], *tm);
                    }
                }
            }
        }
        if text.is_empty() { return; }
        let end_trm = Self::trm(*tm, gs);
        let end_pt = Self::to_page(page, end_trm[4], end_trm[5]);
        let size = start_trm[0].abs().max(start_trm[3].abs())
            .max(start_trm[1].abs()).max(start_trm[2].abs()).max(1.0);
        let mut width = (end_pt[0] - start_pt[0]).abs();
        if !(width > 0.05) || (end_pt[1] - start_pt[1]).abs() > size * 0.5 {
            width = size * 0.5 * text.chars().count() as f32;
        }
        let invisible = gs.tr == 3 || gs.tr == 7;
        out.texts.push(TextItem {
            x: start_pt[0],
            y: start_pt[1],
            size,
            width,
            color: gs.fill,
            text,
            invisible,
        });
    }

    fn paint_path(&mut self, path: &mut PendingPath, out: &mut PageContent, fill: bool, stroke: bool, gs: &GState) {
        if path.subpaths.is_empty() {
            path.clear();
            return;
        }
        let subpaths: Vec<SubPath> = path.subpaths.iter()
            .filter(|sp| sp.pts.len() >= 2)
            .cloned()
            .collect();
        if !subpaths.is_empty() && (fill || stroke) {
            let width = gs.lw * mat_scale(gs.ctm);
            out.paths.push(PathItem {
                subpaths,
                fill: if fill { Some(gs.fill) } else { None },
                stroke: if stroke { Some(gs.stroke) } else { None },
                width: if width > 0.1 { width } else { 0.5 },
            });
        }
        path.clear();
    }

    fn skip_inline_image(d: &[u8], pos: &mut usize) {
        /* BI ... ID <binary> EI: find the ID keyword, then the next
         * whitespace-delimited EI token. */
        let mut i = *pos;
        while i + 1 < d.len() {
            if (d[i] == b'I' && d[i + 1] == b'D')
                && (i == 0 || is_ws(d[i - 1]) || is_delim(d[i - 1]))
                && (i + 2 >= d.len() || is_ws(d[i + 2]) || is_delim(d[i + 2]))
            {
                i += 2;
                break;
            }
            i += 1;
        }
        while i + 1 < d.len() {
            if d[i] == b'E' && d[i + 1] == b'I'
                && (i == 0 || is_ws(d[i - 1]))
                && (i + 2 >= d.len() || is_ws(d[i + 2]) || is_delim(d[i + 2]))
            {
                *pos = i + 2;
                return;
            }
            i += 1;
        }
        *pos = d.len();
    }

    fn parse_content_into(&mut self, bytes: &[u8], res: &BTreeMap<String, Value>, page: &Page,
                          base_ctm: [f32; 6], out: &mut PageContent,
                          fonts: &mut BTreeMap<String, FontInfo>, depth: u32) -> Result<(), &'static str> {
        if depth > 4 { return Ok(()); }
        self.load_fonts(res, fonts);
        let mut gs = GState::default();
        gs.ctm = base_ctm;
        let mut stack: Vec<GState> = Vec::new();
        let mut tm = mat_identity();
        let mut tlm = mat_identity();
        let mut path = PendingPath::default();
        let mut ops: Vec<Tok> = Vec::new();
        let mut lex = Lex { d: bytes, pos: 0 };
        while let Some(tok) = lex.next(0) {
            match tok {
                Tok::Op(op) => {
                    self.exec_op(&op, &ops, &mut gs, &mut stack, &mut tm, &mut tlm,
                                 &mut path, page, res, out, fonts, depth, bytes, &mut lex.pos);
                    ops.clear();
                }
                other => {
                    if ops.len() > 64 { ops.remove(0); }
                    ops.push(other);
                }
            }
        }
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    fn exec_op(&mut self, op: &str, ops: &[Tok], gs: &mut GState, stack: &mut Vec<GState>,
               tm: &mut [f32; 6], tlm: &mut [f32; 6], path: &mut PendingPath, page: &Page,
               res: &BTreeMap<String, Value>, out: &mut PageContent, fonts: &mut BTreeMap<String, FontInfo>,
               depth: u32, bytes: &[u8], lex_pos: &mut usize) {
        let nums: Vec<f32> = ops.iter().filter_map(|t| match t { Tok::Num(n) => Some(*n), _ => None }).collect();
        let nf = |i: usize| -> f32 { nums.get(i).copied().unwrap_or(0.0) };
        let map_pt = |x: f32, y: f32| -> [f32; 2] {
            let (dx, dy) = mat_apply(gs.ctm, x, y);
            Self::to_page(page, dx, dy)
        };
        match op {
            "BI" => Self::skip_inline_image(bytes, lex_pos),
            "q" => { stack.push(gs.clone()); }
            "Q" => { if let Some(prev) = stack.pop() { *gs = prev; } }
            "cm" => {
                if nums.len() >= 6 {
                    gs.ctm = mat_mul([nf(0), nf(1), nf(2), nf(3), nf(4), nf(5)], gs.ctm);
                }
            }
            "w" => { gs.lw = nf(0).max(0.01); }
            "g" => { gs.fill = rgb_color(nf(0), nf(0), nf(0)); }
            "G" => { gs.stroke = rgb_color(nf(0), nf(0), nf(0)); }
            "rg" => { gs.fill = rgb_color(nf(0), nf(1), nf(2)); }
            "RG" => { gs.stroke = rgb_color(nf(0), nf(1), nf(2)); }
            "k" => { gs.fill = cmyk_color(nf(0), nf(1), nf(2), nf(3)); }
            "K" => { gs.stroke = cmyk_color(nf(0), nf(1), nf(2), nf(3)); }
            "sc" | "scn" => {
                gs.fill = if nums.len() >= 4 { cmyk_color(nf(0), nf(1), nf(2), nf(3)) }
                    else if nums.len() == 3 { rgb_color(nf(0), nf(1), nf(2)) }
                    else { rgb_color(nf(0), nf(0), nf(0)) };
            }
            "SC" | "SCN" => {
                gs.stroke = if nums.len() >= 4 { cmyk_color(nf(0), nf(1), nf(2), nf(3)) }
                    else if nums.len() == 3 { rgb_color(nf(0), nf(1), nf(2)) }
                    else { rgb_color(nf(0), nf(0), nf(0)) };
            }
            "m" => {
                if nums.len() >= 2 { path.move_to(map_pt(nf(0), nf(1))); }
            }
            "l" => {
                if nums.len() >= 2 { path.line_to(map_pt(nf(0), nf(1))); }
            }
            "c" => {
                if nums.len() >= 6 {
                    let p0 = path.cur_pt.unwrap_or_else(|| map_pt(nf(0), nf(1)));
                    let p1 = map_pt(nf(0), nf(1));
                    let p2 = map_pt(nf(2), nf(3));
                    let p3 = map_pt(nf(4), nf(5));
                    for k in 1..=8 {
                        let t = k as f32 / 8.0;
                        let it = 1.0 - t;
                        let x = it * it * it * p0[0] + 3.0 * it * it * t * p1[0]
                            + 3.0 * it * t * t * p2[0] + t * t * t * p3[0];
                        let y = it * it * it * p0[1] + 3.0 * it * it * t * p1[1]
                            + 3.0 * it * t * t * p2[1] + t * t * t * p3[1];
                        path.line_to([x, y]);
                    }
                }
            }
            "v" => {
                if nums.len() >= 4 {
                    let p0 = path.cur_pt.unwrap_or_else(|| map_pt(nf(0), nf(1)));
                    let p1 = p0;
                    let p2 = map_pt(nf(0), nf(1));
                    let p3 = map_pt(nf(2), nf(3));
                    for k in 1..=8 {
                        let t = k as f32 / 8.0;
                        let it = 1.0 - t;
                        let x = it * it * it * p0[0] + 3.0 * it * it * t * p1[0]
                            + 3.0 * it * t * t * p2[0] + t * t * t * p3[0];
                        let y = it * it * it * p0[1] + 3.0 * it * it * t * p1[1]
                            + 3.0 * it * t * t * p2[1] + t * t * t * p3[1];
                        path.line_to([x, y]);
                    }
                }
            }
            "y" => {
                if nums.len() >= 4 {
                    let p0 = path.cur_pt.unwrap_or_else(|| map_pt(nf(0), nf(1)));
                    let p1 = map_pt(nf(0), nf(1));
                    let p3 = map_pt(nf(2), nf(3));
                    let p2 = p3;
                    for k in 1..=8 {
                        let t = k as f32 / 8.0;
                        let it = 1.0 - t;
                        let x = it * it * it * p0[0] + 3.0 * it * it * t * p1[0]
                            + 3.0 * it * t * t * p2[0] + t * t * t * p3[0];
                        let y = it * it * it * p0[1] + 3.0 * it * it * t * p1[1]
                            + 3.0 * it * t * t * p2[1] + t * t * t * p3[1];
                        path.line_to([x, y]);
                    }
                }
            }
            "h" => { path.close(); }
            "re" => {
                if nums.len() >= 4 {
                    let x = nf(0);
                    let y = nf(1);
                    let w = nf(2);
                    let h = nf(3);
                    let pts = [map_pt(x, y), map_pt(x + w, y), map_pt(x + w, y + h), map_pt(x, y + h)];
                    path.move_to(pts[0]);
                    path.line_to(pts[1]);
                    path.line_to(pts[2]);
                    path.line_to(pts[3]);
                    path.close();
                }
            }
            "S" => self.paint_path(path, out, false, true, gs),
            "s" => { path.close(); self.paint_path(path, out, false, true, gs); }
            "f" | "F" | "f*" => self.paint_path(path, out, true, false, gs),
            "B" | "B*" => self.paint_path(path, out, true, true, gs),
            "b" | "b*" => { path.close(); self.paint_path(path, out, true, true, gs); }
            "n" => path.clear(),
            "BT" => { *tm = mat_identity(); *tlm = mat_identity(); }
            "ET" => {}
            "Tf" => {
                if let Some(Tok::Name(name)) = ops.iter().rev().find(|t| matches!(t, Tok::Name(_))) {
                    gs.font = Some(name.clone());
                }
                if let Some(Tok::Num(size)) = ops.last() { gs.fs = *size; }
            }
            "Tm" => {
                if nums.len() >= 6 {
                    *tm = [nf(0), nf(1), nf(2), nf(3), nf(4), nf(5)];
                    *tlm = *tm;
                }
            }
            "Td" => {
                if nums.len() >= 2 {
                    *tlm = mat_mul([1.0, 0.0, 0.0, 1.0, nf(0), nf(1)], *tlm);
                    *tm = *tlm;
                }
            }
            "TD" => {
                if nums.len() >= 2 {
                    gs.tl = -nf(1);
                    *tlm = mat_mul([1.0, 0.0, 0.0, 1.0, nf(0), nf(1)], *tlm);
                    *tm = *tlm;
                }
            }
            "T*" => {
                *tlm = mat_mul([1.0, 0.0, 0.0, 1.0, 0.0, -gs.tl], *tlm);
                *tm = *tlm;
            }
            "TL" => { gs.tl = nf(0); }
            "Tc" => { gs.tc = nf(0); }
            "Tw" => { gs.tw = nf(0); }
            "Tz" => { gs.th = nf(0) / 100.0; }
            "Ts" => { gs.rise = nf(0); }
            "Tr" => { gs.tr = nf(0) as i32; }
            "Tj" => {
                if let Some(Tok::Str(s)) = ops.last() {
                    let run = vec![(0u8, s.clone(), 0.0f32)];
                    self.show_run(&run, gs, tm, page, fonts, out);
                }
            }
            "TJ" => {
                if let Some(Tok::Arr(arr)) = ops.last() {
                    let mut run = Vec::new();
                    for t in arr {
                        match t {
                            Tok::Str(s) => run.push((0u8, s.clone(), 0.0)),
                            Tok::Num(n) => run.push((1u8, Vec::new(), *n)),
                            _ => {}
                        }
                    }
                    self.show_run(&run, gs, tm, page, fonts, out);
                }
            }
            "'" => {
                *tlm = mat_mul([1.0, 0.0, 0.0, 1.0, 0.0, -gs.tl], *tlm);
                *tm = *tlm;
                if let Some(Tok::Str(s)) = ops.last() {
                    let run = vec![(0u8, s.clone(), 0.0f32)];
                    self.show_run(&run, gs, tm, page, fonts, out);
                }
            }
            "\"" => {
                if nums.len() >= 2 { gs.tw = nf(0); gs.tc = nf(1); }
                *tlm = mat_mul([1.0, 0.0, 0.0, 1.0, 0.0, -gs.tl], *tlm);
                *tm = *tlm;
                if let Some(Tok::Str(s)) = ops.last() {
                    let run = vec![(0u8, s.clone(), 0.0f32)];
                    self.show_run(&run, gs, tm, page, fonts, out);
                }
            }
            "Do" => {
                if let Some(Tok::Name(name)) = ops.last() {
                    self.handle_xobject(name, res, page, gs.ctm, out, fonts, depth);
                }
            }
            _ => {}
        }
    }

    fn handle_xobject(&mut self, name: &str, res: &BTreeMap<String, Value>, page: &Page,
                      ctm: [f32; 6], out: &mut PageContent, fonts: &mut BTreeMap<String, FontInfo>, depth: u32) {
        if depth >= 4 { return; }
        let Some(xo) = res.get("XObject").cloned() else { return };
        let Some(xo) = self.resolve_value(&xo) else { return };
        let Some(xo_dict) = xo.as_dict().cloned() else { return };
        let Some(val) = xo_dict.get(name).cloned() else { return };
        let Some(rv) = self.resolve_value(&val) else { return };
        let Some(dict) = rv.as_dict().cloned() else { return };
        let subtype = dict.get("Subtype").and_then(|v| v.as_name()).unwrap_or("");
        match subtype {
            "Form" => {
                let mut m = mat_identity();
                if let Some(mv) = dict.get("Matrix").cloned() {
                    let nums = self.number_array(&mv);
                    if nums.len() >= 6 {
                        m = [nums[0], nums[1], nums[2], nums[3], nums[4], nums[5]];
                    }
                }
                let new_ctm = mat_mul(m, ctm);
                let fres = if let Some(fr) = dict.get("Resources").cloned() {
                    let rv = self.resolve_value(&fr).unwrap_or(Value::Null);
                    rv.as_dict().cloned().unwrap_or_else(|| res.clone())
                } else {
                    res.clone()
                };
                if let Some(data) = self.stream_bytes(&rv) {
                    let _ = self.parse_content_into(&data, &fres, page, new_ctm, out, fonts, depth + 1);
                }
            }
            "Image" => {
                let w = dict.get("Width").and_then(|v| v.as_u32()).unwrap_or(0);
                let h = dict.get("Height").and_then(|v| v.as_u32()).unwrap_or(0);
                let bpc = dict.get("BitsPerComponent").and_then(|v| v.as_u32()).unwrap_or(8);
                if w == 0 || h == 0 || w > 8192 || h > 8192 || bpc != 8 { return; }
                let cs_val = dict.get("ColorSpace").cloned();
                let cs = match cs_val.as_ref() {
                    Some(Value::Name(n)) => n.clone(),
                    Some(Value::Array(a)) => a.first().and_then(|v| v.as_name()).unwrap_or("").to_string(),
                    _ => "DeviceRGB".to_string(),
                };
                let gray = cs == "DeviceGray" || cs == "CalGray";
                let rgb = cs == "DeviceRGB" || cs == "CalRGB";
                if !gray && !rgb { return; }
                let Some(data) = self.stream_bytes(&rv) else { return };
                let want = if rgb { w as usize * h as usize * 3 } else { w as usize * h as usize };
                if data.len() < want || want > 4 * 1024 * 1024 { return; }
                let c0 = mat_apply(ctm, 0.0, 0.0);
                let c1 = mat_apply(ctm, 1.0, 0.0);
                let c2 = mat_apply(ctm, 1.0, 1.0);
                let c3 = mat_apply(ctm, 0.0, 1.0);
                let p0 = Self::to_page(page, c0.0, c0.1);
                let p1 = Self::to_page(page, c1.0, c1.1);
                let p2 = Self::to_page(page, c2.0, c2.1);
                let p3 = Self::to_page(page, c3.0, c3.1);
                let minx = p0[0].min(p1[0]).min(p2[0]).min(p3[0]);
                let maxx = p0[0].max(p1[0]).max(p2[0]).max(p3[0]);
                let miny = p0[1].min(p1[1]).min(p2[1]).min(p3[1]);
                let maxy = p0[1].max(p1[1]).max(p2[1]).max(p3[1]);
                let mut data = data;
                data.truncate(want);
                out.images.push(ImageItem {
                    x: minx, y: miny, w: maxx - minx, h: maxy - miny,
                    px_w: w, px_h: h, gray, data,
                });
            }
            _ => {}
        }
    }
}
