//! Cloud lookup protocol for online scanning.
//!
//! The request is a plain GET against a configurable endpoint:
//!   /scan?sha256=<hex>&size=<bytes>&h=<heuristic>&v=<dbversion>
//! The server answers with either `key=value` lines or a small JSON object:
//!   verdict=malicious  rule=9001  confidence=96
//!   {"verdict":"malicious","rule":9001,"confidence":96}
//! Anything other than a 2xx response is rejected.

use crate::types::{Verdict, ERR_INVAL};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CloudVerdict {
    pub verdict: Verdict,
    pub rule_id: u32,
    pub confidence: u32,
}

fn push(out: &mut [u8], pos: &mut usize, bytes: &[u8]) -> Result<(), i32> {
    if *pos + bytes.len() > out.len() {
        return Err(ERR_INVAL);
    }
    out[*pos..*pos + bytes.len()].copy_from_slice(bytes);
    *pos += bytes.len();
    Ok(())
}

fn push_u64(out: &mut [u8], pos: &mut usize, mut v: u64) -> Result<(), i32> {
    let mut tmp = [0u8; 20];
    let mut n = 0usize;
    if v == 0 {
        return push(out, pos, b"0");
    }
    while v > 0 && n < tmp.len() {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        push(out, pos, &tmp[n..n + 1])?;
    }
    Ok(())
}

/// Append the lookup query to the configured base endpoint URL.
pub fn build_query(
    base: &[u8],
    sha256_hex: &[u8; 64],
    size: u64,
    heuristic: u32,
    db_version: u32,
    out: &mut [u8],
) -> Result<usize, i32> {
    if base.is_empty() {
        return Err(ERR_INVAL);
    }
    let mut pos = 0usize;
    push(out, &mut pos, base)?;
    let sep = if base.contains(&b'?') { b'&' } else { b'?' };
    push(out, &mut pos, &[sep])?;
    push(out, &mut pos, b"sha256=")?;
    push(out, &mut pos, sha256_hex)?;
    push(out, &mut pos, b"&size=")?;
    push_u64(out, &mut pos, size)?;
    push(out, &mut pos, b"&h=")?;
    push_u64(out, &mut pos, heuristic as u64)?;
    push(out, &mut pos, b"&v=")?;
    push_u64(out, &mut pos, db_version as u64)?;
    Ok(pos)
}

/// Split `scheme://host[:port]/path` into buffers for the transport HAL.
/// Returns `(port, tls)`.
pub fn parse_url(
    url: &[u8],
    host: &mut [u8],
    path: &mut [u8],
) -> Result<(u16, bool), i32> {
    let (rest, tls, default_port) = if url.len() >= 7 && &url[..7] == b"http://" {
        (&url[7..], false, 80u16)
    } else if url.len() >= 8 && &url[..8] == b"https://" {
        (&url[8..], true, 443u16)
    } else {
        return Err(ERR_INVAL);
    };
    let slash = rest.iter().position(|&b| b == b'/');
    let (authority, tail) = match slash {
        Some(i) => (&rest[..i], &rest[i..]),
        None => (rest, &b"/"[..]),
    };
    if authority.is_empty() {
        return Err(ERR_INVAL);
    }
    let (host_part, port) = if let Some(i) = authority.iter().rposition(|&b| b == b':') {
        let p = &authority[i + 1..];
        if p.is_empty() || p.len() > 5 {
            return Err(ERR_INVAL);
        }
        let mut v = 0u32;
        for &b in p {
            if !b.is_ascii_digit() || v > 65535 {
                return Err(ERR_INVAL);
            }
            v = v * 10 + (b - b'0') as u32;
        }
        if v == 0 || v > 65535 {
            return Err(ERR_INVAL);
        }
        (&authority[..i], v as u16)
    } else {
        (authority, default_port)
    };
    if host_part.is_empty() || host_part.len() >= host.len() || tail.len() >= path.len() {
        return Err(ERR_INVAL);
    }
    host[..host_part.len()].copy_from_slice(host_part);
    if host_part.len() < host.len() {
        host[host_part.len()] = 0;
    }
    path[..tail.len()].copy_from_slice(tail);
    if tail.len() < path.len() {
        path[tail.len()] = 0;
    }
    Ok((port, tls))
}

