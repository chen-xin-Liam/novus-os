//! `nsh update` - Novus update package verification and application.
//!
//! Reads the frozen 128-byte header (security/novu/novu_format.h), runs the 8-step
//! verification pipeline (magic -> version -> uuid -> version range ->
//! SHA-256 -> Ed25519 -> queue). The kernel independently verifies packages
//! before applying them and stores rollback files on the installed root.

use super::{to_str, Cmd, Shell, Sink, Stdin};
use super::crypto;
use crate::fs;
use crate::sys;

/* Test/development root public key (Ed25519, 32 bytes). REPLACE with the
 * production key loaded from the certificate store before shipping. */
const DEV_UPDATE_PUBKEY: [u8; 32] = [
    0x79, 0xb5, 0x56, 0x2e, 0x8f, 0xe6, 0x54, 0xf9, 0x40, 0x78, 0xb1, 0x12, 0xe8, 0xa9, 0x8b, 0xa7,
    0x90, 0x1f, 0x85, 0x3a, 0xe6, 0x95, 0xbe, 0xd7, 0xe0, 0xe3, 0x91, 0x0b, 0xad, 0x04, 0x96, 0x64,
];

pub(super) fn update_pubkey() -> Option<[u8; 32]> {
    let hex = env!("NOVU_RELEASE_PUBKEY").as_bytes();
    if hex.is_empty() { return Some(DEV_UPDATE_PUBKEY); }
    if hex.len() != 64 { return None; }
    let mut key = [0; 32];
    for (i, byte) in key.iter_mut().enumerate() {
        *byte = (hexval(hex[2 * i])? << 4) | hexval(hex[2 * i + 1])?;
    }
    if key == DEV_UPDATE_PUBKEY || key == [0; 32] { None } else { Some(key) }
}

#[path = "../../../security/novu/carrier.rs"]
mod carrier;
use self::carrier::HEADER_SIZE as HDR;
const CURRENT_OS_VER: u64 = 1;

/* Reuse the kernel's own crypto sources (no FFI link dependency). */

#[derive(Clone, Copy)]
pub struct Header {
    pub magic: u32,
    pub file_type: u8,
    pub update_level: u8,
    pub remote_support: u8,
    pub flag_bits: u32,
    pub target_os_ver: u64,
    pub min_compat_ver: u64,
    pub entry_count: u32,
    pub meta_offset: u32,
    pub meta_len: u32,
    pub data_offset: u32,
    pub data_len: u32,
    pub sig_offset: u32,
    pub sig_len: u32,
    pub uuid: [u8; 8],
}

impl Header {
    pub fn name(&self) -> &'static str {
        match self.file_type {
            0 => ".novu",
            1 => ".npth",
            2 => ".apth",
            3 => ".hotpth",
            _ => ".bin",
        }
    }
    pub fn level_name(&self) -> &'static str {
        match self.update_level {
            0 => "optional",
            1 => "recommend",
            2 => "preview",
            3 => "urgent",
            4 => "dev",
            _ => "?",
        }
    }
}

fn rd_u16(b: &[u8], o: usize) -> u16 {
    (b[o] as u16) | ((b[o + 1] as u16) << 8)
}
fn rd_u32(b: &[u8], o: usize) -> u32 {
    rd_u16(b, o) as u32 | ((rd_u16(b, o + 2) as u32) << 16)
}
fn rd_u64(b: &[u8], o: usize) -> u64 {
    rd_u32(b, o) as u64 | ((rd_u32(b, o + 4) as u64) << 32)
}

pub fn parse_header(b: &[u8]) -> Option<Header> {
    if b.len() < HDR {
        return None;
    }
    let mut uuid = [0u8; 8];
    uuid.copy_from_slice(&b[0x70..0x78]);
    Some(Header {
        magic: rd_u32(b, 0x00),
        file_type: b[0x08],
        update_level: b[0x09],
        remote_support: b[0x0A],
        flag_bits: rd_u32(b, 0x0C),
        target_os_ver: rd_u64(b, 0x10),
        min_compat_ver: rd_u64(b, 0x18),
        entry_count: rd_u32(b, 0x20),
        meta_offset: rd_u32(b, 0x28),
        meta_len: rd_u32(b, 0x2C),
        data_offset: rd_u32(b, 0x38),
        data_len: rd_u32(b, 0x3C),
        sig_offset: rd_u32(b, 0x68),
        sig_len: rd_u32(b, 0x6C),
        uuid,
    })
}

