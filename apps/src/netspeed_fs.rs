//! OS-facing adapter for the network speed-test engine.
//!
//! `SysNetIo` maps `netspeed::NetIo` onto `SYS_NETPROTO` and
//! `SYS_CLOCK_GETTIME`; the history helpers persist records under
//! `/Novus/var/netspeed/history.tsv` through the regular VFS calls.

use crate::fs;
use crate::netspeed::{self, NetIo, SpeedRecord};
use crate::sys;

pub const HISTORY_PATH: &str = "/Novus/var/netspeed/history.tsv";
pub const HISTORY_DIR_VAR: &str = "/Novus/var";
pub const HISTORY_DIR: &str = "/Novus/var/netspeed";

pub struct SysNetIo;

impl NetIo for SysNetIo {
    fn now_us(&mut self) -> u64 {
        sys::monotonic_us()
    }

    fn sleep_ms(&mut self, ms: u32) {
        let ticks = (ms as u64 + 9) / 10;
        if ticks > 0 {
            let _ = sys::sleep_ticks(ticks);
        }
    }

    fn probe_udp(&mut self, host: &[u8], port: u16, tx: &[u8], timeout_ms: u32,
                 rx: &mut [u8]) -> i64 {
        netproto_call(sys::NETPROTO_MODE_UDP, host, port, tx, timeout_ms, rx)
    }

    fn probe_tcp(&mut self, host: &[u8], port: u16, tx: &[u8], timeout_ms: u32,
                 rx: &mut [u8]) -> i64 {
        netproto_call(sys::NETPROTO_MODE_TCP, host, port, tx, timeout_ms, rx)
    }
}

fn netproto_call(mode: u32, host: &[u8], port: u16, tx: &[u8], timeout_ms: u32,
                 rx: &mut [u8]) -> i64 {
    if host.is_empty() || host.len() >= sys::NETPROTO_HOST_MAX
        || tx.len() > sys::NETPROTO_TX_MAX
    {
        return -1;
    }
    let cap = rx.len().min(sys::NETPROTO_RX_MAX);
    if cap == 0 {
        return -1;
    }
    let mut req = sys::NetprotoReq::zeroed();
    req.mode = mode;
    req.port = port;
    req.timeout_ms = timeout_ms;
    req.tx_len = tx.len() as u32;
    req.host[..host.len()].copy_from_slice(host);
    req.tx[..tx.len()].copy_from_slice(tx);
    sys::netproto(&req, &mut rx[..cap])
}

/// Current local wall-clock timestamp in `YYYY-MM-DD HH:MM:SS` form.
pub fn current_stamp() -> [u8; netspeed::STAMP_LEN] {
    if let Some(t) = sys::localtime() {
        return netspeed::format_timestamp(t.year, t.month, t.day,
                                          t.hour, t.minute, t.second);
    }
    *b"1970-01-01 00:00:00"
}

fn ensure_history_dir() {
    let _ = fs::mkdir("/Novus");
    let _ = fs::mkdir(HISTORY_DIR_VAR);
    let _ = fs::mkdir(HISTORY_DIR);
}

/// Read up to `buf.len()` bytes of the saved history file. Returns 0 when
/// the file is missing or cannot be read.
pub fn load_history(buf: &mut [u8]) -> usize {
    let Some(fd) = fs::open(HISTORY_PATH, false) else {
        return 0;
    };
    let mut n = 0usize;
    while n < buf.len() {
        let got = fs::read(fd, &mut buf[n..]);
        if got <= 0 {
            break;
        }
        n += got as usize;
    }
    fs::close(fd);
    n
}

/// Append `rec` to the persisted history, keeping the latest
/// `HISTORY_KEEP_MAX` valid entries. Returns the new file size on success.
pub fn save_record(rec: &SpeedRecord) -> Result<usize, i64> {
    ensure_history_dir();
    let mut old = [0u8; netspeed::HISTORY_FILE_MAX];
    let old_len = load_history(&mut old);
    let mut out = [0u8; netspeed::HISTORY_FILE_MAX];
    let new_len = netspeed::append_history(&old[..old_len], rec,
                                           netspeed::HISTORY_KEEP_MAX, &mut out);
    if new_len == 0 {
        return Err(-28); /* no space / history file full */
    }
    let Some(fd) = fs::open_flags(HISTORY_PATH, fs::CREATE | fs::TRUNC) else {
        return Err(-13);
    };
    let ok = fs::write_all(fd, &out[..new_len]);
    fs::close(fd);
    if ok { Ok(new_len) } else { Err(-5) }
}

pub fn history_exists() -> bool {
    fs::stat(HISTORY_PATH).is_some()
}

pub fn clear_history() -> bool {
    fs::unlink(HISTORY_PATH)
}
