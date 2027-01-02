//! Network speed-test engine (`netspeed` nsh command + saved history).
//!
//! Everything here is pure/no-alloc: the network and clock sit behind the
//! `NetIo` trait so the same engine runs against `SYS_NETPROTO` in Novus OS
//! and against a scripted fake in `scripts/netspeed-selftest.rs`.
//!
//! Two measurements are supported:
//!   * public latency and packet loss: repeated UDP/DNS (or TCP HTTP HEAD)
//!     probes, reporting min/avg/max/jitter and lost count;
//!   * LAN/NAS throughput: repeated HTTP GET (or POST upload) blocks through
//!     the OS TCP request/reply transport, counted as application payload
//!     bytes over wall-clock monotonic time.
//!
//! Records are serialised as one tab-separated line and kept in a bounded
//! history file (latest `HISTORY_KEEP_MAX` entries).

#![allow(dead_code)]

pub const KIND_LATENCY: u8 = 1;
pub const KIND_LAN_DOWN: u8 = 2;
pub const KIND_LAN_UP: u8 = 3;

pub const PROTO_UDP: u8 = 0;
pub const PROTO_TCP: u8 = 1;
pub const PROTO_HTTP: u8 = 2;

pub const TARGET_MAX: usize = 64;
pub const STAMP_LEN: usize = 19;
pub const HISTORY_KEEP_MAX: usize = 32;
pub const HISTORY_FILE_MAX: usize = 8192;
pub const DEFAULT_LATENCY_HOST: &[u8] = b"223.5.5.5";
pub const DEFAULT_LATENCY_PORT: u16 = 53;
pub const DEFAULT_LATENCY_COUNT: u16 = 4;
pub const DEFAULT_LATENCY_TIMEOUT_MS: u32 = 1000;
pub const DEFAULT_LAN_PORT: u16 = 80;
pub const DEFAULT_LAN_SECONDS: u32 = 3;
pub const DEFAULT_LAN_TIMEOUT_MS: u32 = 5000;
pub const MAX_REQUESTS: u32 = 512;

/// The transport/timing surface the engine needs. `now_us` is a monotonic
/// microsecond clock; `probe_*` return received bytes or a negative error,
/// matching `SYS_NETPROTO` (-1 bad request, -2 connect/send failed, -3 timeout).
pub trait NetIo {
    fn now_us(&mut self) -> u64;
    fn sleep_ms(&mut self, ms: u32);
    fn probe_udp(&mut self, host: &[u8], port: u16, tx: &[u8], timeout_ms: u32,
                 rx: &mut [u8]) -> i64;
    fn probe_tcp(&mut self, host: &[u8], port: u16, tx: &[u8], timeout_ms: u32,
                 rx: &mut [u8]) -> i64;
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub struct SpeedRecord {
    pub kind: u8,
    pub proto: u8,
    pub when: [u8; STAMP_LEN],
    pub when_len: u8,
    pub target: [u8; TARGET_MAX],
    pub target_len: u8,
    pub port: u16,
    pub sent: u16,
    pub received: u16,
    pub lost: u16,
    pub min_us: u32,
    pub avg_us: u32,
    pub max_us: u32,
    pub jitter_us: u32,
    pub bytes: u64,
    pub elapsed_ms: u64,
    pub requests: u32,
    pub failures: u32,
}

impl SpeedRecord {
    pub fn zeroed() -> SpeedRecord {
        SpeedRecord {
            kind: 0,
            proto: 0,
            when: [0u8; STAMP_LEN],
            when_len: 0,
            target: [0u8; TARGET_MAX],
            target_len: 0,
            port: 0,
            sent: 0,
            received: 0,
            lost: 0,
            min_us: 0,
            avg_us: 0,
            max_us: 0,
            jitter_us: 0,
            bytes: 0,
            elapsed_ms: 0,
            requests: 0,
            failures: 0,
        }
    }