/* 8-step verification. Returns the header on success. */
pub fn verify(buf: &mut [u8]) -> Result<Header, &'static str> {
    let h = parse_header(buf).ok_or("truncated header")?;
    match h.magic {
        0x554E5653 | 0x50544853 | 0x41505448 | 0x484F5450 => {}
        _ => return Err("bad magic"),
    }
    if rd_u16(buf, 0x04) != 1 || rd_u16(buf, 0x06) != 0 {
        return Err("unsupported header version");
    }
    let sig_off = h.sig_offset as usize;
    if sig_off < HDR || h.sig_len != 64 || sig_off.checked_add(64) != Some(buf.len()) {
        return Err("bad signature range");
    }
    if !carrier::sections_fit(buf, sig_off) {
        return Err("bad manifest or payload range");
    }
    let mut stored = [0u8; 32];
    stored.copy_from_slice(&buf[0x48..0x68]);
    buf[0x48..0x68].fill(0);
    buf[0x70..0x78].fill(0);
    let digest = crypto::sha256::sha256(&buf[..sig_off]);
    buf[0x48..0x68].copy_from_slice(&stored);
    buf[0x70..0x78].copy_from_slice(&h.uuid);
    if h.uuid != digest[0..8] {
        return Err("uuid mismatch");
    }
    if h.target_os_ver != 0 && h.target_os_ver < CURRENT_OS_VER {
        return Err("target OS version too old");
    }
    if h.min_compat_ver != 0 && h.min_compat_ver > CURRENT_OS_VER {
        return Err("min compatible version too new");
    }
    if stored != digest {
        return Err("SHA-256 mismatch");
    }
    let sig: &[u8; 64] = buf[sig_off..].try_into().map_err(|_| "bad signature range")?;
    if !crypto::ed25519::ed25519_verify(sig, &digest, &update_pubkey().ok_or("invalid release public key")?) {
        return Err("Ed25519 signature rejected");
    }
    Ok(h)
}

/* Scan a directory for update carriers and verify each. */
fn scan_dir(shell: &Shell, dir: &[u8], out: &mut dyn Sink) -> i32 {
    let mut base = [0u8; super::PATH_MAX];
    let len = shell.abs_path(dir, &mut base);
    if dir.is_empty() || len == 0 || len >= base.len() - 1 {
        out.write(b"update: invalid directory path\n");
        return 1;
    }
    let dir = &base[..len];
    let path = to_str(dir);
    let fd = match fs::opendir(path) {
        Some(f) => f,
        None => {
            out.write(b"update: cannot open ");
            out.write(dir);
            out.write(b"\n");
            return 1;
        }
    };
    let mut status = 0;
    let suffixes = [".novu", ".npth", ".apth", ".hotpth"];
    loop {
        match fs::readdir(fd) {
            Some(Some(e)) => {
                let name = e.name();
                let is_pkg = suffixes.iter().any(|s| {
                    let start = name.len().saturating_sub(s.len());
                    name.as_bytes()[start..].eq_ignore_ascii_case(s.as_bytes())
                });
                if !is_pkg {
                    continue;
                }
                let mut full = [0u8; super::PATH_MAX];
                let mut n = dir.len();
                if n + name.len() + 1 >= full.len() {
                    out.write(b"update: package path too long\n");
                    status = 1;
                    continue;
                }
                full[..n].copy_from_slice(dir);
                if n > 0 && full[n - 1] != b'/' {
                    full[n] = b'/';
                    n += 1;
                }
                full[n..n + name.len()].copy_from_slice(name.as_bytes());
                n += name.len();
                match verify_file(to_str(&full[..n])) {
                    Ok(h) => {
                        out.write(b"[OK]   ");
                        out.write(&full[..n]);
                        out.write(b"  ");
                        out.write(h.level_name().as_bytes());
                        out.write(b"  ");
                        out.write(h.name().as_bytes());
                        out.write(b"\n");
                    }
                    Err(e) => {
                        out.write(b"[FAIL] ");
                        out.write(&full[..n]);
                        out.write(b"  ");
                        out.write(e.as_bytes());
                        out.write(b"\n");
                        status = 1;
                    }
                }
            }
            Some(None) => break,
            None => {
                out.write(b"update: cannot read directory\n");
                status = 1;
                break;
            }
        }
    }
    fs::close(fd);
    status
}

// Check length on the open descriptor. Reject short reads and growth, and
// keep the potentially 1 MiB package off the command interpreter's stack.
fn verify_file(path: &str) -> Result<Header, &'static str> {
    let fd = fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY)
        .map_err(|_| "cannot open package")?;
    let result = verify_open_file(fd);
    fs::close(fd);
    result
}

