//! `sync`: flush cached file data and metadata to persistent storage.
//!
//! With no FILE operands every mounted filesystem is synced; with operands
//! each file (or the filesystem containing it) is flushed through SYS_FSYNC.
//! Directories are synced by opening them through SYS_OPENDIR: the kernel
//! fsync handler accepts a directory descriptor and flushes the whole back
//! end, which is what GNU sync does for `sync DIR` and `sync -f FILE`.
//! `-d/--data` asks the kernel for data-only and requires at least one FILE,
//! matching GNU sync's refusal of a bare `sync -d`.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use crate::sys;

const SYNC_HELP: &str = r#"Usage: sync [OPTION] [FILE]...
Synchronize cached writes to persistent storage

If one or more files are specified, sync only them,
or their containing file systems.

  -d, --data             sync only file data, no unneeded metadata
  -f, --file-system      sync the file systems that contain the files
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/sync>
or available locally via: info '(coreutils) sync invocation'
"#;

const SYNC_TRY: &str = "Try 'sync --help' for more information.\n";

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn errno_text(code: i64) -> &'static str {
    match code {
        sys::SVC_EACCES | sys::SVC_EPERM => "Permission denied",
        sys::SVC_ENOTDIR => "Not a directory",
        sys::SVC_EISDIR => "Is a directory",
        sys::SVC_ENAMETOOLONG => "File name too long",
        sys::SVC_ELOOP => "Too many levels of symbolic links",
        sys::SVC_EROFS => "Read-only file system",
        sys::SVC_EIO | sys::SVC_EREMOTEIO => "Input/output error",
        _ => "No such file or directory",
    }
}

struct SyncErr {
    code: i64,
    during_fsync: bool,
}

/// Flush one path. A regular file is opened O_RDONLY and fsynced; a directory
/// is opened with SYS_OPENDIR (SYS_OPENAT refuses directories) and fsynced.
/// Filesystems without a sync hook (ENOTSUP) or read-only mounts succeed:
/// there is nothing they could write back.
fn sync_one(path: &str, data_only: bool) -> Result<(), SyncErr> {
    let st = match fs::stat(path) {
        Some(st) => st,
        None => {
            let code = fs::stat_code(path);
            return Err(SyncErr {
                code: if code == 0 { sys::SVC_ENOENT } else { code },
                during_fsync: false,
            });
        }
    };
    let fd = if st.mode == fs::MODE_DIR {
        match fs::opendir(path) {
            Some(fd) => fd,
            None => {
                return Err(SyncErr {
                    code: sys::SVC_ENOENT,
                    during_fsync: false,
                });
            }
        }
    } else {
        match fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY) {
            Ok(fd) => fd,
            Err(code) => {
                return Err(SyncErr {
                    code,
                    during_fsync: false,
                });
            }
        }
    };
    let r = fs::fsync(fd, data_only);
    fs::close(fd);
    if r < 0 && r != sys::SVC_ENOTSUP && r != sys::SVC_EROFS {
        return Err(SyncErr {
            code: r,
            during_fsync: true,
        });
    }
    Ok(())
}

fn sync_all(data_only: bool) {
    let _ = sync_one("/", data_only);
    let mut mounts = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut mounts);
    if n <= 0 {
        return;
    }
    let mut i = 0usize;
    while i < n as usize && i < mounts.len() {
        if mounts[i].active != 0 {
            let path = mounts[i].path();
            if !path.is_empty() && path != "/" {
                let _ = sync_one(path, data_only);
            }
        }
        i += 1;
    }
}

pub(super) fn cmd_sync(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut data_only = false;
    let mut file_system = false;
    let mut ops = [0usize; super::MAX_ARGS];
    let mut nops = 0usize;
    let mut opts_done = false;
    let mut k = 1usize;

    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq: Option<usize> = None;
            let mut q = 0usize;
            while q < body.len() {
                if body[q] == b'=' {
                    eq = Some(q);
                    break;
                }
                q += 1;
            }
            let key = match eq {
                Some(q) => &body[..q],
                None => body,
            };
            let cands: [&[u8]; 4] = [b"data", b"file-system", b"help", b"version"];
            let mut hit: Option<&'static [u8]> = None;
            let mut exact: Option<&'static [u8]> = None;
            let mut count = 0usize;
            let mut ci = 0usize;
            while ci < cands.len() {
                let cand = cands[ci];
                if cand.starts_with(key) {
                    count += 1;
                    if hit.is_none() {
                        hit = Some(cand);
                    }
                    if cand.len() == key.len() {
                        exact = Some(cand);
                    }
                }
                ci += 1;
            }
            if count == 0 {
                puts(out, "sync: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                puts(out, SYNC_TRY);
                return 1;
            }
            if count > 1 {
                puts(out, "sync: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--data' '--file-system' '--help' '--version'\n");
                puts(out, SYNC_TRY);
                return 1;
            }
            let name = exact.unwrap_or(hit.unwrap());
            if eq.is_some() {
                puts(out, "sync: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\n");
                puts(out, SYNC_TRY);
                return 1;
            }
            match name {
                b"help" => {
                    puts(out, SYNC_HELP);
                    return 0;
                }
                b"version" => {
                    puts(out, "sync (Novus OS nsh) 1.0\n");
                    return 0;
                }
                b"data" => data_only = true,
                _ => file_system = true,
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut q = 1usize;
            while q < a.len() {
                match a[q] {
                    b'd' => data_only = true,
                    b'f' => file_system = true,
                    ch => {
                        puts(out, "sync: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        puts(out, SYNC_TRY);
                        return 1;
                    }
                }
                q += 1;
            }
            k += 1;
            continue;
        }
        ops[nops] = k;
        nops += 1;
        k += 1;
    }

    if data_only && file_system {
        puts(out, "sync: cannot specify both --data and --file-system\n");
        return 1;
    }
    if nops == 0 {
        if data_only {
            puts(out, "sync: --data needs at least one argument\n");
            return 1;
        }
        sync_all(false);
        return 0;
    }

    let mut rc = 0i32;
    let mut i = 0usize;
    while i < nops {
        let raw = cmd.argv[ops[i]];
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(raw, &mut abs);
        if n == 0 || n >= abs.len() {
            puts(out, "sync: error opening '");
            putb(out, raw);
            puts(out, "': File name too long\n");
            rc = 1;
            i += 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        if let Err(e) = sync_one(ap, data_only) {
            puts(out, "sync: ");
            puts(out, if e.during_fsync { "error syncing '" } else { "error opening '" });
            putb(out, raw);
            puts(out, "': ");
            puts(out, errno_text(e.code));
            puts(out, "\n");
            rc = 1;
        }
        i += 1;
    }
    rc
}