fn starts_ci(hay: &[u8], needle: &[u8]) -> bool {
    hay.len() >= needle.len()
        && hay[..needle.len()]
            .iter()
            .zip(needle.iter())
            .all(|(a, b)| a.to_ascii_lowercase() == b.to_ascii_lowercase())
}

fn find_ci(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || hay.len() < needle.len() {
        return None;
    }
    (0..=hay.len() - needle.len()).find(|&i| starts_ci(&hay[i..], needle))
}

/// Extract a scalar value after `key` in either key=value or JSON text.
fn lookup<'a>(body: &'a [u8], key: &[u8]) -> Option<&'a [u8]> {
    let mut i = 0usize;
    loop {
        let pos = find_ci(&body[i..], key)? + i;
        let mut j = pos + key.len();
        // Skip spaces, closing quotes around a JSON key, then require a
        // key-value or JSON separator.
        while j < body.len()
            && (body[j].is_ascii_whitespace() || body[j] == b'"' || body[j] == b'\'')
        {
            j += 1;
        }
        if j >= body.len() || (body[j] != b':' && body[j] != b'=') {
            i = pos + key.len();
            continue;
        }
        j += 1;
        while j < body.len()
            && (body[j].is_ascii_whitespace() || body[j] == b'"' || body[j] == b'\'')
        {
            j += 1;
        }
        let start = j;
        while j < body.len()
            && !matches!(body[j], b',' | b'\n' | b'\r' | b'}' | b'"' | b'\'' | b' ' | b'\t')
        {
            j += 1;
        }
        if j > start {
            return Some(&body[start..j]);
        }
        i = pos + key.len();
    }
}

fn parse_u32(s: &[u8]) -> Option<u32> {
    let mut v = 0u64;
    for &b in s {
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u64)?;
        if v > u32::MAX as u64 {
            return None;
        }
    }
    Some(v as u32)
}

/// Parse an HTTP response (headers optional in unit tests) into a verdict.
pub fn parse_response(raw: &[u8]) -> Result<CloudVerdict, i32> {
    let body = if starts_ci(raw, b"HTTP/") {
        let line_end = raw
            .iter()
            .position(|&b| b == b'\n')
            .ok_or(ERR_INVAL)?;
        let status_line = &raw[..line_end];
        if !status_line
            .windows(4)
            .any(|w| w == b" 200" || w == b" 201" || w == b" 202")
        {
            return Err(ERR_INVAL);
        }
        let mut sep = None;
        for i in 0..raw.len().saturating_sub(3) {
            if &raw[i..i + 4] == b"\r\n\r\n" {
                sep = Some(i + 4);
                break;
            }
            if &raw[i..i + 2] == b"\n\n" {
                sep = Some(i + 2);
                break;
            }
        }
        &raw[sep.ok_or(ERR_INVAL)?..]
    } else {
        raw
    };
    let Some(v) = lookup(body, b"verdict") else {
        return Err(ERR_INVAL);
    };
    let verdict = if starts_ci(v, b"malicious")
        || starts_ci(v, b"malware")
        || starts_ci(v, b"infected")
        || v == b"2"
    {
        Verdict::Malicious
    } else if starts_ci(v, b"suspicious") || starts_ci(v, b"warn") || v == b"1" {
        Verdict::Suspicious
    } else if starts_ci(v, b"clean") || starts_ci(v, b"benign") || v == b"0" {
        Verdict::Clean
    } else {
        return Err(ERR_INVAL);
    };
    let rule_id = lookup(body, b"rule").and_then(parse_u32).unwrap_or(9000);
    let default_conf = match verdict {
        Verdict::Malicious => 100,
        Verdict::Suspicious => 60,
        Verdict::Clean => 0,
    };
    let confidence = lookup(body, b"confidence")
        .and_then(parse_u32)
        .unwrap_or(default_conf)
        .min(100);
    Ok(CloudVerdict {
        verdict,
        rule_id,
        confidence,
    })
}
