//! Handing a file path to the built-in app that should open it.
//!
//! `sinfo::spawn_name()` carries an app name and nothing else, so the launcher
//! writes the path into `/temp/launch/<app>` and the app drains that slot: once
//! at startup, and (because the second double-click almost always lands on an
//! app that is already running) while it waits for its next event. Reading the
//! slot unlinks it, so a plain launch still starts with an empty window.

use crate::{fs, openwith};

/// Longest path a slot carries: imgview's own field is 254 bytes.
pub const ARG_MAX: usize = 240;

fn slot(app: &str) -> Option<([u8; openwith::SLOT_PATH_MAX], usize)> {
    let mut raw = [0u8; openwith::SLOT_PATH_MAX];
    let n = openwith::slot_path(app, &mut raw)?;
    Some((raw, n))
}

fn slot_str(raw: &[u8; openwith::SLOT_PATH_MAX], n: usize) -> Option<&str> {
    core::str::from_utf8(&raw[..n]).ok()
}

/// Leave `arg` for `app`. False when the name cannot be a slot, the argument is
/// empty or too long, or the file system refused the write.
pub fn put(app: &str, arg: &[u8]) -> bool {
    let Some((raw, n)) = slot(app) else { return false };
    let Some(path) = slot_str(&raw, n) else { return false };

    if arg.is_empty() || arg.len() > ARG_MAX || arg.contains(&0) {
        return false;
    }
    if fs::stat(openwith::SLOT_DIR).map(|s| s.mode == fs::MODE_DIR) != Some(true) {
        let _ = fs::mkdir(openwith::SLOT_DIR);
    }
    /* CREATE | TRUNC: a shorter path must not keep the tail of a longer one. */
    let Some(fd) = fs::open_flags(path, fs::CREATE | fs::TRUNC) else { return false };
    let ok = fs::write_all(fd, arg);
    fs::close(fd);
    ok
}

/// Take whatever is waiting for `app`. The slot is dropped either way, so a
/// stale or oversized entry cannot be read twice.
pub fn take(app: &str, out: &mut [u8]) -> Option<usize> {
    let (raw, n) = slot(app)?;
    let path = slot_str(&raw, n)?;
    let stat = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE)?;

    if stat.size == 0 || stat.size > out.len() as u64 || stat.size > ARG_MAX as u64 {
        let _ = fs::unlink(path);
        return None;
    }
    let fd = fs::open(path, false)?;
    let size = stat.size as usize;
    let mut done = 0usize;
    while done < size {
        let got = fs::read(fd, &mut out[done..size]);
        if got <= 0 {
            break;
        }
        done += got as usize;
    }
    fs::close(fd);
    let _ = fs::unlink(path);
    if done == size { Some(done) } else { None }
}