    pub fn kind_name(&self) -> &'static str {
        match self.kind {
            KIND_LATENCY => "latency",
            KIND_LAN_DOWN => "lan-down",
            KIND_LAN_UP => "lan-up",
            _ => "unknown",
        }
    }

    pub fn proto_name(&self) -> &'static str {
        match self.proto {
            PROTO_UDP => "udp",
            PROTO_TCP => "tcp",
            PROTO_HTTP => "http",
            _ => "unknown",
        }
    }

    pub fn target_str(&self) -> &str {
        core::str::from_utf8(&self.target[..self.target_len as usize]).unwrap_or("")
    }

    pub fn when_str(&self) -> &str {
        core::str::from_utf8(&self.when[..self.when_len as usize]).unwrap_or("")
    }
}

/// Copy a target host into a record, truncating at `TARGET_MAX`.
pub fn set_target(rec: &mut SpeedRecord, host: &[u8]) {
    let n = host.len().min(TARGET_MAX);
    rec.target[..n].copy_from_slice(&host[..n]);
    rec.target_len = n as u8;
}

pub fn set_when(rec: &mut SpeedRecord, when: &[u8]) {
    let n = when.len().min(STAMP_LEN);
    rec.when[..n].copy_from_slice(&when[..n]);
    rec.when_len = n as u8;
}

/// Format local clock fields as `YYYY-MM-DD HH:MM:SS` (19 ASCII bytes).
pub fn format_timestamp(year: u16, month: u8, day: u8, hour: u8,
                        minute: u8, second: u8) -> [u8; STAMP_LEN] {
    let mut out = [b'0'; STAMP_LEN];
    let y = if year > 9999 { 9999 } else { year };
    out[0] = b'0' + (y / 1000) as u8;
    out[1] = b'0' + ((y / 100) % 10) as u8;
    out[2] = b'0' + ((y / 10) % 10) as u8;
    out[3] = b'0' + (y % 10) as u8;
    out[4] = b'-';
    out[5] = b'0' + (month / 10) % 10;
    out[6] = b'0' + month % 10;
    out[7] = b'-';
    out[8] = b'0' + (day / 10) % 10;
    out[9] = b'0' + day % 10;
    out[10] = b' ';
    out[11] = b'0' + (hour / 10) % 10;
    out[12] = b'0' + hour % 10;
    out[13] = b':';
    out[14] = b'0' + (minute / 10) % 10;
    out[15] = b'0' + minute % 10;
    out[16] = b':';
    out[17] = b'0' + (second / 10) % 10;
    out[18] = b'0' + second % 10;
    out
}

// ----- human-readable helpers ------------------------------------------------

pub fn put_bytes(out: &mut [u8], pos: &mut usize, s: &[u8]) -> bool {
    if *pos + s.len() > out.len() {
        return false;
    }
    out[*pos..*pos + s.len()].copy_from_slice(s);
    *pos += s.len();
    true
}

pub fn put_u64(out: &mut [u8], pos: &mut usize, mut v: u64) -> bool {
    let mut tmp = [0u8; 20];
    let mut n = 0usize;
    if v == 0 {
        tmp[0] = b'0';
        n = 1;
    } else {
        while v > 0 {
            tmp[n] = b'0' + (v % 10) as u8;
            v /= 10;
            n += 1;
        }
    }
    if *pos + n > out.len() {
        return false;
    }
    for i in 0..n {
        out[*pos + i] = tmp[n - 1 - i];
    }
    *pos += n;
    true
}

/// Append a fixed-point value scaled by 10^decimals (`decimals` 1 or 2).
pub fn put_fixed(out: &mut [u8], pos: &mut usize, scaled: u64, decimals: u8) -> bool {
    if decimals == 0 {
        return put_u64(out, pos, scaled);
    }
    let div = if decimals == 1 { 10u64 } else { 100u64 };
    if !put_u64(out, pos, scaled / div) {
        return false;
    }
    if !put_bytes(out, pos, b".") {
        return false;
    }
    let frac = scaled % div;
    if decimals == 2 && frac < 10 {
        if !put_bytes(out, pos, b"0") {
            return false;
        }
    }
    put_u64(out, pos, frac)
}

