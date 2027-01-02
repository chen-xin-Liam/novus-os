//! Kernel filesystem adapter for the system backup engine (`backup.rs`).
//!
//! Maps the engine's small [`BackupFs`] surface onto the Novus user-space
//! filesystem client (`fs.rs`), keeping all kernel I/O limits (4096-byte
//! chunks, 256-byte paths) inside this layer.

use crate::backup::{BackupFs, FsStat};
use crate::fs;

pub struct SysFs;

impl BackupFs for SysFs {
    fn stat(&mut self, path: &str) -> Option<FsStat> {
        let st = fs::stat(path)?;
        Some(FsStat {
            size: st.size,
            is_dir: st.mode == fs::MODE_DIR,
            mode: st.mode,
        })
    }

    fn open_read(&mut self, path: &str) -> Option<u64> {
        fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY).ok()
    }

    fn read(&mut self, handle: u64, buf: &mut [u8]) -> i64 {
        fs::read(handle, buf)
    }

    fn open_dir(&mut self, path: &str) -> Option<u64> {
        fs::opendir(path)
    }

    fn read_dir(&mut self, handle: u64, name: &mut [u8]) -> i32 {
        match fs::readdir(handle) {
            None => -1,
            Some(None) => 0,
            Some(Some(entry)) => {
                let bytes = entry.name();
                let n = bytes.len().min(name.len());
                name[..n].copy_from_slice(&bytes.as_bytes()[..n]);
                n as i32
            }
        }
    }

    fn open_write(&mut self, path: &str) -> Option<u64> {
        fs::openat(
            fs::AT_FDCWD,
            path,
            fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC,
        )
        .ok()
    }

    fn write(&mut self, handle: u64, data: &[u8]) -> bool {
        data.is_empty() || fs::write_all_result(handle, data).is_ok()
    }

    fn sync(&mut self, handle: u64) {
        let _ = fs::fsync(handle, false);
    }

    fn close(&mut self, handle: u64) {
        let _ = fs::close(handle);
    }

    fn mkdir(&mut self, path: &str) -> bool {
        fs::mkdir(path)
    }

    fn unlink(&mut self, path: &str) -> bool {
        fs::unlink(path)
    }

    fn rename(&mut self, from: &str, to: &str) -> bool {
        if fs::rename(from, to) {
            return true;
        }
        /* FAT/exFAT have no rename backend in NovusFS; fall back to copying
         * into the destination and removing the staging file. */
        let Ok(src) = fs::openat(fs::AT_FDCWD, from, fs::O_RDONLY) else {
            return false;
        };
        let Ok(dst) = fs::openat(
            fs::AT_FDCWD,
            to,
            fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC,
        ) else {
            let _ = fs::close(src);
            return false;
        };
        let mut buf = [0u8; fs::IO_MAX];
        let mut ok = true;
        loop {
            let n = fs::read(src, &mut buf);
            if n < 0 {
                ok = false;
                break;
            }
            if n == 0 {
                break;
            }
            if !fs::write_all(dst, &buf[..n as usize]) {
                ok = false;
                break;
            }
        }
        let _ = fs::fsync(dst, false);
        let _ = fs::close(dst);
        let _ = fs::close(src);
        if ok {
            ok = fs::unlink(from);
        }
        ok
    }
}