fn verify_open_file(fd: u64) -> Result<Header, &'static str> {
    let info = fs::fstat(fd).map_err(|_| "cannot stat package")?;
    if info.mode != fs::MODE_FILE || info.size < (HDR + 64) as u64 || info.size > 1 << 20 {
        return Err("invalid file type or package size");
    }
    let len = info.size as usize;
    let mapped = (len + 4095) & !4095;
    let addr = sys::mmap(mapped, sys::PROT_READ | sys::PROT_WRITE);
    if addr <= 0 { return Err("cannot allocate package buffer"); }
    // SAFETY: a successful anonymous mmap owns at least len writable bytes.
    // verify returns a copy of the header, so no reference escapes munmap.
    let result = {
        let buf = unsafe { core::slice::from_raw_parts_mut(addr as *mut u8, len) };
        let mut off = 0;
        while off < len {
            let end = (off + fs::IO_MAX).min(len);
            let n = fs::read(fd, &mut buf[off..end]);
            if n <= 0 || n as usize > end - off { break; }
            off += n as usize;
        }
        if off != len || fs::read(fd, &mut [0u8; 1]) != 0 {
            Err("incomplete read or package changed")
        } else {
            verify(buf)
        }
    };
    if sys::munmap(addr as u64, mapped) != 0 { return Err("cannot release package buffer"); }
    result
}

fn apply(shell: &Shell, path: &[u8], out: &mut dyn Sink) -> i32 {
    let mut absolute = [0u8; 128];
    let len = shell.abs_path(path, &mut absolute);
    if len == 0 || len >= absolute.len() {
        out.write(b"update: package path too long or invalid\n");
        return 1;
    }
    let rc = sys::update_apply_local(&absolute[..len]);
    let message: &[u8] = match rc {
        0 => b"update: applied; previous version saved\n",
        sys::SVC_EPERM => b"update: missing update permission. Use Settings > Update.\n",
        -1 => b"update: requires a signed-in session and a writable installed NovusFS root\n",
        -2 => b"update: invalid manifest\n",
        -3 => b"update: package size or payload range invalid\n",
        -5 => b"update: no room for the backup bank and the payload (free space or memory)\n",
        -7 => b"update: pending update; run update rollback\n",
        -8 => b"update: signature or package verification failed\n",
        _ => b"update: package read, storage or integrity check failed\n",
    };
    out.write(message);
    if rc == 0 { 0 } else { 1 }
}

fn rollback(out: &mut dyn Sink, uuid: [u8; 8]) -> i32 {
    let rc = sys::update_rollback(uuid);
    let message: &[u8] = match rc {
        0 => b"update: rolled back\n",
        -1 => b"update: rollback requires a signed-in session and a writable installed NovusFS root\n",
        -6 => b"update: no backup or missing permission. Use Settings > Update.\n",
        -9 => b"update: backup belongs to a different update\n",
        _ => b"update: could not restore backup or refresh integrity\n",
    };
    out.write(message);
    if rc == 0 { 0 } else { 1 }
}