/// Loss in tenths of a percent (1000 = 100.0%).
pub fn loss_tenths_percent(rec: &SpeedRecord) -> u64 {
    if rec.sent == 0 {
        return 0;
    }
    (rec.lost as u64 * 1000u64 + rec.sent as u64 / 2) / rec.sent as u64
}

/// Average latency in microseconds -> hundredths of a millisecond.
pub fn ms_x100(us: u32) -> u64 {
    (us as u64 + 5) / 10
}

/// Throughput in hundredths of Mbps.
pub fn mbps_x100(rec: &SpeedRecord) -> u64 {
    if rec.elapsed_ms == 0 {
        return 0;
    }
    // bits/us == Mbit/s; elapsed_us = elapsed_ms * 1000.
    let denom = rec.elapsed_ms.saturating_mul(1000);
    if denom == 0 {
        return 0;
    }
    rec.bytes.saturating_mul(800) / denom
}

/// Throughput in rounded KiB/s (1024-byte units).
pub fn kib_per_sec(rec: &SpeedRecord) -> u64 {
    if rec.elapsed_ms == 0 {
        return 0;
    }
    let denom = rec.elapsed_ms.saturating_mul(1024);
    (rec.bytes.saturating_mul(1000) + denom / 2) / denom
}

pub fn format_latency_summary(rec: &SpeedRecord, out: &mut [u8]) -> usize {
    let mut p = 0usize;
    let ok = put_bytes(out, &mut p, b"target=")
        && put_bytes(out, &mut p, &rec.target[..rec.target_len as usize])
        && put_bytes(out, &mut p, b":")
        && put_u64(out, &mut p, rec.port as u64)
        && put_bytes(out, &mut p, b" proto=")
        && put_bytes(out, &mut p, rec.proto_name().as_bytes())
        && put_bytes(out, &mut p, b" sent=")
        && put_u64(out, &mut p, rec.sent as u64)
        && put_bytes(out, &mut p, b" received=")
        && put_u64(out, &mut p, rec.received as u64)
        && put_bytes(out, &mut p, b" loss=")
        && put_fixed(out, &mut p, loss_tenths_percent(rec), 1)
        && put_bytes(out, &mut p, b"% min=")
        && put_fixed(out, &mut p, ms_x100(rec.min_us), 2)
        && put_bytes(out, &mut p, b"ms avg=")
        && put_fixed(out, &mut p, ms_x100(rec.avg_us), 2)
        && put_bytes(out, &mut p, b"ms max=")
        && put_fixed(out, &mut p, ms_x100(rec.max_us), 2)
        && put_bytes(out, &mut p, b"ms jitter=")
        && put_fixed(out, &mut p, ms_x100(rec.jitter_us), 2)
        && put_bytes(out, &mut p, b"ms");
    if ok { p } else { 0 }
}

pub fn format_lan_summary(rec: &SpeedRecord, out: &mut [u8]) -> usize {
    let mut p = 0usize;
    let dir: &[u8] = if rec.kind == KIND_LAN_UP { b"up" } else { b"down" };
    let secs_x100 = rec.elapsed_ms / 10;
    let ok = put_bytes(out, &mut p, b"target=")
        && put_bytes(out, &mut p, &rec.target[..rec.target_len as usize])
        && put_bytes(out, &mut p, b":")
        && put_u64(out, &mut p, rec.port as u64)
        && put_bytes(out, &mut p, b" direction=")
        && put_bytes(out, &mut p, dir)
        && put_bytes(out, &mut p, b" bytes=")
        && put_u64(out, &mut p, rec.bytes)
        && put_bytes(out, &mut p, b" elapsed=")
        && put_fixed(out, &mut p, secs_x100, 2)
        && put_bytes(out, &mut p, b"s rate=")
        && put_u64(out, &mut p, kib_per_sec(rec))
        && put_bytes(out, &mut p, b"KB/s ")
        && put_fixed(out, &mut p, mbps_x100(rec), 2)
        && put_bytes(out, &mut p, b"Mbps requests=")
        && put_u64(out, &mut p, rec.requests as u64)
        && put_bytes(out, &mut p, b" failures=")
        && put_u64(out, &mut p, rec.failures as u64);
    if ok { p } else { 0 }
}

/// One saved-history display line: `WHEN KIND SUMMARY` (no trailing newline).
pub fn format_history_view(rec: &SpeedRecord, out: &mut [u8]) -> usize {
    let mut p = 0usize;
    if !put_bytes(out, &mut p, &rec.when[..rec.when_len as usize])
        || !put_bytes(out, &mut p, b" ")
        || !put_bytes(out, &mut p, rec.kind_name().as_bytes())
        || !put_bytes(out, &mut p, b" ")
    {
        return 0;
    }
    let rest = if rec.kind == KIND_LATENCY {
        format_latency_summary(rec, &mut out[p..])
    } else {
        format_lan_summary(rec, &mut out[p..])
    };
    if rest == 0 { 0 } else { p + rest }
}

// ----- history serialisation ------------------------------------------------

fn field<'a>(line: &'a [u8], pos: &mut usize) -> Option<&'a [u8]> {
    if *pos > line.len() {
        return None;
    }
    let start = *pos;
    let mut i = start;
    while i < line.len() && line[i] != b'\t' {
        i += 1;
    }
    let end = i;
    *pos = if i < line.len() { i + 1 } else { i };
    Some(&line[start..end])
}

fn parse_u64(s: &[u8]) -> Option<u64> {
    if s.is_empty() || s.len() > 20 {
        return None;
    }
    let mut v: u64 = 0;
    for &c in s {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u64)?;
    }
    Some(v)
}

fn parse_u32(s: &[u8]) -> Option<u32> {
    let v = parse_u64(s)?;
    if v > u32::MAX as u64 { None } else { Some(v as u32) }
}

fn parse_u16(s: &[u8]) -> Option<u16> {
    let v = parse_u64(s)?;
    if v > u16::MAX as u64 { None } else { Some(v as u16) }
}

fn trim_cr(line: &[u8]) -> &[u8] {
    if line.last() == Some(&b'\r') { &line[..line.len() - 1] } else { line }
}

/// Serialise one record as a single TSV line (no trailing newline).
pub fn format_history_line(rec: &SpeedRecord, out: &mut [u8]) -> usize {
    let mut p = 0usize;
    let ok = put_bytes(out, &mut p, b"v1\t")
        && put_bytes(out, &mut p, rec.kind_name().as_bytes())
        && put_bytes(out, &mut p, b"\t")
        && put_bytes(out, &mut p, rec.proto_name().as_bytes())
        && put_bytes(out, &mut p, b"\t")
        && put_bytes(out, &mut p, &rec.when[..rec.when_len as usize])
        && put_bytes(out, &mut p, b"\t")
        && put_bytes(out, &mut p, &rec.target[..rec.target_len as usize])
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.port as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.sent as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.received as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.lost as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.min_us as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.avg_us as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.max_us as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.jitter_us as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.bytes)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.elapsed_ms)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.requests as u64)
        && put_bytes(out, &mut p, b"\t")
        && put_u64(out, &mut p, rec.failures as u64);
    if ok { p } else { 0 }
}