pub fn cmd_update(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc <= 1 || cmd.argv[1..cmd.argc].contains(&b"--help".as_slice()) {
        puts_help(out);
        return 0;
    }
    if cmd.argc == 2 && cmd.argv[1] == b"rollback" {
        return rollback(out, [0; 8]);
    }
    let mut status = 0;
    let mut i = 1;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if a == b"--check" {
            let dir = if i + 1 < cmd.argc && !cmd.argv[i + 1].starts_with(b"--") {
                i += 1;
                cmd.argv[i]
            } else {
                b"/media/cdrom0"
            };
            status |= scan_dir(shell, dir, out);
        } else if a == b"--verify" && i + 1 < cmd.argc {
            i += 1;
            let mut absolute = [0u8; super::PATH_MAX];
            let len = shell.abs_path(cmd.argv[i], &mut absolute);
            if cmd.argv[i].is_empty() || len == 0 || len >= absolute.len() - 1 {
                out.write(b"update: invalid package path\n");
                status = 1;
            } else {
                match verify_file(to_str(&absolute[..len])) {
                    Ok(h) => {
                        out.write(b"VERIFIED ");
                        out.write(h.name().as_bytes());
                        out.write(b" level=");
                        out.write(h.level_name().as_bytes());
                        out.write(b" uuid=");
                        hex_out(out, &h.uuid);
                        out.write(b"\n");
                    }
                    Err(e) => {
                        out.write(b"REJECTED: ");
                        out.write(e.as_bytes());
                        out.write(b"\n");
                        status = 1;
                    }
                }
            }
        } else if a == b"--install" && i + 1 < cmd.argc {
            i += 1;
            match parse_uuid(cmd.argv[i]).map(sys::update_install) {
                Some(0) => out.write(b"update: installed signed package\n"),
                rc => {
                    out.write(b"update: remote install failed");
                    if let Some(code) = rc {
                        out.write(b" (error -");
                        put_u64(out, code.unsigned_abs());
                        out.write(b")");
                    }
                    out.write(b"\n");
                    status = 1;
                }
            }
        } else if a == b"--apply" && i + 1 < cmd.argc {
            i += 1;
            status |= apply(shell, cmd.argv[i], out);
        } else if a == b"--pubkey" {
            out.write(b"update root pubkey: ");
            if let Some(key) = update_pubkey() {
                hex_out(out, &key);
                if env!("NOVU_RELEASE_PUBKEY").is_empty() {
                    out.write(b" (development only)");
                }
            } else {
                out.write(b"invalid release key");
                status = 1;
            }
            out.write(b"\n");
        } else if a == b"--status" {
            let st = sys::update_status();
            if st < 0 {
                return service_error(out, st);
            }
            out.write(b"service: ");
            out.write(svc_state_name(st).as_bytes());
            out.write(b" (");
            put_u64(out, st as u64);
            out.write(b")\n");
        } else if a == b"--svc-check" {
            let rc = sys::update_check();
            if rc < 0 {
                return service_error(out, rc);
            }
            out.write(b"check requested\n");
        } else if a == b"--list" {
            let mut infos = [sys::UpdateInfo::zeroed(); 16];
            let total = sys::update_list(&mut infos);
            if total < 0 {
                return service_error(out, total);
            }
            out.write(b"updates: ");
            put_u64(out, total as u64);
            out.write(b"\n");
            let shown = (total as usize).min(infos.len());
            for k in 0..shown {
                let info = infos[k];
                let uuid = info.uuid;
                let name = info.name;
                let mut nlen = 0;
                while nlen < 48 && name[nlen] != 0 {
                    nlen += 1;
                }
                let nm = core::str::from_utf8(&name[..nlen]).unwrap_or("");
                out.write(b"  ");
                hex_out(out, &uuid);
                out.write(b" ");
                out.write(nm.as_bytes());
                out.write(b" type=");
                put_u64(out, info.ty as u64);
                out.write(b" level=");
                put_u64(out, info.level as u64);
                out.write(b" state=");
                put_u64(out, info.state as u64);
                out.write(b"\n");
            }
        } else if a == b"--defer" && i + 1 < cmd.argc {
            i += 1;
            if let Some(u) = parse_uuid(cmd.argv[i]) {
                let rc = sys::update_defer(u);
                if rc < 0 {
                    return service_error(out, rc);
                }
                out.write(b"deferred\n");
            } else {
                out.write(b"update: bad uuid\n");
                status = 1;
            }
        } else if a == b"--rollback" && i + 1 < cmd.argc {
            i += 1;
            if let Some(u) = parse_uuid(cmd.argv[i]) {
                status |= rollback(out, u);
            } else {
                out.write(b"update: bad uuid\n");
                status = 1;
            }
        } else {
            out.write(b"update: unknown option ");
            out.write(a);
            out.write(b"\n");
            status = 1;
        }
        i += 1;
    }
    status
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        out.write(b"0");
        return;
    }
    let mut tmp = [0u8; 20];
    let mut n = 0;
    while v > 0 && n < 20 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        out.write(&tmp[n..n + 1]);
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

fn parse_uuid(b: &[u8]) -> Option<[u8; 8]> {
    if b.len() != 16 {
        return None;
    }
    let mut u = [0u8; 8];
    let mut k = 0;
    while k < 8 {
        let hi = hexval(b[k * 2])?;
        let lo = hexval(b[k * 2 + 1])?;
        u[k] = (hi << 4) | lo;
        k += 1;
    }
    Some(u)
}

fn svc_state_name(s: i64) -> &'static str {
    match s {
        0 => "idle",
        1 => "checking",
        2 => "download",
        3 => "verify",
        4 => "install",
        5 => "rollback",
        6 => "error",
        _ => "unknown",
    }
}

fn hex_out(out: &mut dyn Sink, b: &[u8]) {
    const D: &[u8; 16] = b"0123456789abcdef";
    for &x in b {
        out.write(&[D[(x >> 4) as usize], D[(x & 0xf) as usize]]);
    }
}

fn service_error(out: &mut dyn Sink, rc: i64) -> i32 {
    out.write(b"update: ");
    out.write(sys::svc_error_name(rc).as_bytes());
    out.write(b". Use Settings > Update.\n");
    1
}

pub(super) fn puts_help(out: &mut dyn Sink) {
    out.write(b"usage: update [--check [dir]] [--verify <file>] [--apply <file>]\n");
    out.write(b"              [--status] [--svc-check] [--list] [--install <uuid>]\n");
    out.write(b"              [--defer <uuid>] [--rollback <uuid>] [--pubkey]\n");
    out.write(b"       update rollback\n");
    out.write(b"Use Settings > Update for service actions requiring update permission.\n");
}