/// Parse one TSV line (trailing CR/LF allowed). Returns `None` on corruption.
pub fn parse_history_line(raw: &[u8]) -> Option<SpeedRecord> {
    let line = trim_cr(raw);
    if line.is_empty() {
        return None;
    }
    let mut pos = 0usize;
    if field(line, &mut pos)? != b"v1" {
        return None;
    }
    let mut rec = SpeedRecord::zeroed();
    rec.kind = match field(line, &mut pos)? {
        b"latency" => KIND_LATENCY,
        b"lan-down" => KIND_LAN_DOWN,
        b"lan-up" => KIND_LAN_UP,
        _ => return None,
    };
    rec.proto = match field(line, &mut pos)? {
        b"udp" => PROTO_UDP,
        b"tcp" => PROTO_TCP,
        b"http" => PROTO_HTTP,
        _ => return None,
    };
    let when = field(line, &mut pos)?;
    if when.len() != STAMP_LEN {
        return None;
    }
    rec.when.copy_from_slice(when);
    rec.when_len = STAMP_LEN as u8;
    let target = field(line, &mut pos)?;
    if target.is_empty() || target.len() > TARGET_MAX {
        return None;
    }
    rec.target[..target.len()].copy_from_slice(target);
    rec.target_len = target.len() as u8;
    rec.port = parse_u16(field(line, &mut pos)?)?;
    rec.sent = parse_u16(field(line, &mut pos)?)?;
    rec.received = parse_u16(field(line, &mut pos)?)?;
    rec.lost = parse_u16(field(line, &mut pos)?)?;
    rec.min_us = parse_u32(field(line, &mut pos)?)?;
    rec.avg_us = parse_u32(field(line, &mut pos)?)?;
    rec.max_us = parse_u32(field(line, &mut pos)?)?;
    rec.jitter_us = parse_u32(field(line, &mut pos)?)?;
    rec.bytes = parse_u64(field(line, &mut pos)?)?;
    rec.elapsed_ms = parse_u64(field(line, &mut pos)?)?;
    rec.requests = parse_u32(field(line, &mut pos)?)?;
    rec.failures = parse_u32(field(line, &mut pos)?)?;
    if pos != line.len() {
        return None;
    }
    Some(rec)
}

/// Append `rec` to the existing history bytes, keeping at most `max_records`
/// valid entries (newest last). Returns the new byte count, or 0 if the
/// destination buffer is too small.
pub fn append_history(existing: &[u8], rec: &SpeedRecord, max_records: usize,
                      out: &mut [u8]) -> usize {
    if max_records == 0 {
        return 0;
    }
    let mut lines: [&[u8]; 64] = [&[]; 64];
    let mut n = 0usize;
    let mut i = 0usize;
    while i < existing.len() {
        let start = i;
        while i < existing.len() && existing[i] != b'\n' {
            i += 1;
        }
        let line = trim_cr(&existing[start..i]);
        if i < existing.len() {
            i += 1;
        }
        if line.is_empty() || parse_history_line(line).is_none() {
            continue;
        }
        if n < lines.len() {
            lines[n] = line;
            n += 1;
        } else {
            for k in 1..lines.len() {
                lines[k - 1] = lines[k];
            }
            lines[lines.len() - 1] = line;
        }
    }
    let keep = max_records.saturating_sub(1).min(lines.len());
    let start = n.saturating_sub(keep);
    let mut p = 0usize;
    for line in &lines[start..n] {
        if !put_bytes(out, &mut p, line) || !put_bytes(out, &mut p, b"\n") {
            return 0;
        }
    }
    let mut tmp = [0u8; 256];
    let ll = format_history_line(rec, &mut tmp);
    if ll == 0 {
        return 0;
    }
    if !put_bytes(out, &mut p, &tmp[..ll]) || !put_bytes(out, &mut p, b"\n") {
        return 0;
    }
    p
}

// ----- probe engines --------------------------------------------------------

/// Standard 29-byte recursive DNS query for `example.com` A IN.
pub const DNS_PROBE: [u8; 29] = [
    0x4e, 0x53, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    7, b'e', b'x', b'a', b'm', b'p', b'l', b'e',
    3, b'c', b'o', b'm', 0,
    0x00, 0x01, 0x00, 0x01,
];

fn build_head_request(host: &[u8], out: &mut [u8; 512]) -> usize {
    let mut p = 0usize;
    let ok = put_bytes(out, &mut p, b"HEAD / HTTP/1.0\r\nHost: ")
        && put_bytes(out, &mut p, host)
        && put_bytes(out, &mut p, b"\r\nConnection: close\r\n\r\n");
    if ok { p } else { 0 }
}

/// Build an HTTP/1.0 request for the LAN throughput test. Returns
/// `(request_len, payload_body_len)`; body_len is 0 for GET and the POST body
/// size for uploads.
pub fn build_http_request(host: &[u8], path: &[u8], upload: bool,
                          out: &mut [u8; 512]) -> (usize, usize) {
    let mut p = 0usize;
    let ok = if upload {
        put_bytes(out, &mut p, b"POST ")
    } else {
        put_bytes(out, &mut p, b"GET ")
    };
    let ok = ok
        && if path.is_empty() || path[0] != b'/' {
            put_bytes(out, &mut p, b"/") && put_bytes(out, &mut p, path)
        } else {
            put_bytes(out, &mut p, path)
        };
    let ok = ok && if upload {
        put_bytes(out, &mut p, b" HTTP/1.0\r\nHost: ")
            && put_bytes(out, &mut p, host)
            && put_bytes(out, &mut p,
                b"\r\nContent-Type: application/octet-stream\r\nContent-Length: 256\r\nConnection: close\r\n\r\n")
    } else {
        put_bytes(out, &mut p, b" HTTP/1.0\r\nHost: ")
            && put_bytes(out, &mut p, host)
            && put_bytes(out, &mut p, b"\r\nUser-Agent: NovusNetSpeed/1.0\r\nConnection: close\r\n\r\n")
    };
    if !ok {
        return (0, 0);
    }
    if upload {
        if p + 256 > out.len() {
            return (0, 0);
        }
        for b in &mut out[p..p + 256] {
            *b = b'N';
        }
        p += 256;
        (p, 256)
    } else {
        (p, 0)
    }
}

/// Payload length after the HTTP header separator; without a separator the
/// whole reply is counted.
pub fn http_body_len(resp: &[u8]) -> usize {
    let mut i = 0usize;
    while i + 3 < resp.len() {
        if resp[i] == b'\r' && resp[i + 1] == b'\n'
            && resp[i + 2] == b'\r' && resp[i + 3] == b'\n'
        {
            return resp.len() - (i + 4);
        }
        i += 1;
    }
    resp.len()
}

/// Run a latency/packet-loss probe. Defaults are applied for 0 values.
/// `tcp == false` uses UDP: a DNS query on port 53, otherwise a tiny text
/// probe. `tcp == true` sends an HTTP HEAD request.
pub fn run_latency(io: &mut dyn NetIo, host: &[u8], port: u16, count: u16,
                   timeout_ms: u32, tcp: bool, when: &[u8]) -> SpeedRecord {
    let count = if count == 0 { DEFAULT_LATENCY_COUNT } else { count.min(20) };
    let timeout_ms = timeout_ms.clamp(100, 30000);
    let mut rec = SpeedRecord::zeroed();
    rec.kind = KIND_LATENCY;
    rec.proto = if tcp { PROTO_TCP } else { PROTO_UDP };
    set_when(&mut rec, when);
    set_target(&mut rec, host);
    rec.port = port;
    let use_dns = !tcp && port == 53;
    let generic_probe: &[u8] = b"NOVUS-NETSPEED\n";
    let mut head = [0u8; 512];
    let head_len = if tcp { build_head_request(host, &mut head) } else { 0 };
    let mut rx = [0u8; 1024];
    let start = io.now_us();
    let mut sum = 0u64;
    let mut prev: Option<u32> = None;
    let mut jitter_sum = 0u64;
    let mut jitter_n = 0u32;
    for i in 0..count {
        let t0 = io.now_us();
        let rc = if tcp {
            if head_len == 0 {
                -1
            } else {
                io.probe_tcp(host, port, &head[..head_len], timeout_ms, &mut rx)
            }
        } else if use_dns {
            io.probe_udp(host, port, &DNS_PROBE, timeout_ms, &mut rx)
        } else {
            io.probe_udp(host, port, generic_probe, timeout_ms, &mut rx)
        };
        let t1 = io.now_us();
        rec.sent = rec.sent.saturating_add(1);
        let ok = if tcp { rc > 0 } else if use_dns { rc >= 12 } else { rc > 0 };
        if ok {
            let rtt = t1.saturating_sub(t0).min(u32::MAX as u64) as u32;
            rec.received = rec.received.saturating_add(1);
            if rec.received == 1 || rtt < rec.min_us {
                rec.min_us = rtt;
            }
            if rtt > rec.max_us {
                rec.max_us = rtt;
            }
            sum += rtt as u64;
            if let Some(last) = prev {
                let d = if rtt >= last { rtt - last } else { last - rtt };
                jitter_sum += d as u64;
                jitter_n += 1;
            }
            prev = Some(rtt);
        }
        if i + 1 < count {
            io.sleep_ms(100);
        }
    }
    rec.lost = rec.sent.saturating_sub(rec.received);
    rec.failures = rec.lost as u32;
    rec.requests = count as u32;
    if rec.received > 0 {
        rec.avg_us = (sum / rec.received as u64).min(u32::MAX as u64) as u32;
    }
    if jitter_n > 0 {
        rec.jitter_us = (jitter_sum / jitter_n as u64).min(u32::MAX as u64) as u32;
    }
    let elapsed_us = io.now_us().saturating_sub(start);
    rec.elapsed_ms = (elapsed_us + 500) / 1000;
    rec
}

/// Run an HTTP throughput test against a LAN/NAS peer for `seconds` (1..=30)
/// or `MAX_REQUESTS` blocks, whichever comes first. The default direction is
/// download (GET, payload bytes after HTTP headers); `upload == true` sends
/// 256-byte POST bodies and counts accepted body bytes.
pub fn run_lan(io: &mut dyn NetIo, host: &[u8], port: u16, path: &[u8],
               seconds: u32, timeout_ms: u32, upload: bool, when: &[u8]) -> SpeedRecord {
    let seconds = seconds.clamp(1, 30);
    let timeout_ms = timeout_ms.clamp(100, 30000);
    let mut rec = SpeedRecord::zeroed();
    rec.kind = if upload { KIND_LAN_UP } else { KIND_LAN_DOWN };
    rec.proto = PROTO_HTTP;
    set_when(&mut rec, when);
    set_target(&mut rec, host);
    rec.port = port;
    let mut req = [0u8; 512];
    let (req_len, body_len) = build_http_request(host, path, upload, &mut req);
    if req_len == 0 {
        rec.failures = 1;
        rec.elapsed_ms = 1;
        return rec;
    }
    let mut rx = [0u8; sys_rx_len()];
    let duration_us = seconds as u64 * 1_000_000u64;
    let start = io.now_us();
    let mut attempts = 0u32;
    let mut consec_fail = 0u32;
    loop {
        let now = io.now_us();
        if attempts >= MAX_REQUESTS {
            break;
        }
        if attempts > 0 && now.saturating_sub(start) >= duration_us {
            break;
        }
        if attempts > 0 && consec_fail >= 3 {
            break;
        }
        let rc = io.probe_tcp(host, port, &req[..req_len], timeout_ms, &mut rx);
        attempts += 1;
        if rc > 0 {
            rec.requests = rec.requests.saturating_add(1);
            let n = rc as usize;
            let got = if upload {
                body_len as u64
            } else {
                http_body_len(&rx[..n.min(rx.len())]) as u64
            };
            rec.bytes = rec.bytes.saturating_add(got);
            consec_fail = 0;
        } else {
            rec.failures = rec.failures.saturating_add(1);
            consec_fail = consec_fail.saturating_add(1);
        }
    }
    let elapsed_us = io.now_us().saturating_sub(start).max(1);
    rec.elapsed_ms = ((elapsed_us + 500) / 1000).max(1);
    rec
}

// Kept as a helper so the module can compile without the sys crate while
// still matching SYS_NETPROTO's receive window.
const fn sys_rx_len() -> usize { 8192 }
